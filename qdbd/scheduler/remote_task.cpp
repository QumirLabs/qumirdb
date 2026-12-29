#include "remote_task.h"
#include "qdb/scheduler/connection.h"

#include <qdbd/messages.h>
#include <qdbd/serialization.h>

#include <coroio/actors/actorsystem.hpp>

#include <chrono>
#include <optional>
#include <stdexcept>
#include <unordered_set>
#include <variant>

namespace NQdb {
namespace NScheduler {

using namespace NRemote;

namespace {

// The loop of the node's socket writes and destroys it, maybe after the task is gone: it keeps
// the layouts, and its row sets are its own copies that own their data (see AdoptKernelOwnedRowSet).
struct TChunkWithLayouts : TDataChunk {
    TChunkWithLayouts(TDataChunk&& chunk, std::shared_ptr<const std::vector<TValueLayout>> layouts)
        : TDataChunk(std::move(chunk))
        , Layouts(std::move(layouts))
    {
        Descriptor = Layouts->data();
    }

    std::shared_ptr<const std::vector<TValueLayout>> Layouts;
};

} // namespace

TRemoteSinkState::TRemoteSinkState(
    uint64_t id,
    NNet::NActors::TActorId actorId,
    uint64_t dstTaskId,
    std::span<const TValueLayout> descriptor,
    TActorNotificationChannel& actorChannel,
    TRemoteStreamLimits limits)
    : Id(id)
    , ActorId(actorId)
    , DstTaskId(dstTaskId)
    , Descriptor(descriptor)
    , ActorChannel(actorChannel)
    , Limits(limits)
    , Outbox(limits.OutboxCapacity)
    , OwnedDescriptor(std::make_shared<const std::vector<TValueLayout>>(descriptor.begin(), descriptor.end()))
{ }

TRemoteSinkState::~TRemoteSinkState() {
    TQueued queued;
    while (Outbox.TryPop(queued)) {
        if (!queued.Item.IsWatermark()) {
            Release(&queued.Item.RowSet);
        }
    }
}

ETaskResult TRemoteSinkState::Write(const TRowSet& rowSet, uint32_t segment) {
    if (QueuedBytes.load() >= Limits.OutboxBytes) {
        return ETaskResult::WAITING;
    }
    // A row set that does not match the layouts fails on the actor.
    const bool matches = static_cast<size_t>(rowSet.ColumnCount) == Descriptor.size();
    const auto bytes = matches ? RowSetWireSize(rowSet, Descriptor) : 0;
    // TSinkTask releases its reference after Write. The outbox copy owns the
    // one taken here and is released by whoever drains it.
    auto& task = const_cast<TRowSet&>(rowSet);
    Retain(&task);
    TQueued queued{.Item = {.RowSet = task}, .Bytes = bytes, .Segment = segment};
    queued.Item.RowSet.RefCount = 1;
    // Counted before the push, so the actor's pop never takes the count below zero.
    const auto queuedBytes = QueuedBytes.fetch_add(queued.Bytes) + queued.Bytes;
    const bool pushed = Outbox.TryPush(std::move(queued));
    if (pushed) {
        ++Written;
    } else {
        QueuedBytes.fetch_sub(queued.Bytes);
        --task.RefCount;
        if (!Limits.FullChunks) {
            return ETaskResult::WAITING;
        }
        Flush.store(true);
    }
    // Pairs with the fence in Drain: the push must be visible before Queued is read.
    std::atomic_thread_fence(std::memory_order_seq_cst);
    // A full-chunk stream wakes the actor only once there is a chunk to send.
    if ((!Limits.FullChunks || !pushed || queuedBytes >= FullChunkBytes()) && !Queued.exchange(true)) {
        ActorChannel.Notify(this);
    }
    return pushed ? ETaskResult::OK : ETaskResult::WAITING;
}

ETaskResult TRemoteSinkState::WriteWatermark(TWatermark watermark) {
    if (!Outbox.TryPush(TQueued{.Item = {.Watermark = watermark}})) {
        return ETaskResult::WAITING;
    }
    ++Written;
    // Pairs with the fence in Drain: the push must be visible before Queued is read.
    std::atomic_thread_fence(std::memory_order_seq_cst);
    if (!Queued.exchange(true)) {
        ActorChannel.Notify(this);
    }
    return ETaskResult::OK;
}

ETaskResult TRemoteSinkState::Finish() {
    InputFinished.store(true);
    if (!Queued.exchange(true)) {
        ActorChannel.Notify(this);
    }
    return ETaskResult::OK;
}

void TRemoteSinkState::SendQueue(NNet::NActors::TActorContext::TPtr& ctx) {
    Drain(
        [&](auto&& message) {
            Send(ctx, std::move(message));
        },
        [&] {
            SendFinish(ctx);
        });
}

bool TRemoteSinkState::OnConfirm(uint64_t lastApplied, NNet::NActors::TActorContext::TPtr& ctx) {
    return Confirm(
        lastApplied,
        [&](auto&& message) {
            Send(ctx, std::move(message));
        },
        [&] {
            SendFinish(ctx);
        });
}

// The chunk releases its rows also when the check throws.
void TRemoteSinkState::Send(NNet::NActors::TActorContext::TPtr& ctx, TDataChunk&& chunk) {
    for (const auto& rowSet : chunk.RowSets) {
        if (static_cast<size_t>(rowSet.ColumnCount) != Descriptor.size()) {
            throw std::logic_error("remote sink " + std::to_string(Id) + ": row set columns do not match layouts");
        }
    }
    using NNet::NActors::TBlob;
    // As an object: the loop of the node's socket serializes it, the payload writer of TDataChunk.
    TDataChunk* message = new TChunkWithLayouts(std::move(chunk), OwnedDescriptor);
    TBlob blob{
        TBlob::TRawPtr(message, NNet::NActors::TBlobDeleter{[](void* ptr) {
            delete static_cast<TChunkWithLayouts*>(static_cast<TDataChunk*>(ptr));
        }}),
        sizeof(TDataChunk),
        TBlob::PointerType::Near,
    };
    ctx->Send(ActorId, TDataChunk::MessageId, std::move(blob));
}

void TRemoteSinkState::Send(NNet::NActors::TActorContext::TPtr& ctx, TWatermarkMessage&& watermark) {
    ctx->Send<TWatermarkMessage>(ActorId, std::move(watermark));
}

void TRemoteSinkState::SendFinish(NNet::NActors::TActorContext::TPtr& ctx) {
    ctx->Send<TFinish>(ActorId, TFinish {
        .DstTaskId = DstTaskId,
        .Dropped = TakeDropped ? TakeDropped() : TDroppedRows{},
    });
}

TRemoteSourceState::TRemoteSourceState(
    uint64_t id,
    NNet::NActors::TActorId peerActor,
    uint64_t peerTaskId,
    TActorNotificationChannel& actorChannel,
    size_t inboxCapacity,
    bool cte)
    : Id(id)
    , PeerActor(peerActor)
    , PeerTaskId(peerTaskId)
    , ActorChannel(actorChannel)
    , Inbox(inboxCapacity)
    , Cte(cte)
{ }

void TRemoteSourceState::Finish() {
    Finished.store(true, std::memory_order_release);
}

uint64_t TRemoteSourceState::TakeApplied() {
    // Cleared before the read: a later pop queues the state again.
    Queued.store(false);
    const auto applied = Applied.load();
    if (applied == Confirmed) {
        return 0;
    }
    Confirmed = applied;
    return applied;
}

void TRemoteSourceState::SendConfirm(NNet::NActors::TActorContext::TPtr& ctx) {
    if (const auto applied = TakeApplied()) {
        ctx->Send<TDataConfirm>(PeerActor, TDataConfirm {
            .SinkId = PeerTaskId,
            .LastApplied = applied,
        });
    }
}

ETaskResult TRemoteSourceState::Next(TRowSet& rowSet, uint32_t& segment) {
    // Take runs once a chunk, out of line: inside this path it would add instructions to
    // the hand-out of each row set.
    if (CurrentPos == Current.RowSets.size()) {
        auto taken = Take();
        if (taken == EFetchResult::NO_DATA) {
            if (!Finished.load(std::memory_order_acquire)) {
                return ETaskResult::WAITING;
            }
            // Items pushed before Finish are visible now.
            taken = Take();
            if (taken == EFetchResult::NO_DATA) {
                return ETaskResult::FINISHED;
            }
        }
        if (taken == EFetchResult::WATERMARK) {
            return ETaskResult::WAITING;
        }
    }
    // The row set handed out belongs to the task now.
    segment = Current.Segment(CurrentPos);
    rowSet = std::exchange(Current.RowSets[CurrentPos++], TRowSet{});
    return ETaskResult::OK;
}

TWatermark TRemoteSourceState::Watermark() const {
    return LastWatermark;
}

TWatermark TRemoteSourceState::Arrived(const TWatermarkMessage& message) {
    return {.Tag = message.Idle ? TWatermark::IdleTag : TWatermark::ActiveTag, .Time = message.Time,
        .Reached = std::chrono::steady_clock::now() - std::chrono::microseconds(message.Age)};
}

EFetchResult TRemoteSourceState::Take() {
    while (CurrentPos == Current.RowSets.size()) {
        Current = {};
        CurrentPos = 0;
        auto* item = Inbox.Front();
        if (!item) {
            return EFetchResult::NO_DATA;
        }
        // The chunk moves straight out of its cell.
        auto* chunk = std::get_if<TDataChunk>(item);
        TWatermark watermark;
        if (chunk) {
            Current = std::move(*chunk);
        } else {
            watermark = std::get<TWatermark>(*item);
        }
        Inbox.Pop();
        // Seqs arrive without gaps, so the pop count is the Seq of this item.
        Applied.fetch_add(1);
        if (!Queued.exchange(true)) {
            ActorChannel.Notify(this);
        }
        if (chunk) {
            // Its rows end an idle mark: the sender's next one is new even at the same time.
            LastWatermark.Tag = TWatermark::ActiveTag;
            continue;
        }
        if (Cte) {
            throw std::logic_error("remote cte source " + std::to_string(Id)
                + ": a watermark reached a stream that takes none");
        }
        // The sender's lane refuses a lower one, so one here means a broken stream.
        if (watermark.Time < LastWatermark.Time) {
            throw std::logic_error("remote source " + std::to_string(Id) + ": the watermark went down from "
                + std::to_string(LastWatermark.Time) + " to " + std::to_string(watermark.Time));
        }
        // An equal one says nothing new, and Next must not wait while the inbox holds more.
        if (watermark.Time > LastWatermark.Time || watermark.Idle() != LastWatermark.Idle()) {
            LastWatermark = watermark;
            return EFetchResult::WATERMARK;
        }
    }
    return EFetchResult::OK;
}

TRuntimeFilterSinkState::TRuntimeFilterSinkState(
    uint64_t id,
    NNet::NActors::TActorId peerActor,
    uint64_t peerTaskId,
    TActorNotificationChannel& actorChannel)
    : Id(id)
    , PeerActor(peerActor)
    , PeerTaskId(peerTaskId)
    , ActorChannel(actorChannel)
{ }

void TRuntimeFilterSinkState::Send(TRuntimeFilterPartial&& partial) {
    Partial = std::move(partial);
    ActorChannel.Notify(this);
}

void TRuntimeFilterSinkState::SendPartial(NNet::NActors::TActorContext::TPtr& ctx) {
    ctx->Send<TFilterPartial>(PeerActor, TFilterPartial {
        .DstTaskId = PeerTaskId,
        .Partial = std::move(Partial),
    });
}

TRuntimeFilterSourceState::TRuntimeFilterSourceState(uint64_t id)
    : Id(id)
{ }

bool TRuntimeFilterSourceState::Push(TRuntimeFilterPartial&& partial) {
    if (Received) {
        return false;
    }
    Received = true;
    Partial = std::move(partial);
    Arrived.store(true, std::memory_order_release);
    return true;
}

bool TRuntimeFilterSourceState::Take(TRuntimeFilterPartial& partial) {
    if (!Arrived.load(std::memory_order_acquire)) {
        return false;
    }
    partial = std::move(Partial);
    return true;
}

namespace {

// A task whose code the compute actor binds, the endpoint kind it takes.
struct TRemoteTask {
    ERemoteEndpointKind Kind = ERemoteEndpointKind::Source;
    bool HasCode = false;
};

std::optional<TRemoteTask> RemoteTask(const ITask* task) {
    if (const auto* source = dynamic_cast<const TSourceTask*>(task)) {
        return TRemoteTask{ERemoteEndpointKind::Source, source->Code() != nullptr};
    }
    if (const auto* sink = dynamic_cast<const TSinkTask*>(task)) {
        return TRemoteTask{ERemoteEndpointKind::Sink, sink->Code() != nullptr};
    }
    if (const auto* source = dynamic_cast<const TRuntimeFilterSourceTask*>(task)) {
        return TRemoteTask{ERemoteEndpointKind::FilterSource, source->Code() != nullptr};
    }
    if (const auto* sink = dynamic_cast<const TRuntimeFilterSinkTask*>(task)) {
        return TRemoteTask{ERemoteEndpointKind::FilterSink, sink->Code() != nullptr};
    }
    if (const auto* source = dynamic_cast<const TCteSourceTask*>(task)) {
        return TRemoteTask{ERemoteEndpointKind::CteSource, source->Code() != nullptr};
    }
    if (const auto* sink = dynamic_cast<const TCteSinkTask*>(task)) {
        return TRemoteTask{ERemoteEndpointKind::CteSink, sink->Code() != nullptr};
    }
    return std::nullopt;
}

std::string KindName(ERemoteEndpointKind kind) {
    switch (kind) {
        case ERemoteEndpointKind::Source:
            return "source";
        case ERemoteEndpointKind::Sink:
            return "sink";
        case ERemoteEndpointKind::FilterSource:
            return "runtime filter source";
        case ERemoteEndpointKind::FilterSink:
            return "runtime filter sink";
        case ERemoteEndpointKind::CteSource:
            return "cte source";
        case ERemoteEndpointKind::CteSink:
            return "cte sink";
    }
    return "unknown";
}

} // namespace

std::string ValidateEndpoints(
    const TSealedTaskGraph& graph,
    std::span<const TRemoteEndpoint> endpoints)
{
    std::unordered_set<uint64_t> seen;
    std::unordered_set<const TTaskNode*> covered;
    for (const auto& endpoint : endpoints) {
        const auto* node = graph.ExternalNode(endpoint.Id);
        if (!node) {
            return "no external node with id " + std::to_string(endpoint.Id);
        }
        if (!seen.insert(endpoint.Id).second) {
            return "external node " + std::to_string(endpoint.Id) + " has two endpoints";
        }
        const auto remote = RemoteTask(node->Task);
        if (!remote || remote->Kind != endpoint.Kind) {
            return "external node " + std::to_string(endpoint.Id) + " is not a " + KindName(endpoint.Kind) + " task";
        }
        if (remote->HasCode) {
            return "external node " + std::to_string(endpoint.Id) + " already has code";
        }
        const auto* sink = dynamic_cast<const TSinkTask*>(node->Task);
        if (sink && (!sink->InputConnection() || sink->InputConnection()->RowLayouts().empty())) {
            return "sink " + std::to_string(endpoint.Id) + " has no input row layouts";
        }
        covered.insert(node);
    }
    // A remote task left without code would dereference a null Code_.
    std::vector<const TTaskNode*> stack;
    for (const auto& roots : graph.Graphs()) {
        stack.insert(stack.end(), roots.begin(), roots.end());
    }
    std::unordered_set<const TTaskNode*> visited(stack.begin(), stack.end());
    while (!stack.empty()) {
        const auto* node = stack.back();
        stack.pop_back();
        const auto remote = RemoteTask(node->Task);
        if (remote && !remote->HasCode && !covered.contains(node)) {
            return "a " + KindName(remote->Kind) + " task without code has no endpoint";
        }
        for (const auto* edges : {&node->Inbound, &node->Outbound}) {
            for (const auto* edge : *edges) {
                for (const auto* next : {edge->Src, edge->Dst}) {
                    if (visited.insert(next).second) {
                        stack.push_back(next);
                    }
                }
            }
        }
    }
    return {};
}

std::pair<std::shared_ptr<const TSinkCode>, std::shared_ptr<TRemoteSinkState>> MakeRemoteSink(
    uint64_t id,
    NNet::NActors::TActorId actorId,
    uint64_t dstTaskId,
    std::span<const TValueLayout> descriptor,
    TActorNotificationChannel& actorChannel,
    TRemoteStreamLimits limits)
{
    auto code = std::make_shared<TSinkCode>(
        [](void* state, const TRowSet& rowSet) {
            return static_cast<TRemoteSinkState*>(state)->Write(rowSet);
        },
        [](void* state) {
            return static_cast<TRemoteSinkState*>(state)->Finish();
        });
    code->WriteWatermark = [](void* state, TWatermark watermark) {
        return static_cast<TRemoteSinkState*>(state)->WriteWatermark(watermark);
    };
    auto state = std::make_shared<TRemoteSinkState>(id, actorId, dstTaskId, descriptor, actorChannel, limits);
    return {std::move(code), std::move(state)};
}

std::pair<std::shared_ptr<const TSourceCode>, std::shared_ptr<TRemoteSourceState>> MakeRemoteSource(
    uint64_t id,
    NNet::NActors::TActorId peerActor,
    uint64_t peerTaskId,
    TActorNotificationChannel& actorChannel,
    size_t inboxCapacity)
{
    auto code = std::make_shared<TSourceCode>([](void* state, TRowSet& rowSet) {
        uint32_t segment = 0;
        return static_cast<TRemoteSourceState*>(state)->Next(rowSet, segment);
    });
    code->Watermark = [](void* state) {
        return static_cast<TRemoteSourceState*>(state)->Watermark();
    };
    auto state = std::make_shared<TRemoteSourceState>(
        id, peerActor, peerTaskId, actorChannel, inboxCapacity);
    return {std::move(code), std::move(state)};
}

std::pair<std::shared_ptr<const TCteSinkCode>, std::shared_ptr<TRemoteSinkState>> MakeRemoteCteSink(
    uint64_t id,
    NNet::NActors::TActorId actorId,
    uint64_t dstTaskId,
    std::span<const TValueLayout> descriptor,
    TActorNotificationChannel& actorChannel,
    TRemoteStreamLimits limits)
{
    auto code = std::make_shared<const TCteSinkCode>(TCteSinkCode{
        .Write = [](void* state, const TRowSet& rowSet, uint32_t segment) {
            return static_cast<TRemoteSinkState*>(state)->Write(rowSet, segment);
        },
        .Finish = [](void* state) {
            return static_cast<TRemoteSinkState*>(state)->Finish();
        },
    });
    // The receiver reads the spool only after the finish, so small chunks would only cost messages.
    limits.FullChunks = true;
    auto state = std::make_shared<TRemoteSinkState>(id, actorId, dstTaskId, descriptor, actorChannel, limits);
    return {std::move(code), std::move(state)};
}

std::pair<std::shared_ptr<const TCteSourceCode>, std::shared_ptr<TRemoteSourceState>> MakeRemoteCteSource(
    uint64_t id,
    NNet::NActors::TActorId peerActor,
    uint64_t peerTaskId,
    TActorNotificationChannel& actorChannel,
    size_t inboxCapacity)
{
    auto code = std::make_shared<const TCteSourceCode>(TCteSourceCode{
        .Next = [](void* state, TRowSet& rowSet, uint32_t& segment) {
            return static_cast<TRemoteSourceState*>(state)->Next(rowSet, segment);
        },
    });
    return {std::move(code),
        std::make_shared<TRemoteSourceState>(id, peerActor, peerTaskId, actorChannel, inboxCapacity, true)};
}

std::pair<std::shared_ptr<const TRuntimeFilterSinkCode>, std::shared_ptr<TRuntimeFilterSinkState>>
MakeRuntimeFilterSink(
    uint64_t id,
    NNet::NActors::TActorId peerActor,
    uint64_t peerTaskId,
    TActorNotificationChannel& actorChannel)
{
    auto code = std::make_shared<const TRuntimeFilterSinkCode>([](void* state, TRuntimeFilterPartial&& partial) {
        static_cast<TRuntimeFilterSinkState*>(state)->Send(std::move(partial));
    });
    auto state = std::make_shared<TRuntimeFilterSinkState>(id, peerActor, peerTaskId, actorChannel);
    return {std::move(code), std::move(state)};
}

std::pair<std::shared_ptr<const TRuntimeFilterSourceCode>, std::shared_ptr<TRuntimeFilterSourceState>>
MakeRuntimeFilterSource(uint64_t id)
{
    auto code = std::make_shared<const TRuntimeFilterSourceCode>([](void* state, TRuntimeFilterPartial& partial) {
        return static_cast<TRuntimeFilterSourceState*>(state)->Take(partial);
    });
    return {std::move(code), std::make_shared<TRuntimeFilterSourceState>(id)};
}

} // namespace NScheduler
} // namespace NQdb
