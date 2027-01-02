#pragma once

#include <qdb/scheduler/task.h>
#include <qdb/scheduler/tasks/cte_spool.h>
#include <qdb/scheduler/tasks/runtime_adapter.h>
#include <qdb/scheduler/graph.h>
#include <qdb/scheduler/port.h>
#include <qdb/scheduler/settings/settings.h>
#include <qdb/scheduler/slot.h>
#include <qdb/scheduler/utils/mpsc.h>
#include <qdb/io/rowset_ops.h>

#include <qdbd/messages.h>

#include <algorithm>
#include <atomic>
#include <cassert>
#include <chrono>
#include <deque>
#include <functional>
#include <memory>
#include <span>
#include <string>
#include <variant>
#include <vector>

#include <coroio/actors/actor.hpp>

namespace NQdb {
namespace NScheduler {

struct TRemoteSinkState;
struct TRemoteSourceState;
struct TRuntimeFilterSinkState;

// Wakes the ComputeActor with the sink, source and runtime filter sink states and the scans that
// need it, and when a task's exception stops its scheduler. A state or scan is queued at most once,
// so queues sized by their count never fill up.
class TActorNotificationChannel {
public:
    // The worker that queues a state sends `actor` the TNotify itself, through `runtime`, the
    // pool's Home(), whose Send takes any thread.
    TActorNotificationChannel(NNet::NActors::IActorRuntime& runtime, NNet::NActors::TActorId actor,
        size_t sinks, size_t sources, size_t filterSinks = 0, size_t scans = 0)
        : Runtime(runtime)
        , Actor(actor)
        , SinkReady(std::max<size_t>(sinks, 2)) // 2 is the queue minimum
        , SourceReady(std::max<size_t>(sources, 2))
        , FilterSinkReady(std::max<size_t>(filterSinks, 2))
        , ScanReady(std::max<size_t>(scans, 2))
        , ScanQueued(scans)
    { }

    TMPSCQueue<TRemoteSinkState*>& SinkQueue() {
        return SinkReady;
    }

    TMPSCQueue<TRemoteSourceState*>& SourceQueue() {
        return SourceReady;
    }

    TMPSCQueue<TRuntimeFilterSinkState*>& FilterSinkQueue() {
        return FilterSinkReady;
    }

    TMPSCQueue<size_t>& ScanQueue() {
        return ScanReady;
    }

    void Notify(TRemoteSinkState* state) {
        Push(SinkReady, state);
    }

    void Notify(TRemoteSourceState* state) {
        Push(SourceReady, state);
    }

    void Notify(TRuntimeFilterSinkState* state) {
        Push(FilterSinkReady, state);
    }

    // The source of the actor's scan `scan` got rows or their end while its task waited. The flag,
    // not the wait, keeps a scan queued once: a one-off scheduler wake may run it meanwhile.
    void NotifyScan(size_t scan) {
        if (!ScanQueued[scan].exchange(true)) {
            Push(ScanReady, scan);
        }
    }

    // The rows of the scan `scan` are due at `time`: the actor wakes it then. A timer left when the
    // actor is gone finds no one.
    void NotifyScanAt(size_t scan, NNet::TTime time) {
        Runtime.Schedule<NRemote::TScanDue>(time, Actor, Actor, NRemote::TScanDue{.Scan = scan});
    }

    // The actor's, before it schedules the scan: a wake after it queues the scan again.
    void TakeScan(size_t scan) {
        ScanQueued[scan].store(false);
    }

    // The scheduler's failure notifier: the actor then fails the query with the scheduler's Failure().
    void NotifyFailure() {
        SchedulerFailed.store(true);
        SendWakeup();
    }

    bool Failed() const {
        return SchedulerFailed.load();
    }

    // The actor calls it before it drains the queues, so a push after the drain sends a new wakeup.
    void ReleaseWakeup() {
        WakeupInFlight.store(false, std::memory_order_release);
        // Store-then-load against the queue pops: needs a full fence, or a push and this clear can miss each other.
        std::atomic_thread_fence(std::memory_order_seq_cst);
    }

private:
    template <class T>
    void Push(TMPSCQueue<T>& queue, T value) {
        [[maybe_unused]] const bool pushed = queue.TryPush(std::move(value));
        assert(pushed);
        SendWakeup();
    }

    void SendWakeup() {
        if (ClaimWakeup()) {
            Runtime.Send<NRemote::TNotify>(Actor, Actor, NRemote::TNotify{});
        }
    }

    // True for the caller that must send the actor a TNotify; the others find one in flight.
    bool ClaimWakeup() {
        // Pairs with the fence in ReleaseWakeup: the queue push or failure before it and the flag read cannot both miss.
        std::atomic_thread_fence(std::memory_order_seq_cst);
        return !WakeupInFlight.exchange(true, std::memory_order_acq_rel);
    }

    NNet::NActors::IActorRuntime& Runtime;
    NNet::NActors::TActorId Actor;
    std::atomic<bool> WakeupInFlight{false};
    TMPSCQueue<TRemoteSinkState*> SinkReady;
    TMPSCQueue<TRemoteSourceState*> SourceReady;
    TMPSCQueue<TRuntimeFilterSinkState*> FilterSinkReady;
    TMPSCQueue<size_t> ScanReady;
    std::vector<std::atomic<bool>> ScanQueued;
    std::atomic<bool> SchedulerFailed{false};
};

// Flow control of one remote stream, in serialized bytes of row sets. A sink
// queues at most OutboxBytes (and OutboxCapacity row sets) for the actor, which
// packs them into chunks and keeps at most WindowBytes unconfirmed. A chunk
// closes once it holds ChunkBytes, so its last row set may overshoot it; so
// may the last row set the outbox takes. The peer's inbox holds WindowChunks
// chunks, so that many may be unconfirmed too. A watermark counts as a chunk
// of 0 bytes.
struct TRemoteStreamLimits {
    size_t OutboxCapacity = TTransportSettings{}.OutboxRowSets;
    size_t OutboxBytes = TTransportSettings{}.OutboxBytes;
    size_t ChunkBytes = TTransportSettings{}.ChunkBytes;
    size_t WindowBytes = TTransportSettings{}.WindowBytes;
    size_t WindowChunks = TTransportSettings{}.WindowChunks;
    // Send a partial chunk only when the outbox is full or the input has
    // finished: for a stream its receiver reads after the finish (a CTE spool).
    bool FullChunks = false;

    static TRemoteStreamLimits From(const TTransportSettings& settings) {
        return {
            .OutboxCapacity = settings.OutboxRowSets,
            .OutboxBytes = settings.OutboxBytes,
            .ChunkBytes = settings.ChunkBytes,
            .WindowBytes = settings.WindowBytes,
            .WindowChunks = settings.WindowChunks,
        };
    }
};

// Worker -> ComputeActor. The sink task writes row sets and watermarks into a
// bounded outbox, in its input's order; the actor is its only consumer. The
// external id of the sink node is kept here so the actor can wake the node with
// Graph.ExternalNode(Id). The actor numbers the chunks and watermarks it sends
// from 1.
struct TRemoteSinkState {
    TRemoteSinkState(
        uint64_t id,
        NNet::NActors::TActorId actorId,
        uint64_t dstTaskId,
        std::span<const TValueLayout> descriptor,
        TActorNotificationChannel& actorChannel,
        TRemoteStreamLimits limits = {});
    ~TRemoteSinkState();

    // TSinkCode::TWrite and TCteSinkCode::TWrite: OK or WAITING (the outbox is full).
    ETaskResult Write(const TRowSet& rowSet, uint32_t segment = 0);
    // TSinkCode::TWriteWatermark: OK or WAITING (the outbox is full).
    ETaskResult WriteWatermark(TWatermark watermark);
    // TSinkCode::TFinish
    ETaskResult Finish();

    // ComputeActor side. While the window is open, packs the queued row sets
    // into chunks and passes each to `send`; a chunk takes what is queued and
    // never waits for more. A queued watermark ends the chunk before it and
    // goes to `send` alone, as a TWatermarkMessage. Calls `finish` once after
    // the last item of a finished sink. Queued stays set while the actor owns
    // the state: from the queue pop until the outbox is empty, or parked on a
    // closed window until Confirm resumes the drain.
    template <class TSend, class TSendFinish>
    void Drain(TSend&& send, TSendFinish&& finish) {
        for (;;) {
            while (WindowOpen() && SendQueued(send)) {
            }
            // Finish follows the last Write, so Written is final once InputFinished is set.
            if (InputFinished.load() && Popped == Written) {
                if (!FinishSent) {
                    FinishSent = true;
                    finish();
                }
                return;
            }
            if (!WindowOpen()) {
                Parked = true;
                return;
            }
            Queued.store(false);
            // Store-buffering with the worker's push: the pop must not run before the store.
            std::atomic_thread_fence(std::memory_order_seq_cst);
            // A Write or Finish that saw Queued set did not notify: look again.
            if (!SendQueued(send) && !InputFinished.load()) {
                return;
            }
            if (Queued.exchange(true)) {
                return; // a worker queued this state again
            }
        }
    }

    // ComputeActor side, on TDataConfirm. False if lastApplied was never sent.
    template <class TSend, class TSendFinish>
    bool Confirm(uint64_t lastApplied, TSend&& send, TSendFinish&& finish) {
        if (lastApplied > Sent) {
            return false;
        }
        for (; Confirmed < lastApplied; ++Confirmed) {
            InFlightBytes -= InFlight.front();
            InFlight.pop_front();
        }
        if (Parked && WindowOpen()) {
            Parked = false;
            Drain(send, finish);
        }
        return true;
    }

    void SendQueue(NNet::NActors::TActorContext::TPtr& ctx);
    bool OnConfirm(uint64_t lastApplied, NNet::NActors::TActorContext::TPtr& ctx);

    const uint64_t Id;
    NNet::NActors::TActorId ActorId;
    uint64_t DstTaskId;
    std::span<const TValueLayout> Descriptor;
    TActorNotificationChannel& ActorChannel;
    const TRemoteStreamLimits Limits;
    // Actor only, set by the compute actor: the dropped rows its watermarks and finish carry
    // (TWatermarkMessage::Dropped, TFinish::Dropped).
    std::function<TDroppedRows()> TakeDropped;
    // A row set and its bytes, counted once by the worker, or a watermark of 0 bytes.
    struct TQueued {
        TSlot Item{};
        uint64_t Bytes = 0;
        uint32_t Segment = 0;
    };
    TMPSCQueue<TQueued> Outbox;
    std::atomic<uint64_t> QueuedBytes = 0;
    // FullChunks: the outbox is full of row sets that make less than a chunk.
    std::atomic<bool> Flush = false;
    std::atomic<bool> Queued = false;
    std::atomic<bool> InputFinished = false;
    uint64_t Written = 0; // worker only until InputFinished: items pushed into the outbox
    // Actor only: items taken from the outbox, the last sent and the last
    // confirmed Seq, and the bytes of each unconfirmed chunk.
    uint64_t Popped = 0;
    uint64_t Sent = 0;
    uint64_t Confirmed = 0;
    std::deque<uint64_t> InFlight;
    uint64_t InFlightBytes = 0;
    bool Parked = false;
    bool FinishSent = false;
    // A copy of Descriptor that the chunks keep until the loop of the node's socket has
    // written them, which may be after the task is gone.
    std::shared_ptr<const std::vector<TValueLayout>> OwnedDescriptor;

private:
    // A full chunk; the outbox may hold less than ChunkBytes.
    size_t FullChunkBytes() const {
        return std::min(Limits.ChunkBytes, Limits.OutboxBytes);
    }

    bool WindowOpen() const {
        return InFlightBytes < Limits.WindowBytes && Sent - Confirmed < Limits.WindowChunks;
    }

    // Packs queued row sets up to ChunkBytes into the next chunk, or sends the
    // watermark at the head alone; false if nothing is queued.
    template <class TSend>
    bool SendQueued(TSend& send) {
        if (Limits.FullChunks && QueuedBytes.load() < FullChunkBytes() && !InputFinished.load()
            && !Flush.exchange(false))
        {
            return false;
        }
        std::vector<TRowSet> rowSets;
        std::vector<uint32_t> segments;
        uint64_t bytes = 0;
        while (bytes < Limits.ChunkBytes) {
            // A watermark never joins a chunk: the row sets before it go first.
            const auto* next = Outbox.Front();
            if (!next || (next->Item.IsWatermark() && !rowSets.empty())) {
                break;
            }
            const auto queued = *next;
            Outbox.Pop();
            ++Popped;
            if (queued.Item.IsWatermark()) {
                InFlight.push_back(0);
                const auto& mark = queued.Item.Watermark;
                const auto age = std::chrono::duration_cast<std::chrono::microseconds>(
                    std::chrono::steady_clock::now() - mark.Reached);
                NRemote::TWatermarkMessage watermark{.DstTaskId = DstTaskId, .Seq = ++Sent, .Time = mark.Time,
                    .Idle = mark.Idle(), .Age = static_cast<uint64_t>(age.count())};
                if (TakeDropped) {
                    watermark.Dropped = TakeDropped();
                }
                send(std::move(watermark));
                return true;
            }
            QueuedBytes.fetch_sub(queued.Bytes);
            rowSets.push_back(queued.Item.RowSet);
            segments.push_back(queued.Segment);
            bytes += queued.Bytes;
        }
        if (rowSets.empty()) {
            return false;
        }
        InFlight.push_back(bytes);
        InFlightBytes += bytes;
        send(NRemote::TDataChunk(DstTaskId, ++Sent, std::move(rowSets), Descriptor.data(), std::move(segments)));
        return true;
    }

    void Send(NNet::NActors::TActorContext::TPtr& ctx, NRemote::TDataChunk&& chunk);
    void Send(NNet::NActors::TActorContext::TPtr& ctx, NRemote::TWatermarkMessage&& watermark);
    void SendFinish(NNet::NActors::TActorContext::TPtr& ctx);
};

// ComputeActor -> worker. The actor pushes received chunks and watermarks into
// a bounded inbox and then wakes the source node with Graph.ExternalNode(Id).
// An item is applied once Next takes it from the inbox; the worker then wakes
// the actor, which confirms the last applied Seq to the peer sink (PeerActor,
// PeerTaskId).
struct TRemoteSourceState {
    // A CTE stream (`cte`) takes no watermark.
    TRemoteSourceState(
        uint64_t id,
        NNet::NActors::TActorId peerActor,
        uint64_t peerTaskId,
        TActorNotificationChannel& actorChannel,
        size_t inboxCapacity = TRemoteStreamLimits{}.WindowChunks,
        bool cte = false);

    // ComputeActor side: a TDataChunk, built in its inbox cell, or a TWatermarkMessage, dated
    // back by its Age as it arrives. False if its Seq is not the next one or the inbox is full;
    // it is then left untouched. The peer keeps at most its window of items unconfirmed, so
    // an inbox that holds the window never fills up.
    template <class TItem>
    bool Push(TItem&& item) {
        const auto seq = item.Seq;
        if (seq != Received + 1 || !Inbox.TryPush(Arrived(std::move(item)))) {
            return false;
        }
        Received = seq;
        return true;
    }
    void Finish();

    // ComputeActor side, on a wake: the last applied Seq if it moved since the
    // previous call, else 0.
    uint64_t TakeApplied();
    void SendConfirm(NNet::NActors::TActorContext::TPtr& ctx);

    // TSourceCode::TNext and TCteSourceCode::TNext. A watermark that rises, an idle mark (also
    // one at the same time after a chunk) and the watermark that ends it end the run with
    // WAITING: TSourceTask then pushes Watermark() in its place and answers OK. One that goes
    // down, or any in a CTE stream, throws std::logic_error.
    ETaskResult Next(TRowSet& rowSet, uint32_t& segment);
    // TSourceCode::TGetWatermark: the last watermark Next took.
    TWatermark Watermark() const;

    const uint64_t Id;
    NNet::NActors::TActorId PeerActor;
    uint64_t PeerTaskId;
    TActorNotificationChannel& ActorChannel;
    // The chunks release the rows they still hold.
    TMPSCQueue<std::variant<NRemote::TDataChunk, TWatermark>> Inbox;
    std::atomic<bool> Finished = false;
    std::atomic<uint64_t> Applied = 0; // worker: the Seq of the last item taken from the inbox
    std::atomic<bool> Queued = false;
    // Actor only: the last received and the last confirmed Seq.
    uint64_t Received = 0;
    uint64_t Confirmed = 0;

private:
    static NRemote::TDataChunk&& Arrived(NRemote::TDataChunk&& chunk) {
        return std::move(chunk);
    }
    static TWatermark Arrived(const NRemote::TWatermarkMessage& message);
    // Takes inbox items until Current holds a row set (OK), a watermark rises or turns idle
    // or back (WATERMARK), or the inbox is empty (NO_DATA).
    EFetchResult Take();

    const bool Cte;
    // Worker only: the chunk being handed out, its next row set and the last watermark.
    NRemote::TDataChunk Current;
    size_t CurrentPos = 0;
    TWatermark LastWatermark;
};

// Worker -> ComputeActor: a runtime filter sink task hands its partial over
// once and queues the state; the actor then sends it to the source PeerTaskId
// of PeerActor.
struct TRuntimeFilterSinkState {
    TRuntimeFilterSinkState(
        uint64_t id,
        NNet::NActors::TActorId peerActor,
        uint64_t peerTaskId,
        TActorNotificationChannel& actorChannel);

    // TRuntimeFilterSinkCode::TSend
    void Send(TRuntimeFilterPartial&& partial);
    // ComputeActor side, once the state is popped from the queue.
    void SendPartial(NNet::NActors::TActorContext::TPtr& ctx);

    const uint64_t Id;
    NNet::NActors::TActorId PeerActor;
    uint64_t PeerTaskId;
    TActorNotificationChannel& ActorChannel;
    // Written before the state is queued, read after it is popped.
    TRuntimeFilterPartial Partial;
};

// ComputeActor -> worker: the actor puts the received partial here and wakes
// the source node, whose task takes it once.
struct TRuntimeFilterSourceState {
    explicit TRuntimeFilterSourceState(uint64_t id);

    // ComputeActor side. False if a partial already came.
    bool Push(TRuntimeFilterPartial&& partial);
    // TRuntimeFilterSourceCode::TTake
    bool Take(TRuntimeFilterPartial& partial);

    const uint64_t Id;
    // Written before Arrived is set.
    TRuntimeFilterPartial Partial;
    std::atomic<bool> Arrived = false;
    // Actor only.
    bool Received = false;
};

// Empty if every endpoint names its own node of the matching task type
// (TSourceTask for Source, TSinkTask for Sink, TRuntimeFilterSourceTask and
// TRuntimeFilterSinkTask for the filter kinds, TCteSourceTask and TCteSinkTask
// for the CTE kinds) built with empty code, and every
// such task with empty code has an endpoint, and every sink task has an input
// connection with row layouts; otherwise the first problem.
std::string ValidateEndpoints(
    const TSealedTaskGraph& graph,
    std::span<const NRemote::TRemoteEndpoint> endpoints);

// Code and state for TSinkTask / TSourceTask.
std::pair<std::shared_ptr<const TSinkCode>, std::shared_ptr<TRemoteSinkState>> MakeRemoteSink(
    uint64_t id,
    NNet::NActors::TActorId actorId,
    uint64_t dstTaskId,
    std::span<const TValueLayout> descriptor,
    TActorNotificationChannel& actorChannel,
    TRemoteStreamLimits limits = {});

std::pair<std::shared_ptr<const TSourceCode>, std::shared_ptr<TRemoteSourceState>> MakeRemoteSource(
    uint64_t id,
    NNet::NActors::TActorId peerActor,
    uint64_t peerTaskId,
    TActorNotificationChannel& actorChannel,
    size_t inboxCapacity = TRemoteStreamLimits{}.WindowChunks);

// Code and state for TCteSinkTask / TCteSourceTask: the remote ones that carry
// the segment of each batch.
std::pair<std::shared_ptr<const TCteSinkCode>, std::shared_ptr<TRemoteSinkState>> MakeRemoteCteSink(
    uint64_t id,
    NNet::NActors::TActorId actorId,
    uint64_t dstTaskId,
    std::span<const TValueLayout> descriptor,
    TActorNotificationChannel& actorChannel,
    TRemoteStreamLimits limits = {});

std::pair<std::shared_ptr<const TCteSourceCode>, std::shared_ptr<TRemoteSourceState>> MakeRemoteCteSource(
    uint64_t id,
    NNet::NActors::TActorId peerActor,
    uint64_t peerTaskId,
    TActorNotificationChannel& actorChannel,
    size_t inboxCapacity = TRemoteStreamLimits{}.WindowChunks);

// Code and state for TRuntimeFilterSinkTask / TRuntimeFilterSourceTask.
std::pair<std::shared_ptr<const TRuntimeFilterSinkCode>, std::shared_ptr<TRuntimeFilterSinkState>>
MakeRuntimeFilterSink(
    uint64_t id,
    NNet::NActors::TActorId peerActor,
    uint64_t peerTaskId,
    TActorNotificationChannel& actorChannel);

std::pair<std::shared_ptr<const TRuntimeFilterSourceCode>, std::shared_ptr<TRuntimeFilterSourceState>>
MakeRuntimeFilterSource(uint64_t id);

} // namespace NScheduler
} // namespace NQdb
