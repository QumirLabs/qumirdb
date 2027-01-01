#include <coroio/actors/actorsystem.hpp>
#include <expected>
#include <qdbd/actors.h>
#include <qdbd/messages.h>
#include <qdbd/partitioner/partitioner.h>
#include <qdbd/serialization.h>

#include <qdb/io/text/sink.h>
#include <qdb/kernel/image.h>
#include <qdb/plan/ops/cte_consumer.h>
#include <qdb/plan/ops/source.h>
#include <qdb/plan/types/type_text.h>
#include <qdb/scheduler/lowering/plan_lowerer.h>
#include <qdb/scheduler/spec/graph_spec.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <deque>
#include <limits>
#include <memory>
#include <optional>
#include <sstream>
#include <type_traits>
#include <unordered_map>

#include "query.h"
#include "collector.h"
#include "handler_times.h"
#include "qdb/compiler/query.h"
#include "qumir/error.h"

namespace NQdb {
namespace NRemote {

using namespace NNet::NActors;

namespace {

// The external id of the sink that sends the query's rows to the query actor.
constexpr uint64_t ResultSinkId = 0;

// What a query actor takes only from its own compute actors.
template <class TMessage>
constexpr bool FromComputeActors = std::is_same_v<TMessage, TDataChunk> || std::is_same_v<TMessage, TWatermarkMessage>
    || std::is_same_v<TMessage, TFinish> || std::is_same_v<TMessage, TComputeStatus>
    || std::is_same_v<TMessage, TComputeError>;

using TClock = std::chrono::steady_clock;

double Seconds(TClock::time_point from)
{
    return std::chrono::duration<double>(TClock::now() - from).count();
}

uint64_t SelectedRows(const TRowSet& rows)
{
    if (!rows.Selection) {
        return static_cast<uint64_t>(rows.RowCount);
    }
    return static_cast<uint64_t>(std::count_if(rows.Selection, rows.Selection + rows.RowCount,
        [](uint8_t keep) { return keep != 0; }));
}

// What the compile thread builds for a query, and frees: a job owns it while it runs,
// and the actor reads it once the job's message comes.
struct TQueryBuild {
    // Owns the table sources the lowered plan reads: declared before Lowered.
    std::unique_ptr<NCompiler::TQueryCompiler> Compiler;
    NScheduler::TSettings Settings;
    // Planned, while its tables prepare for lowering.
    std::optional<NCompiler::TPreparedQuery> Planned;
    // Lowered on the request, split once the compute actors are known.
    std::optional<NScheduler::TLoweredPlan> Lowered;
    NScheduler::TSealedTaskGraph Sealed;
    // The sink keeps a reference to the schema.
    TSchema Schema;
    TQueryTiming Timing;
    // Set by the answer: a job that has not started skips its work.
    std::atomic<bool> Answered = false;
};

NQumir::TError Error(std::string message)
{
    return NQumir::TError(NQumir::TLocation{}, std::move(message));
}

// The rows leave the graph through a remote sink to the query actor.
void Lower(TQueryBuild& build, const NCompiler::TPreparedQuery& query)
{
    auto& lowered = build.Lowered.emplace(NScheduler::LowerPlanToGraph(
        query.Plan, query.Types, build.Settings, nullptr, query.Annotation));
    lowered.Graph->MarkExternal(NScheduler::AttachRemoteSink(lowered), ResultSinkId);
    auto sealed = lowered.Graph->Seal();
    if (!sealed) {
        throw std::logic_error(sealed.error().what());
    }
    build.Sealed = *sealed;
    for (const auto& [name, type] : static_cast<const NQumir::NAst::TStructType&>(*lowered.OutputType).Fields) {
        build.Schema.Columns.push_back({.Name = name, .Type = type});
    }
}

// Parses and plans `text` into build.Planned; returns the answer of a query that ends here.
std::optional<std::expected<std::string, NQumir::TError>> PlanQuery(TQueryBuild& build, const std::string& text)
{
    std::istringstream input(text);
    auto parseResult = build.Compiler->Parse(input);
    if (!parseResult) {
        return std::unexpected(parseResult.error());
    }
    const auto planStart = TClock::now();
    if (parseResult->Explain) {
        std::ostringstream explainOutput;
        for (auto& statement : parseResult.value().Statements) {
            auto prepareResult = build.Compiler->Prepare(statement, parseResult->Explain);
            if (!prepareResult) {
                return std::unexpected(prepareResult.error());
            }
            NCompiler::Explain(
                explainOutput, prepareResult->value().Plan, NCompiler::EExplainMode::Text, build.Settings.Join.Table);
        }
        return explainOutput.str();
    }

    std::optional<NCompiler::TPreparedQuery> query;
    for (auto& statement : parseResult->Statements) {
        auto prepared = build.Compiler->Prepare(statement);
        if (!prepared) {
            return std::unexpected(prepared.error());
        }
        if (!*prepared) {
            continue;
        }
        if (query) {
            return std::unexpected(Error("distributed execution runs one SELECT statement"));
        }
        query = std::move(**prepared);
    }
    if (!query) {
        return std::unexpected(Error("no SELECT statement to run"));
    }
    build.Timing.Planning = Seconds(planStart);
    build.Planned = std::move(query);
    return std::nullopt;
}

// Lowers build.Planned, whose tables are prepared; returns the error, if any. KernelBuild counts
// from `buildStart`, so it takes in the wait for the tables.
std::optional<std::expected<std::string, NQumir::TError>> LowerQuery(TQueryBuild& build, TClock::time_point buildStart)
{
    const auto query = std::move(*build.Planned);
    build.Planned.reset();
    try {
        Lower(build, query);
        build.Timing.KernelBuild = Seconds(buildStart);
    } catch (const std::exception& e) {
        return std::unexpected(Error(e.what()));
    }
    return std::nullopt;
}

void CollectTables(const TOperatorPtr& op, std::vector<std::shared_ptr<const ITable>>& tables)
{
    if (auto source = TMaybeOp<TSourceOperator>(op)) {
        tables.push_back(source.Cast()->GetTable());
    }
    for (const auto& input : op->Inputs()) {
        CollectTables(input, tables);
    }
}

// The answers of the tables of a planned query that prepare for lowering (ITable::Prepare).
struct TTablesPreparation {
    TClock::time_point Start = TClock::now();
    std::vector<std::expected<void, NQumir::TError>> Results;
    // The tables still preparing and the job that asked them.
    std::atomic<size_t> Pending = 0;
};

std::optional<TQueryLowered> LowerPrepared(TQueryBuild& build, const TTablesPreparation& preparation)
{
    if (build.Answered.load(std::memory_order_relaxed)) {
        return std::nullopt;
    }
    for (const auto& result : preparation.Results) {
        if (!result) {
            return TQueryLowered{.Answer = std::unexpected(result.error())};
        }
    }
    return TQueryLowered{.Answer = LowerQuery(build, preparation.Start)};
}

// Lowers build.Planned once its tables are prepared. A table that prepares on another thread
// queues the lowering on `compile` again, so no job waits for it meanwhile.
std::optional<TQueryLowered> PrepareTables(const std::shared_ptr<TQueryBuild>& build, TCompileThread& compile,
    TActorId self)
{
    std::vector<std::shared_ptr<const ITable>> tables;
    CollectTables(build->Planned->Plan, tables);
    // A shared CTE's plan is no input of its consumers.
    for (const auto& materialization : CollectMaterializations(build->Planned->Plan)) {
        CollectTables(materialization.Materialization->Plan, tables);
    }
    auto preparation = std::make_shared<TTablesPreparation>();
    preparation->Results.resize(tables.size());
    preparation->Pending = tables.size() + 1;
    for (size_t i = 0; i < tables.size(); ++i) {
        tables[i]->Prepare([build, preparation, i, &compile, self](std::expected<void, NQumir::TError> result) {
            preparation->Results[i] = std::move(result);
            if (preparation->Pending.fetch_sub(1, std::memory_order_acq_rel) == 1) {
                compile.Run<TQueryLowered>(self, [build, preparation]() -> std::optional<TQueryLowered> {
                    return LowerPrepared(*build, *preparation);
                });
            }
        });
    }
    if (preparation->Pending.fetch_sub(1, std::memory_order_acq_rel) != 1) {
        return std::nullopt;
    }
    return LowerPrepared(*build, *preparation);
}

// Splits the graph into one fragment per compute actor (fewer when the
// graph is small): fragment c runs on actors[c].
std::vector<TTaskGraphMessage> SplitGraph(TQueryBuild& build, const std::vector<TActorId>& actors, TActorId self)
{
    const auto buildStart = TClock::now();
    auto& lowered = *build.Lowered;
    NScheduler::TPartitioner partitioner(build.Sealed, static_cast<int>(actors.size()));
    partitioner.Do();
    const auto split = NScheduler::ApplySplit(lowered, partitioner.TakePlan());
    const auto fragments = NScheduler::ExtractFragmentSpecs(lowered);
    build.Timing.KernelBuild += Seconds(buildStart);
    const auto jitStart = TClock::now();
    const auto image = SerializeKernelImage(CompileKernelImage(
        lowered.Kernels, *lowered.Annotation.Modules, build.Settings.Kernel.Backend,
        build.Settings.Jit.CacheDir));
    build.Timing.Jit = Seconds(jitStart);
    std::vector<TTaskGraphMessage> messages(fragments.size());
    for (size_t i = 0; i < fragments.size(); ++i) {
        messages[i].Spec = NScheduler::SerializeGraphSpec(fragments[i]);
        messages[i].KernelImage = image;
        for (const auto& external : fragments[i].Externals) {
            if (external.Id == ResultSinkId) {
                messages[i].Endpoints.push_back({
                    .Id = ResultSinkId, .Kind = ERemoteEndpointKind::Sink, .PeerActor = self});
            }
        }
    }
    std::unordered_map<const NScheduler::TTaskNode*, uint64_t> ids;
    for (const auto& external : lowered.Graph->Externals()) {
        ids.emplace(external.Node, external.Id);
    }
    // The colors are dense, so the fragment of color c is Graphs()[c].
    for (const auto& cut : split.Cuts()) {
        const auto sink = ids.at(cut.Sink);
        const auto source = ids.at(cut.Source);
        auto sinkKind = ERemoteEndpointKind::FilterSink;
        auto sourceKind = ERemoteEndpointKind::FilterSource;
        if (cut.Kind == NScheduler::ETaskEdgeKind::Rowset) {
            const bool cte = std::holds_alternative<NScheduler::TCteSinkNode>(
                lowered.NodeSpecs[cut.Sink->ExecutionSlot]->Body);
            sinkKind = cte ? ERemoteEndpointKind::CteSink : ERemoteEndpointKind::Sink;
            sourceKind = cte ? ERemoteEndpointKind::CteSource : ERemoteEndpointKind::Source;
        }
        messages[cut.SinkColor].Endpoints.push_back({
            .Id = sink, .Kind = sinkKind, .PeerActor = actors[cut.SourceColor], .PeerTaskId = source});
        messages[cut.SourceColor].Endpoints.push_back({
            .Id = source, .Kind = sourceKind, .PeerActor = actors[cut.SinkColor], .PeerTaskId = sink});
    }
    return messages;
}

struct TQueryState {
    TCompileThread* Compile = nullptr;
    // instrumentation:actor_handlers: counts the handlers of the collector.
    THandlerTimes* HandlerTimes = nullptr;
    // The asker of TExecuteQuery, then of each TFetchQueryResult, until it gets its part.
    TActorId RespondTo;
    TActorId Collector;
    // Stopped when the query completes.
    std::vector<TActorId> ComputeActors;
    // Shared with the compile job in flight; outlives Sink, which reads its schema.
    std::shared_ptr<TQueryBuild> Build;
    // The rows that came since the last part: the result sink's window bounds them.
    std::ostringstream Out;
    // The last chunk in Out, which the client confirms once it has written the part, or 0.
    uint64_t OutSeq = 0;
    // The peer of the client's confirms.
    TActorId ResultSink;
    // The result sink's chunks the client has not confirmed, and the last Seq the sink sent and the
    // last one confirmed to it: the actor confirms the watermarks itself, once the chunks before
    // them are confirmed.
    std::deque<uint64_t> UnconfirmedChunks;
    uint64_t ReceivedSeq = 0;
    uint64_t ConfirmedSeq = 0;
    // The client takes the progress (TExecuteQuery::Progress): the window bound of the result sink
    // and its close delay, due once it rose since the last part. A bound of 0 closes no window, so it
    // is never due.
    bool Progress = false;
    uint64_t WindowBound = 0;
    uint64_t CloseDelay = 0;
    bool ProgressDue = false;
    std::unique_ptr<TCsvSink> Sink;
    // The X-Qdb-Schema text, until the first part takes it.
    std::string SchemaText;
    TClock::time_point ExecuteStart;
    // Set by a cancel that comes while the collector gathers the compute actors.
    bool Cancelled = false;
    // A part with More has gone: the client's fetch for the next one is on its way.
    bool FetchDue = false;
    // The end of a query that ended while a fetch was due.
    std::optional<TExecuteQueryResponse> End;

    std::string TakeOut()
    {
        auto text = std::move(Out).str();
        Out.str({});
        return text;
    }

    std::optional<TQueryProgress> TakeProgress()
    {
        if (!Progress || !ProgressDue) {
            return std::nullopt;
        }
        ProgressDue = false;
        return TQueryProgress{
            .WindowBound = WindowBound,
            .CloseDelay = CloseDelay,
            .Dropped = Build->Timing.Dropped,
        };
    }
};

struct TBaseBehavior {
    TBaseBehavior(TQueryState* state, IBehaviorActor* parent, std::function<void(const std::string&)> logger)
        : State(state)
        , Parent(parent)
        , Logger(logger)
    { }

    void HandleUnknownMessage(TMessageId messageId, TBlob blob, TActorContext::TPtr ctx) {
        std::ostringstream str;
        str << "Query: unknown message " << messageId;
        Logger(str.str());
    }

    // The last part of the answer. It and the steps below are defined after TQueryActor,
    // whose behaviors they take.
    void Complete(std::expected<std::string, NQumir::TError> res, TActorContext::TPtr& ctx, bool unavailable = false,
        std::optional<TQueryTiming> timing = std::nullopt);

    // `last` to the client that waits for it; the actor then stops.
    void Reply(TExecuteQueryResponse last, TActorContext::TPtr& ctx);

    void Fail(std::string message, TActorContext::TPtr& ctx) {
        Complete(std::unexpected(Error(std::move(message))), ctx);
    }

    void Cancel(TActorContext::TPtr& ctx) {
        Logger("Query: cancelled");
        Fail("query cancelled: nobody waits for the answer", ctx);
    }

    // The compile thread lowers the query, while the actor takes other messages, such as a cancel.
    void Execute(TExecuteQuery&& req, TActorContext::TPtr& ctx);

    // The compile thread splits the graph over `actorIds` and builds its kernel image.
    void Split(std::vector<TActorId> actorIds, TActorContext::TPtr& ctx);

    void StartFragments(std::vector<TTaskGraphMessage>& messages, TActorContext::TPtr& ctx) {
        // The actors past the fragments have nothing to run.
        for (size_t i = messages.size(); i < State->ComputeActors.size(); ++i) {
            ctx->Send<TPoison>(State->ComputeActors[i], TPoison{});
        }
        State->ComputeActors.resize(messages.size());
        State->ExecuteStart = TClock::now();
        for (size_t i = 0; i < messages.size(); ++i) {
            ctx->Send<TTaskGraphMessage>(State->ComputeActors[i], std::move(messages[i]));
        }
        Logger("Query: started " + std::to_string(messages.size()) + " fragments");
    }

    TQueryState* State;
    IBehaviorActor* Parent;
    std::function<void(const std::string&)> Logger;
};

struct TQueryActor : public IBehaviorActor {
    struct TStartQuery : public TBaseBehavior,
        public TBehavior<TStartQuery, TExecuteQuery, TCancelQuery>
    {
        TStartQuery(TQueryState* state, IBehaviorActor* parent, std::function<void(const std::string&)> logger)
            : TBaseBehavior(state, parent, logger)
        { }

        void Receive(TExecuteQuery&& req, TBlob, TActorContext::TPtr ctx) {
            Execute(std::move(req), ctx);
        }

        void Receive(TCancelQuery&&, TBlob, TActorContext::TPtr ctx) {
            Cancel(ctx);
        }
    };

    struct TLowerQuery : public TBaseBehavior,
        public TBehavior<TLowerQuery, TQueryLowered, TCancelQuery>
    {
        TLowerQuery(TQueryState* state, IBehaviorActor* parent, std::function<void(const std::string&)> logger)
            : TBaseBehavior(state, parent, logger)
        { }

        void Receive(TQueryLowered&& lowered, TBlob, TActorContext::TPtr ctx) {
            if (lowered.Answer) {
                Complete(*lowered.Answer, ctx);
                return;
            }
            const auto& build = *State->Build;
            Logger("Query: lowered for plan width " + std::to_string(build.Settings.Scheduler.EffectivePlanWidth()));
            State->Sink = std::make_unique<TCsvSink>(build.Schema, State->Out);
            // The printer throws on an empty column name, which SQL here still accepts.
            try {
                State->SchemaText = PrintTypeText(build.Lowered->OutputType);
            } catch (const std::invalid_argument& e) {
                Complete(std::unexpected(NQumir::TError(std::string("the result schema cannot be printed: ") + e.what())), ctx);
                return;
            }
            // One compute actor per live node: the scheduler caps the count at the node count.
            ctx->Send<TSpawnComputeActor>(
                WellKnownActorId(EWellKnownActors::Scheduler, ctx->Self().NodeId()),
                TSpawnComputeActor{.Count = std::numeric_limits<uint32_t>::max()});
            Parent->Become(&static_cast<TQueryActor*>(Parent)->PlaceQuery);
        }

        // A job that has not started skips its work; the message of a running one meets the terminal behavior.
        void Receive(TCancelQuery&&, TBlob, TActorContext::TPtr ctx) {
            Cancel(ctx);
        }
    };

    struct TPlaceQuery : public TBaseBehavior,
        public TBehavior<TPlaceQuery, TSpawnComputeActorResponse, TCancelQuery>
    {
        TPlaceQuery(TQueryState* state, IBehaviorActor* parent, std::function<void(const std::string&)> logger)
            : TBaseBehavior(state, parent, logger)
        { }

        // The scheduler's live nodes: one compute actor on each.
        void Receive(TSpawnComputeActorResponse&& req, TBlob, TActorContext::TPtr ctx) {
            if (!req.Error.empty()) {
                Complete(std::unexpected(NQumir::TError(req.Error)), ctx, true);
                return;
            }
            const auto count = static_cast<uint32_t>(req.ActorIds.size());
            State->Collector = ctx->Register(std::unique_ptr<IActor>(TimeHandlers(State->HandlerTimes, "collector",
                CreateActorsCollector(ctx->Self(), std::move(req.ActorIds), count))));
            Parent->Become(&static_cast<TQueryActor*>(Parent)->WaitComputeActors);
        }

        void Receive(TCancelQuery&&, TBlob, TActorContext::TPtr ctx) {
            Cancel(ctx);
        }
    };

    struct TWaitComputeActors : public TBaseBehavior,
        public TBehavior<TWaitComputeActors, TSpawnComputeActorResponse, TCancelQuery>
    {
        TWaitComputeActors(TQueryState* state, IBehaviorActor* parent, std::function<void(const std::string&)> logger)
            : TBaseBehavior(state, parent, logger)
        { }

        void Receive(TSpawnComputeActorResponse&& response, TBlob, TActorContext::TPtr ctx) {
            if (ctx->Sender() != State->Collector) {
                return;
            }
            if (!response.Error.empty()) {
                Complete(std::unexpected(NQumir::TError(response.Error)), ctx, true);
                return;
            }
            if (State->Cancelled) {
                State->ComputeActors = std::move(response.ActorIds);
                Cancel(ctx);
                return;
            }
            Split(std::move(response.ActorIds), ctx);
        }

        // Stopping now would leave the actors of the replies still on their way.
        void Receive(TCancelQuery&&, TBlob, TActorContext::TPtr) {
            State->Cancelled = true;
        }
    };

    struct TSplitQuery : public TBaseBehavior,
        public TBehavior<TSplitQuery, TQueryFragments, TCancelQuery>
    {
        TSplitQuery(TQueryState* state, IBehaviorActor* parent, std::function<void(const std::string&)> logger)
            : TBaseBehavior(state, parent, logger)
        { }

        void Receive(TQueryFragments&& split, TBlob, TActorContext::TPtr ctx) {
            if (!split.Fragments) {
                Fail("cannot start the query: " + split.Fragments.error(), ctx);
                return;
            }
            StartFragments(*split.Fragments, ctx);
            Parent->Become(&static_cast<TQueryActor*>(Parent)->MonitorQuery);
        }

        // The compute actors are known: the answer stops them.
        void Receive(TCancelQuery&&, TBlob, TActorContext::TPtr ctx) {
            Cancel(ctx);
        }
    };

    // Takes the rows of the result sink as a remote source would, and passes them on to the
    // client as parts of the answer. The client confirms a part once it has written it, so a
    // client that does not read stops the sink at its window.
    struct TMonitorQuery : public TBaseBehavior,
        public TBehavior<TMonitorQuery, TDataChunk, TWatermarkMessage, TFetchQueryResult, TDataConfirm, TFinish,
            TComputeStatus, TComputeError, TCancelQuery>
    {
        TMonitorQuery(TQueryState* state, IBehaviorActor* parent, std::function<void(const std::string&)> logger)
            : TBaseBehavior(state, parent, logger)
        { }

        // After this node restarts, the compute actors of a dead query actor with this id may still send
        // to it: an orphan must not write rows into this query, end it, fail it or get its answers.
        template <class TMessage>
            requires FromComputeActors<TMessage>
        void Receive(TMessage&& message, TBlob, TActorContext::TPtr ctx) {
            if (!std::ranges::contains(State->ComputeActors, ctx->Sender())) {
                return;
            }
            // A chunk or a watermark of the result sink: a gap in their numbers is lost rows.
            if constexpr (requires { message.Seq; }) {
                if (message.Seq != ++State->ReceivedSeq) {
                    Fail("result item " + std::to_string(message.Seq) + " came out of order, "
                        + std::to_string(State->ReceivedSeq) + " was due", ctx);
                    return;
                }
                State->ResultSink = ctx->Sender();
            }
            Take(std::move(message), ctx);
        }

        // The chunk releases its rows when the handler returns.
        void Take(TDataChunk&& chunk, TActorContext::TPtr& ctx) {
            try {
                for (const auto& rowSet : chunk.RowSets) {
                    State->Sink->Write(rowSet);
                    State->Build->Timing.Rows += SelectedRows(rowSet);
                }
            } catch (const std::exception& e) {
                Fail(e.what(), ctx);
                return;
            }
            State->OutSeq = chunk.Seq;
            State->UnconfirmedChunks.push_back(chunk.Seq);
            SendPart(ctx);
        }

        // The progress of the query, which the counts of its finish complete. An idle mark keeps
        // the bound or raises it, as W does.
        void Take(TWatermarkMessage&& watermark, TActorContext::TPtr& ctx) {
            State->Build->Timing.Dropped += watermark.Dropped;
            if (watermark.Time > State->WindowBound) {
                State->WindowBound = watermark.Time;
                State->CloseDelay = watermark.Age;
                State->ProgressDue = true;
            }
            Confirm(ctx);
            SendPart(ctx);
        }

        void Receive(TFetchQueryResult&&, TBlob, TActorContext::TPtr ctx) {
            State->RespondTo = ctx->Sender();
            State->FetchDue = false;
            SendPart(ctx);
        }

        void Receive(TDataConfirm&& confirm, TBlob, TActorContext::TPtr ctx) {
            auto& chunks = State->UnconfirmedChunks;
            while (!chunks.empty() && chunks.front() <= confirm.LastApplied) {
                chunks.pop_front();
            }
            Confirm(ctx);
        }

        // Up to the first chunk the client has not confirmed.
        void Confirm(TActorContext::TPtr& ctx) {
            const auto& chunks = State->UnconfirmedChunks;
            const auto applied = chunks.empty() ? State->ReceivedSeq : chunks.front() - 1;
            if (applied > State->ConfirmedSeq) {
                State->ConfirmedSeq = applied;
                ctx->Send<TDataConfirm>(State->ResultSink,
                    TDataConfirm{.SinkId = ResultSinkId, .LastApplied = applied});
            }
        }

        void Take(TFinish&& finish, TActorContext::TPtr& ctx) {
            State->Sink->Flush();
            auto& timing = State->Build->Timing;
            timing.Dropped += finish.Dropped;
            timing.Execute = Seconds(State->ExecuteStart);
            Complete(State->TakeOut(), ctx, false, timing);
        }

        // A compute actor on another node stops its graph once its statuses go unanswered.
        void Take(TComputeStatus&&, TActorContext::TPtr& ctx) {
            if (ctx->Sender().NodeId() != ctx->Self().NodeId()) {
                ctx->Send<TQueryStatus>(ctx->Sender(), TQueryStatus{});
            }
        }

        void Take(TComputeError&& error, TActorContext::TPtr& ctx) {
            Fail(std::move(error.Message), ctx);
        }

        void Receive(TCancelQuery&&, TBlob, TActorContext::TPtr ctx) {
            Cancel(ctx);
        }

        // The rows that came since the last part, and the progress if the client takes it and W
        // rose, to a client that waits for them: W rising between two fetches makes one part.
        void SendPart(TActorContext::TPtr& ctx) {
            if (!State->RespondTo || (State->OutSeq == 0 && !(State->Progress && State->ProgressDue))) {
                return;
            }
            ctx->Send<TExecuteQueryResponse>(std::exchange(State->RespondTo, TActorId{}), TExecuteQueryResponse{
                .Response = State->TakeOut(),
                .Timing = State->Build->Timing,
                .Progress = State->TakeProgress(),
                .Schema = std::exchange(State->SchemaText, {}),
                .More = true,
                .Seq = std::exchange(State->OutSeq, 0),
            });
            State->FetchDue = true;
        }
    };

    // The query has ended while its client wrote a part: the fetch the client sent before
    // that takes the end. Chunks, confirms and a cancel still on their way are dropped.
    struct TAwaitFetch : public TBaseBehavior,
        public TBehavior<TAwaitFetch, TFetchQueryResult>
    {
        TAwaitFetch(TQueryState* state, IBehaviorActor* parent, std::function<void(const std::string&)> logger)
            : TBaseBehavior(state, parent, logger)
        { }

        void Receive(TFetchQueryResult&&, TBlob, TActorContext::TPtr ctx) {
            State->RespondTo = ctx->Sender();
            Reply(std::move(*State->End), ctx);
        }

        void HandleUnknownMessage(TMessageId, TBlob, TActorContext::TPtr) {
        }
    };

    TQueryActor(
        TCompilerFactory compilerFactory,
        NScheduler::TSettings settings,
        TCompileThread& compile,
        std::function<void(const std::string&)> logger,
        THandlerTimes* handlerTimes)
        : State{.Compile = &compile, .HandlerTimes = handlerTimes, .Build = std::make_shared<TQueryBuild>()}
        , StartQuery(&State, this, logger)
        , LowerQuery(&State, this, logger)
        , PlaceQuery(&State, this, logger)
        , WaitComputeActors(&State, this, logger)
        , SplitQuery(&State, this, logger)
        , MonitorQuery(&State, this, logger)
        , AwaitFetch(&State, this, logger)
    {
        State.Build->Compiler = compilerFactory();
        State.Build->Settings = std::move(settings);
        Become(&StartQuery);
    }

    // After its answer the query drops what is still queued before its poison: a second
    // answer would resume the client twice, and a late scheduler answer would start compute
    // actors that nobody stops.
    struct TCompleted : public TBehavior<TCompleted> {
        void HandleUnknownMessage(TMessageId, TBlob, TActorContext::TPtr) {
        }
    };

    // On TPoison only: at shutdown the compile thread stops first, and the system frees its actors itself.
    void BeforeUnregister(TActorContext::TPtr) override {
        State.Sink.reset();
        State.Compile->Free(std::move(State.Build));
    }

    TQueryState State;
    TStartQuery StartQuery;
    TLowerQuery LowerQuery;
    TPlaceQuery PlaceQuery;
    TWaitComputeActors WaitComputeActors;
    TSplitQuery SplitQuery;
    TMonitorQuery MonitorQuery;
    TAwaitFetch AwaitFetch;
    TCompleted Completed;
};

void TBaseBehavior::Execute(TExecuteQuery&& req, TActorContext::TPtr& ctx)
{
    Logger("Query: compiling");
    State->RespondTo = ctx->Sender();
    State->Progress = req.Progress;
    if (req.PlanWidth) {
        State->Build->Settings.Scheduler.PlanWidth = *req.PlanWidth;
    }
    State->Compile->Run<TQueryLowered>(ctx->Self(),
        [build = State->Build, text = std::move(req.Query), compile = State->Compile, self = ctx->Self()]()
            -> std::optional<TQueryLowered>
        {
            if (build->Answered.load(std::memory_order_relaxed)) {
                return std::nullopt;
            }
            // The lexer and the planner's checks throw; an exception here would end the process.
            try {
                if (auto answer = PlanQuery(*build, text)) {
                    return TQueryLowered{.Answer = std::move(*answer)};
                }
                return PrepareTables(build, *compile, self);
            } catch (const std::exception& e) {
                return TQueryLowered{.Answer = std::unexpected(Error(e.what()))};
            }
        });
    Parent->Become(&static_cast<TQueryActor*>(Parent)->LowerQuery);
}

void TBaseBehavior::Split(std::vector<TActorId> actorIds, TActorContext::TPtr& ctx)
{
    State->ComputeActors = actorIds;
    State->Compile->Run<TQueryFragments>(ctx->Self(),
        [build = State->Build, actorIds = std::move(actorIds), self = ctx->Self()]() -> std::optional<TQueryFragments> {
            if (build->Answered.load(std::memory_order_relaxed)) {
                return std::nullopt;
            }
            try {
                return TQueryFragments{.Fragments = SplitGraph(*build, actorIds, self)};
            } catch (const std::exception& e) {
                return TQueryFragments{.Fragments = std::unexpected(std::string(e.what()))};
            }
        });
    Parent->Become(&static_cast<TQueryActor*>(Parent)->SplitQuery);
}

void TBaseBehavior::Complete(std::expected<std::string, NQumir::TError> res, TActorContext::TPtr& ctx,
    bool unavailable, std::optional<TQueryTiming> timing)
{
    State->Build->Answered.store(true, std::memory_order_relaxed);
    TExecuteQueryResponse last{
        .Response = std::move(res),
        .Unavailable = unavailable,
        .Timing = timing,
    };
    if (last.Response) {
        last.Progress = State->TakeProgress();
        last.Schema = std::exchange(State->SchemaText, {});
    }
    // The reply goes first; the stops to other nodes leave with the network drain after this pass.
    if (State->FetchDue) {
        State->End = std::move(last);
        Parent->Become(&static_cast<TQueryActor*>(Parent)->AwaitFetch);
    } else {
        Reply(std::move(last), ctx);
    }
    for (const auto actor : State->ComputeActors) {
        ctx->Send<TPoison>(actor, TPoison{});
    }
    State->ComputeActors.clear();
}

void TBaseBehavior::Reply(TExecuteQueryResponse last, TActorContext::TPtr& ctx)
{
    ctx->Send<TExecuteQueryResponse>(State->RespondTo, std::move(last));
    ctx->Send<TPoison>(ctx->Self(), TPoison{});
    Parent->Become(&static_cast<TQueryActor*>(Parent)->Completed);
}

} // namespace

NNet::NActors::IActor* CreateQueryActor(
    TCompilerFactory compilerFactory,
    NScheduler::TSettings settings,
    TCompileThread& compile,
    std::function<void(const std::string&)> logger,
    THandlerTimes* handlerTimes)
{
    return new TQueryActor(std::move(compilerFactory), std::move(settings), compile, logger, handlerTimes);
}

} // namespace NRemote
} // namespace NQdb
