#include <algorithm>
#include <atomic>
#include <iostream>
#include <chrono>
#include <iterator>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <type_traits>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <variant>
#include <vector>

#include <coroio/actors/actorsystem.hpp>
#include <qdbd/messages.h>
#include <qdbd/serialization.h>
#include <qdbd/scheduler/remote_task.h>
#include <qdb/kernel/image.h>
#include <qdb/scheduler/channel.h>
#include <qdb/scheduler/graph.h>
#include <qdb/scheduler/spec/graph_spec.h>

#include "compute.h"
#include "runtime_resources.h"


namespace NQdb {
namespace NRemote {

using namespace NNet;
using namespace NNet::NActors;

namespace {

// The remote state of each external task by its id, with the task's node.
template <class TState>
using TStates = std::unordered_map<uint64_t, std::tuple<std::shared_ptr<TState>, NScheduler::TTaskNode*>>;

using TClock = std::chrono::steady_clock;

// Statuses in a row that a query actor on another node leaves unanswered before it counts as lost,
// as the scheduler counts a node lost after 10 s without its pings.
constexpr size_t LostQueryStatuses = 10;

// A stopped graph with its scheduler and remote states, which point into it and die first; the
// channel, shared with the scans' wakes, dies last. The CTE sink wake captures the actor, so
// nothing may call it once the scheduler's workers are back in the pool.
struct TRetiredGraph {
    std::shared_ptr<NScheduler::TActorNotificationChannel> ActorChannel;
    std::unique_ptr<NScheduler::TTaskGraph> OwnedGraph;
    std::unique_ptr<NScheduler::TThreadedScheduler> Scheduler;
    TStates<NScheduler::TRemoteSourceState> SourceStates;
    TStates<NScheduler::TRemoteSinkState> SinkStates;
    TStates<NScheduler::TRuntimeFilterSourceState> FilterSourceStates;
};

// "chunk 7" or "watermark 8", for the errors about an item of a stream.
template <class TItem>
std::string ItemName(const TItem& item)
{
    return (std::is_same_v<TItem, TDataChunk> ? "chunk " : "watermark ") + std::to_string(item.Seq);
}

// Links the kernel image of `message` and builds its graph, which its endpoints must fit.
TGraphBuilt MakeGraph(TTaskGraphMessage& message, const TTableResolver& tableResolver, bool perf)
{
    TGraphBuilt built{.Endpoints = std::move(message.Endpoints)};
    try {
        const auto spec = NScheduler::DeserializeGraphSpec(message.Spec);
        const auto image = DeserializeKernelImage(message.KernelImage);
        std::vector<std::shared_ptr<TKernelSlot>> slots;
        for (size_t i = 0; i < image.Entrypoints.size(); ++i) {
            slots.push_back(std::make_shared<TKernelSlot>());
        }
        // An image without kernels has nothing to link.
        if (!slots.empty()) {
            LoadKernelImage(image, slots, perf);
        }
        // No sink: a compute actor's results leave through its remote sinks.
        built.Graph = NScheduler::MaterializeGraph(spec, nullptr, std::move(slots), nullptr, tableResolver);
        // Node i is the task of spec node i.
        for (size_t i = 0; i < spec.Nodes.size(); ++i) {
            auto& node = *built.Graph->Nodes()[i];
            if (const auto* scan = std::get_if<NScheduler::TParquetScanNode>(&spec.Nodes[i].Body)) {
                built.Scans.push_back({.Node = &node, .Task = &NScheduler::ScanTask(*scan, node)});
            }
            if (auto* aggregate = NScheduler::WindowedAggregateTask(spec.Nodes[i], node)) {
                built.WindowedAggregates.push_back({.Node = &node, .Task = aggregate});
            }
        }
        if (auto sealed = built.Graph->Seal(); sealed) {
            built.Sealed = *sealed;
        } else {
            built.Error = sealed.error().what();
        }
    } catch (const std::exception& e) {
        built.Error = e.what();
    }
    if (built.Error.empty()) {
        built.Error = NScheduler::ValidateEndpoints(built.Sealed, built.Endpoints);
    }
    if (!built.Error.empty()) {
        // Freed here, off the actor thread.
        built.Sealed = {};
        built.Graph.reset();
    }
    return built;
}

struct TComputeActor : public IBehaviorActor {
    struct TDefaultBehavior : public TBehavior<TDefaultBehavior, TTaskGraphMessage, TGraphBuilt, TDataChunk,
        TWatermarkMessage, TDataConfirm, TFinish, TFilterPartial, TWakeUp, TNotify, TQueryStatus>
    {
        TDefaultBehavior(TComputeActor* parent)
            : Parent(parent)
        { }

        void Receive(TTaskGraphMessage&& message, TBlob, TActorContext::TPtr ctx) {
            Parent->BuildGraph(std::move(message), ctx);
        }

        void Receive(TGraphBuilt&& built, TBlob, TActorContext::TPtr ctx) {
            Parent->StartGraph(std::move(built), std::move(ctx));
        }

        void Receive(TDataChunk&& message, TBlob, TActorContext::TPtr ctx) {
            Parent->OnStreamItem(std::move(message), ctx);
        }

        void Receive(TWatermarkMessage&& message, TBlob, TActorContext::TPtr ctx) {
            Parent->OnStreamItem(std::move(message), ctx);
        }

        void Receive(TDataConfirm&& message, TBlob, TActorContext::TPtr ctx) {
            Parent->OnDataConfirm(message, ctx);
        }

        void Receive(TFinish&& message, TBlob, TActorContext::TPtr ctx) {
            Parent->OnFinish(message, ctx);
        }

        void Receive(TFilterPartial&& message, TBlob, TActorContext::TPtr ctx) {
            Parent->OnFilterPartial(std::move(message), ctx);
        }

        void Receive(TWakeUp&&, TBlob, TActorContext::TPtr ctx) {
            Parent->SendStatus(ctx);
        }

        void Receive(TNotify&&, TBlob, TActorContext::TPtr ctx) {
            Parent->ProcessNotifications(ctx);
        }

        void Receive(TQueryStatus&&, TBlob, TActorContext::TPtr) {
            Parent->UnansweredStatuses = 0;
        }

        void HandleUnknownMessage(TMessageId messageId, TBlob blob, TActorContext::TPtr ctx)
        {
        }

        TComputeActor* Parent;
    };

    explicit TComputeActor(std::shared_ptr<TRuntimeResources> resources)
        : Behavior(this)
        , Resources(std::move(resources))
    {
        SchedulerSettings = Resources->Scheduler;
        Limits = NScheduler::TRemoteStreamLimits::From(Resources->Transport);
        Resources->UsedSlots.fetch_add(1, std::memory_order_relaxed);
        Become(&Behavior);
    }

    ~TComputeActor() override {
        ReleaseSlot();
    }

    void BeforeUnregister(TActorContext::TPtr ctx) override {
        if (StatusEvent) {
            ctx->Cancel(*StatusEvent);
            StatusEvent.reset();
        }
        ReleaseSlot();
    }

    void AfterRegister(TActorContext::TPtr ctx) override { }

    void ProcessNotifications(TActorContext::TPtr& ctx) {
        // Before the drain: a push after it sends a new TNotify.
        ActorChannel->ReleaseWakeup();
        if (Failed) {
            return;
        }
        // A task's exception stopped the scheduler: no data moves for the graph any more.
        if (ActorChannel->Failed()) {
            Fail(ctx, *Scheduler->Failure());
            return;
        }
        // A send that throws fails the graph and tells the query actor instead of leaving the handler.
        try {
            auto& queue = ActorChannel->SinkQueue();
            NQdb::NScheduler::TRemoteSinkState* state = nullptr;
            while (queue.TryPop(state)) {
                // process
                state->SendQueue(ctx);
                SchedulerChannel->Notify(std::get<1>(SinkStates.at(state->Id)));
            }
            NQdb::NScheduler::TRemoteSourceState* source = nullptr;
            while (ActorChannel->SourceQueue().TryPop(source)) {
                source->SendConfirm(ctx);
            }
            NQdb::NScheduler::TRuntimeFilterSinkState* filterSink = nullptr;
            while (ActorChannel->FilterSinkQueue().TryPop(filterSink)) {
                filterSink->SendPartial(ctx);
            }
            size_t scan = 0;
            while (ActorChannel->ScanQueue().TryPop(scan)) {
                ActorChannel->TakeScan(scan);
                SchedulerChannel->Notify(Scans[scan].Node);
            }
        } catch (const std::exception& e) {
            Fail(ctx, e.what());
        } catch (...) {
            Fail(ctx, "unknown error");
        }
    }

    // Stops moving data for the graph and tells the query actor.
    void Fail(TActorContext::TPtr& ctx, std::string message) {
        Failed = true;
        Scheduler->Cancel();
        SendError(ctx, "compute actor failed: " + std::move(message));
    }

    void SendError(TActorContext::TPtr& ctx, std::string message) {
        if (!QueryActorId) {
            std::cerr << "compute actor: " << message << "\n";
            return;
        }
        ctx->Send<TComputeError>(QueryActorId, TComputeError{.Message = std::move(message)});
    }

    void SendStatus(TActorContext::TPtr& ctx) {
        // A query actor on another node that stops answering is gone, perhaps with its node, and its
        // TPoison never comes. One that is only slow gets the error and fails the query.
        if (QueryActorId.NodeId() != ctx->Self().NodeId() && ++UnansweredStatuses > LostQueryStatuses) {
            const auto lost = "query actor " + QueryActorId.ToString() + " answered none of "
                + std::to_string(LostQueryStatuses) + " statuses";
            if (Resources->Logger) {
                Resources->Logger("Compute: " + lost + ", graph stopped");
            }
            SendError(ctx, "compute actor stopped: " + lost);
            // Its timer has fired: nothing for BeforeUnregister to cancel.
            StatusEvent.reset();
            ctx->Send<TPoison>(ctx->Self(), TPoison{});
            return;
        }
        ctx->Send<TComputeStatus>(QueryActorId, TComputeStatus{});
        ScheduleStatus(ctx);
    }

    void ScheduleStatus(TActorContext::TPtr& ctx) {
        StatusEvent = ctx->Schedule<TWakeUp>(
            std::chrono::steady_clock::now() + std::chrono::milliseconds(SchedulerSettings.StatusPeriodMs),
            ctx->Self(), ctx->Self());
    }

    // The workers of a finished graph are back in the pool already; the others leave after
    // their current task. Until then they may use the notification channel.
    void StopScheduler() {
        if (Scheduler) {
            Scheduler->Cancel();
            // A cancelled run reports the cancel; any other error is a task failure to show.
            if (auto stopped = Scheduler->Wait(); !stopped && std::string_view(stopped.error().what()) != "scheduler cancelled") {
                std::cerr << "compute actor: scheduler stopped with an error: " << stopped.error().what() << "\n";
            }
        }
    }

    void ReleaseSlot() {
        Stopped->store(true, std::memory_order_relaxed);
        // The scheduler runs on Resources->Workers, so it is stopped while they exist.
        if (Resources) {
            StopScheduler();
            // No task runs now. A source fed from outside lets go of its feed here, while the actors
            // that feed it exist: the cleaner may free the graph after them.
            for (const auto& scan : Scans) {
                scan.Task->BindWake({});
            }
            RetireGraph();
            Resources->UsedSlots.fetch_sub(1, std::memory_order_relaxed);
            Resources.reset();
        }
    }

    // Freeing a large graph takes seconds: the actor thread only hands it to the node's cleaner.
    void RetireGraph() {
        if (!OwnedGraph || !Resources->GraphCleaner) {
            return;
        }
        Resources->GraphCleaner->Retire(std::make_shared<TRetiredGraph>(TRetiredGraph{
            .ActorChannel = std::move(ActorChannel),
            .OwnedGraph = std::move(OwnedGraph),
            .Scheduler = std::move(Scheduler),
            .SourceStates = std::move(SourceStates),
            .SinkStates = std::move(SinkStates),
            .FilterSourceStates = std::move(FilterSourceStates),
        }));
    }

    // The compile thread links the image and builds the graph, while the actor keeps what its peers send.
    void BuildGraph(TTaskGraphMessage&& message, TActorContext::TPtr& ctx) {
        // A compute actor runs one graph.
        if (Building || Scheduler) {
            ctx->Send<TComputeError>(ctx->Sender(), TComputeError{.Message = "graph is already started"});
            return;
        }
        QueryActorId = ctx->Sender();
        ClosedWindows = message.ClosedWindows;
        Building = true;
        Resources->Compile->Run<TGraphBuilt>(ctx->Self(),
            [message = std::move(message), tableResolver = Resources->TableResolver, perf = Resources->PerfJit, stopped = Stopped]()
                mutable -> std::optional<TGraphBuilt> {
                if (stopped->load(std::memory_order_relaxed)) {
                    return std::nullopt;
                }
                auto built = MakeGraph(message, tableResolver, perf);
                // An actor stopped during the build: its graph is freed here, not on the actor thread.
                if (stopped->load(std::memory_order_relaxed)) {
                    return std::nullopt;
                }
                return built;
            });
    }

    void StartGraph(TGraphBuilt&& built, TActorContext::TPtr ctx) {
        Building = false;
        if (!built.Error.empty()) {
            SendError(ctx, "cannot start graph: " + built.Error);
            return;
        }
        OwnedGraph = std::move(built.Graph);
        Graph = built.Sealed;
        auto count = [&](ERemoteEndpointKind kind) {
            return static_cast<size_t>(std::ranges::count(built.Endpoints, kind, &TRemoteEndpoint::Kind));
        };
        // CTE sinks and sources move their batches as remote sinks and sources do.
        const auto sinks = count(ERemoteEndpointKind::Sink) + count(ERemoteEndpointKind::CteSink);
        const auto sources = count(ERemoteEndpointKind::Source) + count(ERemoteEndpointKind::CteSource);
        const auto filterSinks = count(ERemoteEndpointKind::FilterSink);
        // The workers send the TNotify: a notifier belongs to one loop, the actor to none.
        ActorChannel = std::make_shared<NScheduler::TActorNotificationChannel>(
            *Resources->Runtime, ctx->Self(), sinks, sources, filterSinks, built.Scans.size());
        for (const auto& endpoint : built.Endpoints) {
            auto* node = Graph.ExternalNode(endpoint.Id);
            switch (endpoint.Kind) {
                case ERemoteEndpointKind::Source:
                    InitSource(endpoint, static_cast<NScheduler::TSourceTask&>(*node->Task), node);
                    break;
                case ERemoteEndpointKind::Sink: {
                    auto& sink = static_cast<NScheduler::TSinkTask&>(*node->Task);
                    InitSink(endpoint, sink, sink.InputConnection()->RowLayouts(), node);
                    break;
                }
                case ERemoteEndpointKind::FilterSource:
                    InitFilterSource(endpoint, static_cast<NScheduler::TRuntimeFilterSourceTask&>(*node->Task), node);
                    break;
                case ERemoteEndpointKind::FilterSink:
                    InitFilterSink(endpoint, static_cast<NScheduler::TRuntimeFilterSinkTask&>(*node->Task));
                    break;
                case ERemoteEndpointKind::CteSource:
                    InitSource(endpoint, static_cast<NScheduler::TCteSourceTask&>(*node->Task), node);
                    break;
                case ERemoteEndpointKind::CteSink: {
                    auto& sink = static_cast<NScheduler::TCteSinkTask&>(*node->Task);
                    InitSink(endpoint, sink, sink.RowLayouts(), node);
                    break;
                }
            }
        }
        WindowedAggregates = built.WindowedAggregates;
        if (ClosedWindows) {
            RouteClosedWindows(built.Endpoints);
        }
        // Every scan gets the wake; a source that never waits ignores it.
        Scans = built.Scans;
        for (size_t scan = 0; scan < Scans.size(); ++scan) {
            Scans[scan].Task->BindWake([channel = ActorChannel, scan] {
                channel->NotifyScan(scan);
            });
        }
        Scheduler = std::make_unique<NScheduler::TThreadedScheduler>(
            Graph, Resources->Workers, SchedulerSettings.WorkerCount, SchedulerSettings.MemoryAllocator
        );
        Scheduler->BindFailureNotifier([channel = ActorChannel] {
            channel->NotifyFailure();
        });
        SchedulerChannel = std::make_unique<NScheduler::TSchedulerChannel>(
            *Scheduler
        );
        // The node's pool runs the graph until every root finishes or the scheduler is cancelled.
        if (auto started = Scheduler->Start(); !started) {
            Fail(ctx, std::string("cannot start the scheduler: ") + started.error().what());
            return;
        }
        // Each source gets its chunks and watermarks before its finish, as its sink sent them.
        for (auto& item : std::exchange(EarlyChunks, {})) {
            std::visit([&](auto& message) {
                OnStreamItem(std::move(message), ctx);
            }, item);
        }
        for (const auto& finish : std::exchange(EarlyFinishes, {})) {
            OnFinish(finish, ctx);
        }
        for (auto& partial : std::exchange(EarlyFilterPartials, {})) {
            OnFilterPartial(std::move(partial), ctx);
        }
        ScheduleStatus(ctx);
    }

    // A peer may send before this actor gets its graph or while the graph is built.
    bool AwaitsGraph() const {
        return !QueryActorId || Building;
    }

    // A TDataChunk or a TWatermarkMessage, built in the inbox without a variant on the way; a
    // chunk that is not pushed releases its rows itself.
    template <class TItem>
    void OnStreamItem(TItem&& item, TActorContext::TPtr& ctx) {
        if (AwaitsGraph()) {
            EarlyChunks.emplace_back(std::move(item));
            return;
        }
        if (Failed) {
            return;
        }
        const auto dstTaskId = item.DstTaskId;
        auto it = SourceStates.find(dstTaskId);
        if (it == SourceStates.end()) {
            SendError(ctx, "dropped " + ItemName(item) + " for unknown task " + std::to_string(dstTaskId));
            return;
        }
        if constexpr (std::is_same_v<std::decay_t<TItem>, TWatermarkMessage>) {
            DroppedGot += item.Dropped;
            KeepClosed(dstTaskId, std::move(item.Closed));
        }
        auto& [state, node] = it->second;
        // An item the inbox refuses stays here, and a chunk releases its rows.
        if (!state->Push(std::move(item))) {
            SendError(ctx, "dropped " + ItemName(item) + " for task " + std::to_string(dstTaskId)
                + ": out of order or beyond the window");
            return;
        }
        Scheduler->Schedule(node);
    }

    void OnFinish(const TFinish& finish, TActorContext::TPtr& ctx) {
        if (AwaitsGraph()) {
            EarlyFinishes.push_back(finish);
            return;
        }
        auto it = SourceStates.find(finish.DstTaskId);
        if (it == SourceStates.end()) {
            SendError(ctx, "dropped finish for unknown task " + std::to_string(finish.DstTaskId));
            return;
        }
        DroppedGot += finish.Dropped;
        auto& [state, node] = it->second;
        state->Finish();
        Scheduler->Schedule(node);
    }

    // The late and the duplicate rows of its scans, the late window rows of its windowed aggregates,
    // and those of the finishes and watermarks it got, that no finish or watermark of its own has
    // carried yet. A sink finishes after the tasks and remote sources it reads, so the last one
    // carries the rest.
    TDroppedRows TakeDropped() {
        TDroppedRows total = DroppedGot;
        for (const auto& scan : Scans) {
            total += scan.Task->DroppedRows();
        }
        for (const auto& aggregate : WindowedAggregates) {
            total.LateWindow += aggregate.Task->LateWindowRows();
        }
        const auto sent = std::exchange(DroppedSent, total);
        return {
            .Late = total.Late - sent.Late,
            .LateWindow = total.LateWindow - sent.LateWindow,
            .Duplicate = total.Duplicate - sent.Duplicate,
        };
    }

    // The windowed aggregates and remote sources whose closed windows a sink with watermarks carries:
    // those it reads through local tasks, up to the first of them on each path. A window then reaches
    // the result sink before the watermark past it, on the path of its rows.
    struct TClosedRoute {
        std::vector<NScheduler::TKernelTask*> Aggregates;
        std::vector<uint64_t> Sources;
    };

    void RouteClosedWindows(const std::vector<TRemoteEndpoint>& endpoints) {
        std::unordered_map<const NScheduler::TTaskNode*, NScheduler::TKernelTask*> aggregates;
        for (const auto& aggregate : WindowedAggregates) {
            aggregates.emplace(aggregate.Node, aggregate.Task);
        }
        std::unordered_map<const NScheduler::TTaskNode*, uint64_t> sources;
        for (const auto& endpoint : endpoints) {
            if (endpoint.Kind == ERemoteEndpointKind::Source) {
                sources.emplace(std::get<1>(SourceStates.at(endpoint.Id)), endpoint.Id);
            }
        }
        for (const auto& endpoint : endpoints) {
            if (endpoint.Kind != ERemoteEndpointKind::Sink) {
                continue;
            }
            auto& [state, sinkNode] = SinkStates.at(endpoint.Id);
            TClosedRoute route;
            std::vector<const NScheduler::TTaskNode*> pending{sinkNode};
            std::unordered_set<const NScheduler::TTaskNode*> seen{sinkNode};
            while (!pending.empty()) {
                const auto* node = pending.back();
                pending.pop_back();
                for (const auto* edge : node->Inbound) {
                    const auto* input = edge->Src;
                    if (edge->Kind != NScheduler::ETaskEdgeKind::Rowset || !seen.insert(input).second) {
                        continue;
                    }
                    if (const auto aggregate = aggregates.find(input); aggregate != aggregates.end()) {
                        aggregate->second->RecordClosedWindows();
                        route.Aggregates.push_back(aggregate->second);
                    } else if (const auto source = sources.find(input); source != sources.end()) {
                        ReceivedClosed.try_emplace(source->second);
                        route.Sources.push_back(source->second);
                    } else {
                        pending.push_back(input);
                    }
                }
            }
            if (route.Aggregates.empty() && route.Sources.empty()) {
                continue;
            }
            const bool result = endpoint.PeerActor == QueryActorId;
            state->TakeClosed = [this, route = std::move(route), result](uint64_t time) {
                return TakeClosed(route, time, result);
            };
        }
    }

    // A watermark brought the windows closed upstream of a source: each closed `Micros` before
    // it came, by the sender's clock, as the clocks of two nodes are not compared.
    void KeepClosed(uint64_t sourceId, std::vector<TWindowClose> closed) {
        auto it = ReceivedClosed.find(sourceId);
        if (it == ReceivedClosed.end()) {
            return;
        }
        const auto now = TClock::now();
        for (const auto& window : closed) {
            it->second.push_back({.Start = window.Start, .Time = now - std::chrono::microseconds(window.Micros)});
        }
    }

    // The windows of `route` closed since its last watermark, for the watermark at `time` of a sink.
    // A sink to another actor sends each with how long ago it closed. The result sink sends, once
    // per start, the windows whose rows have all left before this watermark, those that start
    // before it, with the delay from their earliest close.
    std::vector<TWindowClose> TakeClosed(const TClosedRoute& route, uint64_t time, bool result) {
        std::vector<NQdb::TClosedWindows::TWindow> closed;
        for (auto* aggregate : route.Aggregates) {
            std::ranges::move(aggregate->TakeClosedWindows(), std::back_inserter(closed));
        }
        for (const auto source : route.Sources) {
            std::ranges::move(std::exchange(ReceivedClosed.at(source), {}), std::back_inserter(closed));
        }
        const auto now = TClock::now();
        const auto micros = [&](TClock::time_point from) {
            return static_cast<uint64_t>(
                std::max<int64_t>(0, std::chrono::duration_cast<std::chrono::microseconds>(now - from).count()));
        };
        std::vector<TWindowClose> sent;
        if (!result) {
            for (const auto& window : closed) {
                sent.push_back({.Start = window.Start, .Micros = micros(window.Time)});
            }
            return sent;
        }
        // A later close of a start the result sink has sent is of another instance of its window.
        for (const auto& window : closed) {
            if (window.Start < ResultBound) {
                continue;
            }
            auto [it, added] = ResultClosed.try_emplace(window.Start, window.Time);
            if (!added) {
                it->second = std::min(it->second, window.Time);
            }
        }
        ResultBound = std::max(ResultBound, time);
        for (auto it = ResultClosed.begin(); it != ResultClosed.end() && it->first < ResultBound;) {
            sent.push_back({.Start = it->first, .Micros = micros(it->second)});
            it = ResultClosed.erase(it);
        }
        return sent;
    }

    void OnFilterPartial(TFilterPartial&& message, TActorContext::TPtr& ctx) {
        if (AwaitsGraph()) {
            EarlyFilterPartials.push_back(std::move(message));
            return;
        }
        if (Failed) {
            return;
        }
        auto it = FilterSourceStates.find(message.DstTaskId);
        if (it == FilterSourceStates.end()) {
            SendError(ctx, "dropped filter partial for unknown task " + std::to_string(message.DstTaskId));
            return;
        }
        auto& [state, node] = it->second;
        if (!state->Push(std::move(message.Partial))) {
            SendError(ctx, "dropped a second filter partial for task " + std::to_string(message.DstTaskId));
            return;
        }
        Scheduler->Schedule(node);
    }

    void OnDataConfirm(const TDataConfirm& confirm, TActorContext::TPtr& ctx) {
        auto it = SinkStates.find(confirm.SinkId);
        if (it == SinkStates.end() || !std::get<0>(it->second)->OnConfirm(confirm.LastApplied, ctx)) {
            SendError(ctx, "dropped confirm " + std::to_string(confirm.LastApplied)
                + " for task " + std::to_string(confirm.SinkId));
            return;
        }
        // The drain may have freed outbox space for a waiting sink task.
        SchedulerChannel->Notify(std::get<1>(it->second));
    }

    // TSourceTask or TCteSourceTask.
    template <class TTask>
    void InitSource(
        const TRemoteEndpoint& endpoint,
        TTask& sourceTask,
        NScheduler::TTaskNode* node)
    {
        auto [code, state] = [&] {
            if constexpr (std::is_same_v<TTask, NScheduler::TCteSourceTask>) {
                return NScheduler::MakeRemoteCteSource(
                    endpoint.Id, endpoint.PeerActor, endpoint.PeerTaskId, *ActorChannel, Limits.WindowChunks);
            } else {
                return NScheduler::MakeRemoteSource(
                    endpoint.Id, endpoint.PeerActor, endpoint.PeerTaskId, *ActorChannel, Limits.WindowChunks);
            }
        }();
        sourceTask.BindCode(std::move(code), state);
        SourceStates.emplace(endpoint.Id, std::tuple{std::move(state), node});
    }

    // TSinkTask or TCteSinkTask; `layouts` live as long as the task.
    template <class TTask>
    void InitSink(
        const TRemoteEndpoint& endpoint,
        TTask& sinkTask,
        std::span<const TValueLayout> layouts,
        NScheduler::TTaskNode* node)
    {
        if constexpr (std::is_same_v<TTask, NScheduler::TCteSinkTask>) {
            auto [code, state] = NScheduler::MakeRemoteCteSink(
                endpoint.Id, endpoint.PeerActor, endpoint.PeerTaskId, layouts, *ActorChannel, Limits);
            // A CTE sink streams its spool: an append wakes it while it waits.
            sinkTask.BindCode(std::move(code), state, [this, node] {
                SchedulerChannel->Notify(node);
            });
            state->TakeDropped = [this] {
                return TakeDropped();
            };
            SinkStates.emplace(endpoint.Id, std::tuple{std::move(state), node});
        } else {
            auto [code, state] = NScheduler::MakeRemoteSink(endpoint.Id, endpoint.PeerActor,
                endpoint.PeerTaskId, layouts, *ActorChannel, Limits);
            sinkTask.BindCode(std::move(code), state);
            state->TakeDropped = [this] {
                return TakeDropped();
            };
            SinkStates.emplace(endpoint.Id, std::tuple{std::move(state), node});
        }
    }

    void InitFilterSource(
        const TRemoteEndpoint& endpoint,
        NScheduler::TRuntimeFilterSourceTask& sourceTask,
        NScheduler::TTaskNode* node)
    {
        auto [code, state] = NScheduler::MakeRuntimeFilterSource(endpoint.Id);
        sourceTask.BindCode(std::move(code), state);
        FilterSourceStates.emplace(endpoint.Id, std::tuple{std::move(state), node});
    }

    void InitFilterSink(const TRemoteEndpoint& endpoint, NScheduler::TRuntimeFilterSinkTask& sinkTask)
    {
        auto [code, state] = NScheduler::MakeRuntimeFilterSink(
            endpoint.Id, endpoint.PeerActor, endpoint.PeerTaskId, *ActorChannel);
        sinkTask.BindCode(std::move(code), std::move(state));
    }

    TDefaultBehavior Behavior;
    std::shared_ptr<TRuntimeResources> Resources;
    NScheduler::TSchedulerSettings SchedulerSettings;
    NScheduler::TRemoteStreamLimits Limits;
    // Outlives the graph, and a scan's wake holds it: a wake after the graph is gone queues the scan
    // into a channel nobody drains, and its TNotify finds this actor gone.
    std::shared_ptr<NScheduler::TActorNotificationChannel> ActorChannel;
    // Declared before Graph and Scheduler: they point into it and die first.
    std::unique_ptr<NScheduler::TTaskGraph> OwnedGraph;
    NScheduler::TSealedTaskGraph Graph;
    std::vector<TGraphBuilt::TScan> Scans;
    std::vector<TGraphBuilt::TWindowedAggregate> WindowedAggregates;
    std::unique_ptr<NScheduler::TSchedulerChannel> SchedulerChannel;
    std::unique_ptr<NScheduler::TThreadedScheduler> Scheduler;
    TStates<NScheduler::TRemoteSourceState> SourceStates;
    TStates<NScheduler::TRemoteSinkState> SinkStates;
    TStates<NScheduler::TRuntimeFilterSourceState> FilterSourceStates;
    TActorId QueryActorId;
    // TTaskGraphMessage::ClosedWindows: without it nothing records the windows that close.
    bool ClosedWindows = false;
    // Between the graph message and its build from the compile thread.
    bool Building = false;
    // Tells the build that the actor is gone.
    std::shared_ptr<std::atomic<bool>> Stopped = std::make_shared<std::atomic<bool>>(false);
    // What peers send while the actor awaits its graph waits here until the sources are bound,
    // chunks and watermarks in one order.
    std::vector<TStreamItem> EarlyChunks;
    std::vector<TFinish> EarlyFinishes;
    std::vector<TFilterPartial> EarlyFilterPartials;
    bool Failed = false;
    // See TakeDropped.
    TDroppedRows DroppedGot;
    TDroppedRows DroppedSent;
    // See KeepClosed and TakeClosed: the windows that the watermarks of each routed remote source brought, and
    // those the result sink holds until its watermark passes their start, by the earliest close.
    std::unordered_map<uint64_t, std::vector<NQdb::TClosedWindows::TWindow>> ReceivedClosed;
    std::map<uint64_t, TClock::time_point> ResultClosed;
    uint64_t ResultBound = 0;
    std::optional<NNet::NActors::TEvent> StatusEvent;
    // Sent since the last answer of a query actor on another node.
    size_t UnansweredStatuses = 0;
};

} // namespace

NNet::NActors::IActor* CreateComputeActor(std::shared_ptr<TRuntimeResources> resources)
{
    return new TComputeActor(std::move(resources));
}

} // namespace NRemote
} // namespace NQdb
