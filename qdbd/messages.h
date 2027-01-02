#pragma once
#include <coroio/actors/actor.hpp>
#include <qdb/exec/runtime_filter.h>
#include <qdb/io/lateness.h>
#include <qdb/io/rowset.h>
#include <qdb/io/rowset_ops.h>
#include <qdb/scheduler/graph.h>
#include <qdb/utils/binary_io.h>

#include <qumir/error.h>

#include <expected>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>
#include <variant>
#include <vector>

namespace NQdb {

// An actor id goes as in the header of every frame.
template <>
inline constexpr bool IsPlainBytes<NNet::NActors::TActorId> = true;
template <>
inline constexpr bool IsPlainBytes<TRuntimeFilterKeyRange> = true;

namespace NScheduler {
class TKernelTask;
class TSourceTask;
}

namespace NRemote {

struct TWakeUp {
    static constexpr NNet::NActors::TMessageId MessageId = 10;
};

// The compute actor to itself: its notification queues have entries to drain.
struct TNotify {
    static constexpr NNet::NActors::TMessageId MessageId = 11;
    using LocalMessage = void;
};

// The compute actor to itself, at the time the rows of its scan `Scan` are due (TSourceWake).
struct TScanDue {
    static constexpr NNet::NActors::TMessageId MessageId = 12;
    using LocalMessage = void;
    size_t Scan = 0;
};

struct TPing {
    static constexpr NNet::NActors::TMessageId MessageId = 100;
    uint64_t TotalSlots = 0;
    uint64_t UsedSlots = 0;
    uint64_t CpuTime = 0;
    bool Forwarded = false;
};

// Query -> Scheduler: select nodes; Collector -> LocalScheduler: create actors [private protocol].
struct TSpawnComputeActor {
    static constexpr NNet::NActors::TMessageId MessageId = 101;
    uint32_t Count = 1;
    bool Forwarded = false;
};

// Scheduler -> Query: distinct LocalSchedulerIds; LocalScheduler -> Collector -> Query: compute IDs.
struct TSpawnComputeActorResponse {
    static constexpr NNet::NActors::TMessageId MessageId = 102;
    std::vector<NNet::NActors::TActorId> ActorIds;
    std::string Error;

    void Fields(this auto& self, auto& v)
    {
        v(self.ActorIds);
        v(self.Error);
    }
};

// The receiving RemoteSource is selected by DstTaskId and pushes the row sets
// into its own output lane in order; a sink packs consecutive small row sets
// into one chunk. The chunk owns one reference to each row set and releases
// those no receiver takes, so a chunk nobody handles frees its rows too. Within
// a node the receiver gets the sender's chunk; for another node it is
// serialized, then destroyed.
struct TDataChunk {
    static constexpr NNet::NActors::TMessageId MessageId = 200;
    // A received chunk's row sets point into its payload only if the payload is 16-byte aligned.
    static constexpr size_t PayloadAlignment = 16;
    uint64_t DstTaskId = 0;
    // Numbers the chunks and watermarks of one DstTaskId from 1; TDataConfirm acknowledges them.
    uint64_t Seq = 0;
    // Each held while RefCount > 0; a view with RefCount 0 is never released.
    std::vector<TRowSet> RowSets;
    // The sender's value layouts, one per column; null in a received chunk.
    const TValueLayout* Descriptor = nullptr;
    // The CTE spool segment of each row set, or empty for segment 0 of all.
    std::vector<uint32_t> Segments;

    TDataChunk() = default;

    TDataChunk(
        uint64_t dstTaskId,
        uint64_t seq,
        std::vector<TRowSet> rowSets,
        const TValueLayout* descriptor = nullptr,
        std::vector<uint32_t> segments = {})
        : DstTaskId(dstTaskId)
        , Seq(seq)
        , RowSets(std::move(rowSets))
        , Descriptor(descriptor)
        , Segments(std::move(segments))
    {}

    TDataChunk(TDataChunk&& other) noexcept
        : DstTaskId(other.DstTaskId)
        , Seq(other.Seq)
        , RowSets(other.Take())
        , Descriptor(other.Descriptor)
        , Segments(std::exchange(other.Segments, {}))
    {}

    TDataChunk& operator=(TDataChunk&& other) noexcept
    {
        if (this != &other) {
            ReleaseRowSets();
            DstTaskId = other.DstTaskId;
            Seq = other.Seq;
            RowSets = other.Take();
            Descriptor = other.Descriptor;
            Segments = std::exchange(other.Segments, {});
        }
        return *this;
    }

    uint32_t Segment(size_t index) const
    {
        return Segments.empty() ? 0 : Segments[index];
    }

    ~TDataChunk()
    {
        ReleaseRowSets();
    }

    // Hands the references over: the chunk then holds none.
    std::vector<TRowSet> Take()
    {
        return std::exchange(RowSets, {});
    }

private:
    void ReleaseRowSets()
    {
        for (auto& rowSet : RowSets) {
            if (rowSet.RefCount > 0) {
                Release(&rowSet);
            }
        }
        RowSets.clear();
    }
};

// An event-time watermark of a sink's input lane (NScheduler::TWatermark), or with Idle its
// idle mark. It takes the next Seq of its DstTaskId, between the chunks it came between, so the
// gap check and TDataConfirm treat it as a chunk of 0 bytes. It carries the query's progress
// while it runs, as TFinish does at the end: the dropped rows that no message of the sender
// carried before, and Age, the microseconds since the stream scans reached Time on the sender's
// clock when it sent the watermark; the clocks of two nodes are never compared.
struct TWatermarkMessage {
    static constexpr NNet::NActors::TMessageId MessageId = 208;
    uint64_t DstTaskId = 0;
    uint64_t Seq = 0;
    uint64_t Time = 0;
    bool Idle = false;
    TDroppedRows Dropped;
    uint64_t Age = 0;
};

// What a sink sends its source, in Seq order.
using TStreamItem = std::variant<TDataChunk, TWatermarkMessage>;

// The receiving RemoteSource is selected by DstTaskId and finishes its own output lane.
struct TFinish {
    static constexpr NNet::NActors::TMessageId MessageId = 201;
    uint64_t DstTaskId = 0;
    // The late and the duplicate rows the sender's scans dropped and the late window rows its windowed
    // aggregates dropped, and those of the finishes and watermarks it got, which no finish or watermark
    // of its own carried before: the result sink's watermarks and finish bring the query actor all of them.
    TDroppedRows Dropped;
};

// The consumer's source task has taken every chunk up to LastApplied; SinkId
// selects the producer's sink, which may then send more. A client confirms the
// parts of its answer to the query actor the same way, once it has written them.
struct TDataConfirm {
    static constexpr NNet::NActors::TMessageId MessageId = 203;
    uint64_t SinkId = 0;
    uint64_t LastApplied = 0;
};

// Runtime filter sink -> source: the merged partial of a fragment's build
// lanes. The receiving source is selected by DstTaskId; there is no confirm.
struct TFilterPartial {
    static constexpr NNet::NActors::TMessageId MessageId = 206;
    uint64_t DstTaskId = 0;
    TRuntimeFilterPartial Partial;

    void Fields(this auto& self, auto& v)
    {
        v(self.DstTaskId);
        v(self.Partial.Producers);
        v(self.Partial.BuildRows);
        v(self.Partial.ExactSetOverflowed);
        v(self.Partial.Hashes);
        v(self.Partial.BloomWords);
        v(self.Partial.KeyRanges);
    }
};

// Compute actor -> query actor, periodically while the graph runs: the actor is alive.
struct TComputeStatus {
    static constexpr NNet::NActors::TMessageId MessageId = 204;
};

// Query actor -> its compute actor on another node, the answer to each TComputeStatus: the query is alive.
struct TQueryStatus {
    static constexpr NNet::NActors::TMessageId MessageId = 207;
};

// Compute actor -> query actor: a protocol or startup error; the query actor decides what to do.
struct TComputeError {
    static constexpr NNet::NActors::TMessageId MessageId = 205;
    std::string Message;

    void Fields(this auto& self, auto& v)
    {
        v(self.Message);
    }
};

enum class ERemoteEndpointKind {
    Source,
    Sink,
    FilterSource,
    FilterSink,
    CteSource,
    CteSink,
};

// Id is the node's external id in the graph; routing lives here, not in the graph.
struct TRemoteEndpoint {
    uint64_t Id = 0;
    ERemoteEndpointKind Kind = ERemoteEndpointKind::Source;
    // Sink: where the rows or the partial go. Source: where the confirms go (the
    // peer sink).
    NNet::NActors::TActorId PeerActor;
    uint64_t PeerTaskId = 0;

    void Fields(this auto& self, auto& v)
    {
        v(self.Id);
        v(self.Kind);
        if (self.Kind > ERemoteEndpointKind::CteSink) {
            throw std::runtime_error("invalid remote endpoint kind");
        }
        v(self.PeerActor);
        v(self.PeerTaskId);
    }
};

// Query actor -> compute actor: the graph to run, which the compute actor builds and owns.
struct TTaskGraphMessage {
    static constexpr NNet::NActors::TMessageId MessageId = 202;
    // SerializeGraphSpec bytes.
    std::string Spec;
    // SerializeKernelImage bytes of the query's kernels, which the spec's records index.
    std::string KernelImage;
    std::vector<TRemoteEndpoint> Endpoints;

    void Fields(this auto& self, auto& v)
    {
        v(self.Spec);
        v(self.KernelImage);
        v(self.Endpoints);
    }
};

// TODO: Fetch is local, do we need a message for it ?

// client-side
// Client -> gateway: a query actor for one query. The client then sends it
// TExecuteQuery, TFetchQueryResult for each further part of the answer and,
// once nobody waits for the answer, TCancelQuery.
struct TSpawnQueryActor {
    static constexpr NNet::NActors::TMessageId MessageId = 1002;
    using LocalMessage = void;
};

struct TSpawnQueryActorResponse {
    static constexpr NNet::NActors::TMessageId MessageId = 1003;
    using LocalMessage = void;
    NNet::NActors::TActorId ActorId;
};

// The query stops its compute actors on every node and answers with an error.
struct TCancelQuery {
    static constexpr NNet::NActors::TMessageId MessageId = 1004;
    using LocalMessage = void;
};

struct TExecuteQuery {
    static constexpr NNet::NActors::TMessageId MessageId = 1000;
    using LocalMessage = void;
    std::string Query;
    // The scheduler workers to lower the plan for, e.g. those of the whole
    // cluster; without it the query actor's own settings decide.
    std::optional<size_t> PlanWidth;
    // The client takes the query's progress (TExecuteQueryResponse::Progress), also in parts
    // without rows.
    bool Progress = false;
};

// What a distributed run spent, like the local run: Planning is prepare after
// parsing, KernelBuild waits for the tables' Prepare, then lowers, seals and
// splits the graph, Jit builds the kernel image. Execute runs from sending the fragments to the last chunk, so it
// includes the compute actors' image load and the waits for a slow client.
// Parsing and the wait for the compute actors are in no phase.
struct TQueryTiming {
    uint64_t Rows = 0;
    // The late and the duplicate rows the stream scans dropped and the late window rows the windowed
    // aggregates dropped (wiki Stream-correctness-plan).
    TDroppedRows Dropped;
    double Planning = 0;
    double KernelBuild = 0;
    double Jit = 0;
    double Execute = 0;
};

// The query's progress since the last part (wiki Stream-correctness-plan, stage 6): the window
// bound at the result sink's input, the output of the last merge before it (HOP's W', the start of
// the first window that holds the event-time W, in the units of the stream's time column); its close
// delay, the microseconds from the stream scans reaching W to the result sink sending the bound after
// the rows of the windows before it; the dropped rows so far.
struct TQueryProgress {
    uint64_t WindowBound = 0;
    uint64_t CloseDelay = 0;
    TDroppedRows Dropped;
};

// Query actor -> client: the next part of the answer, sent as soon as the rows come.
// An error ends the answer, also after parts with rows.
struct TExecuteQueryResponse {
    static constexpr NNet::NActors::TMessageId MessageId = 1001;
    using LocalMessage = void;
    std::expected<std::string, NQumir::TError> Response;
    // The error is a lack of compute nodes, not a bad query: the client may retry.
    bool Unavailable = false;
    // Set for an executed query only; Rows, Dropped and Execute are final in the last part.
    std::optional<TQueryTiming> Timing;
    // For a client that takes progress: set when W rose since the last part, the last part too.
    std::optional<TQueryProgress> Progress;
    // The result row type in qumir core syntax, for X-Qdb-Schema: in the first part of an executed query only.
    std::string Schema;
    // More parts follow: the client asks for the next one with TFetchQueryResult, and
    // confirms this one with TDataConfirm of Seq once written, which lets the rows flow.
    bool More = false;
    uint64_t Seq = 0;
};

// Client -> query actor, after each part with More: the answer is the next part.
// Sent before the client writes the part, so the query always has a fetch to end with.
struct TFetchQueryResult {
    static constexpr NNet::NActors::TMessageId MessageId = 1005;
    using LocalMessage = void;
};

// The compile thread -> an actor that sent it a job (qdbd/actors/compile_thread.h).
// Query actor: the plan is lowered into the query's build, or the query ends with
// Answer, the EXPLAIN text or the error.
struct TQueryLowered {
    static constexpr NNet::NActors::TMessageId MessageId = 1100;
    using LocalMessage = void;
    std::optional<std::expected<std::string, NQumir::TError>> Answer;
};

// Query actor: one graph message per fragment, or why the graph cannot be split.
struct TQueryFragments {
    static constexpr NNet::NActors::TMessageId MessageId = 1101;
    using LocalMessage = void;
    std::expected<std::vector<TTaskGraphMessage>, std::string> Fragments;
};

// Compute actor: the graph of its TTaskGraphMessage, or why it cannot run.
struct TGraphBuilt {
    static constexpr NNet::NActors::TMessageId MessageId = 1102;
    using LocalMessage = void;
    std::unique_ptr<NScheduler::TTaskGraph> Graph;
    NScheduler::TSealedTaskGraph Sealed;
    std::vector<TRemoteEndpoint> Endpoints;
    struct TScan {
        NScheduler::TTaskNode* Node = nullptr;
        // The node's task, or the one the kernel task of its fused pipeline owns.
        NScheduler::TSourceTask* Task = nullptr;
    };
    // Their sources may wait for rows from outside: the actor binds their wakes.
    std::vector<TScan> Scans;
    // Those of a windowed aggregate drop the late rows of closed windows (TKernelTask::LateWindowRows).
    std::vector<NScheduler::TKernelTask*> Kernels;
    std::string Error;
};

template<typename TMessagesFactory>
inline void RegisterMessages(TMessagesFactory& factory) {
    factory.template RegisterSerializer<TWakeUp>();
    factory.template RegisterSerializer<TPing>();
    factory.template RegisterSerializer<TSpawnComputeActor>();
    factory.template RegisterSerializer<TSpawnComputeActorResponse>();
    factory.template RegisterSerializer<TDataChunk>();
    factory.template RegisterSerializer<TWatermarkMessage>();
    factory.template RegisterSerializer<TFinish>();
    factory.template RegisterSerializer<TDataConfirm>();
    factory.template RegisterSerializer<TFilterPartial>();
    factory.template RegisterSerializer<TComputeStatus>();
    factory.template RegisterSerializer<TQueryStatus>();
    factory.template RegisterSerializer<TComputeError>();
    factory.template RegisterSerializer<TTaskGraphMessage>();
    factory.template RegisterSerializer<TSpawnQueryActor>();
    factory.template RegisterSerializer<TSpawnQueryActorResponse>();
    factory.template RegisterSerializer<TCancelQuery>();
    factory.template RegisterSerializer<TExecuteQuery>();
    factory.template RegisterSerializer<TExecuteQueryResponse>();
    factory.template RegisterSerializer<TFetchQueryResult>();
}


} // namespace NRemote
} // namespace NQdb
