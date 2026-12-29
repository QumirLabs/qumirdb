#include <qdb/scheduler/connections/local.h>

#include <qdb/io/rowset.h>
#include <qdb/scheduler/slot.h>
#include <qdb/scheduler/utils/spsc.h>

#include <algorithm>
#include <atomic>
#include <cassert>
#include <format>
#include <memory>
#include <stdexcept>
#include <string>
#include <utility>

namespace NQdb {
namespace NScheduler {
namespace {

// Holds the shared source rowset behind a broadcast copy; releasing the last
// copy releases the original.
struct TBroadcastRowSetData {
    std::shared_ptr<TRowSet> Input;
};

void DestroyBroadcastRowSet(TRowSet* rowSet) {
    delete static_cast<TBroadcastRowSetData*>(rowSet->Private);
}

} // namespace

struct TConnectionLane {
    explicit TConnectionLane(size_t capacity)
        : Queue(capacity)
    {}

    ~TConnectionLane() {
        TSlot slot;
        while (Queue.TryPop(slot)) {
            if (!slot.IsWatermark()) {
                Release(&slot.RowSet);
            }
        }
    }

    TSPSC<TSlot> Queue;
    std::atomic<bool> Finished = false;
    std::atomic<bool> Closed = false;
    // The consumer's: the last watermark it took and, in a gather, whether the lane's sender
    // is idle since.
    TWatermark Watermark;
    bool Idle = false;
};

bool TLocalConnection::LaneCanPush(TConnectionLane& lane) const {
    const bool canPush = lane.Queue.CanPush();
    if (!canPush) {
        CountBlockedPush();
    }
    return canPush;
}

bool TLocalConnection::LaneReadable(const TConnectionLane& lane) const {
    return !lane.Queue.Empty() || lane.Finished.load(std::memory_order_acquire);
}

bool TLocalConnection::LanePush(TConnectionLane& lane, TRowSet& rowSet) const {
    if (!LanePush(lane, TSlot{.RowSet = rowSet})) {
        return false;
    }
    rowSet = {};
    return true;
}

bool TLocalConnection::LanePush(TConnectionLane& lane, TSlot slot) const {
    if (lane.Queue.TryPush(std::move(slot))) {
        CountPushed();
        return true;
    }
    CountBlockedPush();
    return false;
}

EFetchResult TLocalConnection::LanePop(TConnectionLane& lane, TRowSet& rowSet, TWatermark* watermark) const {
    TSlot slot;
    if (!lane.Queue.TryPop(slot)) {
        return EFetchResult::NO_DATA;
    }
    CountPopped();
    if (!slot.IsWatermark()) {
        rowSet = slot.RowSet;
        return EFetchResult::OK;
    }
    if (!watermark) {
        throw std::logic_error(std::format("connection {}: a watermark reached a reader that takes none",
            DebugName()));
    }
    if (slot.Watermark.Time < lane.Watermark.Time) {
        throw std::logic_error(std::format("connection {}: a lane's watermark went down from {} to {}",
            DebugName(), lane.Watermark.Time, slot.Watermark.Time));
    }
    lane.Watermark = slot.Watermark;
    *watermark = slot.Watermark;
    return EFetchResult::WATERMARK;
}

EFetchResult TLocalConnection::LaneFetch(TConnectionLane& lane, const std::atomic<bool>& finished,
    TRowSet& rowSet, TWatermark* watermark) const
{
    auto result = LanePop(lane, rowSet, watermark);
    if (result != EFetchResult::NO_DATA) {
        return result;
    }
    if (!finished.load(std::memory_order_acquire)) {
        CountEmptyFetch();
        return EFetchResult::NO_DATA;
    }
    // Pushes before the finish are visible now.
    result = LanePop(lane, rowSet, watermark);
    if (result != EFetchResult::NO_DATA) {
        return result;
    }
    CountFinishedFetch();
    return EFetchResult::FINISHED;
}

TOneToOneConnection::TOneToOneConnection(size_t capacity)
    : Capacity_(capacity)
{
    Resize(1, 1);
}

TOneToOneConnection::~TOneToOneConnection() = default;

EConnectionKind TOneToOneConnection::Kind() const {
    return EConnectionKind::OneToOne;
}

size_t TOneToOneConnection::Capacity() const {
    return Capacity_;
}

void TOneToOneConnection::Resize(size_t srcCount, size_t dstCount) {
    assert(srcCount == dstCount);
    Size_ = srcCount;
    Lanes_.clear();
    Lanes_.reserve(Size_);
    for (size_t i = 0; i < Size_; ++i) {
        Lanes_.push_back(std::make_unique<TConnectionLane>(Capacity_));
    }
}

size_t TOneToOneConnection::SrcCount() const {
    return Size_;
}

size_t TOneToOneConnection::DstCount() const {
    return Size_;
}

bool TOneToOneConnection::CanPush(size_t srcId) const {
    assert(srcId < Size_);
    return LaneCanPush(*Lanes_[srcId]);
}

bool TOneToOneConnection::Push(size_t srcId, TRowSet&& rowSet) {
    assert(srcId < Size_);
    return LanePush(*Lanes_[srcId], rowSet);
}

bool TOneToOneConnection::PushWatermark(size_t srcId, TWatermark watermark) {
    assert(srcId < Size_);
    return LanePush(*Lanes_[srcId], TSlot{.Watermark = watermark});
}

void TOneToOneConnection::Finish(size_t srcId) {
    assert(srcId < Size_);
    if (!Lanes_[srcId]->Finished.exchange(true, std::memory_order_acq_rel)) {
        CountFinished();
    }
}

EFetchResult TOneToOneConnection::Fetch(size_t dstId, TRowSet& rowSet, TWatermark* watermark) {
    assert(dstId < Size_);
    auto& lane = *Lanes_[dstId];
    return LaneFetch(lane, lane.Finished, rowSet, watermark);
}

bool TOneToOneConnection::Readable(size_t srcId, size_t) const {
    assert(srcId < Size_);
    return LaneReadable(*Lanes_[srcId]);
}

TGatherConnection::TGatherConnection(size_t capacity)
    : Capacity_(capacity)
{
    Resize(1, 1);
}

TGatherConnection::~TGatherConnection() = default;

EConnectionKind TGatherConnection::Kind() const {
    return EConnectionKind::Gather;
}

size_t TGatherConnection::Capacity() const {
    return Capacity_;
}

void TGatherConnection::Resize(size_t srcCount, size_t dstCount) {
    assert(dstCount == 1);
    Size_ = srcCount;
    FetchId_ = 0;
    SentWatermark_ = {};
    SentIdle_ = false;
    HighestWatermark_ = 0;
    SawIdle_ = false;
    FinishedCount_.store(0, std::memory_order_release);
    Lanes_.clear();
    Lanes_.reserve(Size_);
    for (size_t i = 0; i < Size_; ++i) {
        Lanes_.push_back(std::make_unique<TConnectionLane>(Capacity_));
    }
}

size_t TGatherConnection::SrcCount() const {
    return Size_;
}

size_t TGatherConnection::DstCount() const {
    return 1;
}

bool TGatherConnection::CanPush(size_t srcId) const {
    assert(srcId < Size_);
    return LaneCanPush(*Lanes_[srcId]);
}

bool TGatherConnection::Push(size_t srcId, TRowSet&& rowSet) {
    assert(srcId < Size_);
    return LanePush(*Lanes_[srcId], rowSet);
}

bool TGatherConnection::PushWatermark(size_t srcId, TWatermark watermark) {
    assert(srcId < Size_);
    return LanePush(*Lanes_[srcId], TSlot{.Watermark = watermark});
}

void TGatherConnection::Finish(size_t srcId) {
    assert(srcId < Size_);
    if (!Lanes_[srcId]->Finished.exchange(true, std::memory_order_acq_rel)) {
        FinishedCount_.fetch_add(1, std::memory_order_acq_rel);
        CountFinished();
    }
}

EFetchResult TGatherConnection::Fetch(size_t dstId, TRowSet& rowSet, TWatermark* watermark) {
    assert(dstId == 0);
    if (Size_ == 0) {
        return EFetchResult::FINISHED;
    }

    auto result = PopAny(rowSet, watermark);
    if (result != EFetchResult::NO_DATA) {
        return result;
    }

    if (FinishedCount_.load(std::memory_order_acquire) != Size_) {
        // A lane that has drained since leaves the minimum.
        if (watermark && (HighestWatermark_ > SentWatermark_.Time || SawIdle_) && MergeWatermark(*watermark)) {
            return EFetchResult::WATERMARK;
        }
        CountEmptyFetch();
        return EFetchResult::NO_DATA;
    }
    result = PopAny(rowSet, watermark);
    if (result != EFetchResult::NO_DATA) {
        return result;
    }
    CountFinishedFetch();
    return EFetchResult::FINISHED;
}

EFetchResult TGatherConnection::PopAny(TRowSet& rowSet, TWatermark* watermark) {
    const auto from = (FetchId_ + 1) % Size_;
    FetchId_ = from;
    for (size_t i = 0; i < Size_; ++i) {
        auto& lane = *Lanes_[(from + i) % Size_];
        auto result = LanePop(lane, rowSet, watermark);
        while (result == EFetchResult::WATERMARK) {
            lane.Idle = watermark->Idle();
            SawIdle_ = SawIdle_ || lane.Idle;
            HighestWatermark_ = std::max(HighestWatermark_, watermark->Time);
            if (MergeWatermark(*watermark, &lane.Watermark)) {
                return EFetchResult::WATERMARK;
            }
            result = LanePop(lane, rowSet, watermark);
        }
        if (result == EFetchResult::OK) {
            // A row set ends the idle mark of its lane, and the consumer's that it goes on to.
            lane.Idle = false;
            SentIdle_ = false;
            return result;
        }
    }
    return EFetchResult::NO_DATA;
}

bool TGatherConnection::MergeWatermark(TWatermark& watermark, const TWatermark* popped) {
    const TWatermark* minimum = nullptr;
    bool open = false;
    for (const auto& lane : Lanes_) {
        // Finished first: the queue then holds all that the lane will ever bring.
        if (lane->Finished.load(std::memory_order_acquire) && lane->Queue.Empty()) {
            continue;
        }
        open = true;
        // Of equal times the one reached last: the minimum holds only once every lane reached it.
        const auto& mark = lane->Watermark;
        const bool lower = !minimum || mark.Time < minimum->Time
            || (mark.Time == minimum->Time && mark.Reached > minimum->Reached);
        if (!lane->Idle && lower) {
            minimum = &mark;
        }
    }
    if (!open) {
        return false;
    }
    // With every lane idle there are no rows to close windows by: the watermark stays.
    if (!minimum) {
        if (SentIdle_) {
            return false;
        }
        SentIdle_ = true;
        watermark = SentWatermark_;
        watermark.Tag = TWatermark::IdleTag;
        return true;
    }
    if (minimum->Time <= SentWatermark_.Time && !SentIdle_) {
        return false;
    }
    // A lane back from idle may be below the watermark sent, which stays. The minimum holds once
    // the lane that raised it passed it too.
    if (minimum->Time > SentWatermark_.Time) {
        SentWatermark_ = {.Time = minimum->Time,
            .Reached = popped ? std::max(minimum->Reached, popped->Reached) : minimum->Reached};
    }
    SentIdle_ = false;
    watermark = SentWatermark_;
    return true;
}

bool TGatherConnection::Readable(size_t srcId, size_t) const {
    assert(srcId < Size_);
    return LaneReadable(*Lanes_[srcId]);
}

TBroadcastConnection::TBroadcastConnection(size_t capacity)
    : Capacity_(capacity)
{
    Resize(1, 1);
}

TBroadcastConnection::~TBroadcastConnection() = default;

EConnectionKind TBroadcastConnection::Kind() const {
    return EConnectionKind::Broadcast;
}

size_t TBroadcastConnection::Capacity() const {
    return Capacity_;
}

void TBroadcastConnection::Resize(size_t srcCount, size_t dstCount) {
    assert(srcCount == 1);
    DstCount_ = dstCount;
    Finished_.store(false, std::memory_order_release);
    Lanes_.clear();
    Lanes_.reserve(DstCount_);
    for (size_t i = 0; i < DstCount_; ++i) {
        Lanes_.push_back(std::make_unique<TConnectionLane>(Capacity_));
    }
}

size_t TBroadcastConnection::SrcCount() const {
    return 1;
}

size_t TBroadcastConnection::DstCount() const {
    return DstCount_;
}

bool TBroadcastConnection::CanPush(size_t srcId) const {
    assert(srcId == 0);
    // With every lane closed, block like a full lane: the producer parks instead
    // of producing rows nobody reads.
    bool open = false;
    for (const auto& lane : Lanes_) {
        if (lane->Closed.load(std::memory_order_acquire)) {
            continue;
        }
        open = true;
        if (!lane->Queue.CanPush()) {
            CountBlockedPush();
            return false;
        }
    }
    if (!open) {
        CountBlockedPush();
    }
    return open;
}

bool TBroadcastConnection::Push(size_t srcId, TRowSet&& rowSet) {
    assert(srcId == 0);
    // All open destination lanes must accept, so the rowset is replicated to each
    // in lockstep; otherwise leave the rowset untouched for a retry.
    if (!CanPush(srcId)) {
        return false;
    }

    auto input = std::shared_ptr<TRowSet>(
        new TRowSet(std::exchange(rowSet, {})),
        [](TRowSet* p) {
            Release(p);
            delete p;
        });
    for (auto& lane : Lanes_) {
        // Closed lanes get no copy; with none left, `input` releases the rowset.
        if (lane->Closed.load(std::memory_order_acquire)) {
            continue;
        }
        auto* data = new TBroadcastRowSetData{input};
        TRowSet copy{
            .ColumnCount = input->ColumnCount,
            .RowCount = input->RowCount,
            .Columns = input->Columns,
            .Selection = input->Selection,
            .Destroy = DestroyBroadcastRowSet,
            .Private = data,
            .RefCount = 1,
        };
        const bool pushed = lane->Queue.TryPush(TSlot{.RowSet = copy});
        assert(pushed);
        (void)pushed;
    }
    CountPushed();
    return true;
}

bool TBroadcastConnection::PushWatermark(size_t srcId, TWatermark watermark) {
    assert(srcId == 0);
    if (!CanPush(srcId)) {
        return false;
    }
    for (auto& lane : Lanes_) {
        if (lane->Closed.load(std::memory_order_acquire)) {
            continue;
        }
        const bool pushed = lane->Queue.TryPush(TSlot{.Watermark = watermark});
        assert(pushed);
        (void)pushed;
    }
    CountPushed();
    return true;
}

void TBroadcastConnection::Finish(size_t srcId) {
    assert(srcId == 0);
    if (!Finished_.exchange(true, std::memory_order_acq_rel)) {
        CountFinished();
    }
}

EFetchResult TBroadcastConnection::Fetch(size_t dstId, TRowSet& rowSet, TWatermark* watermark) {
    assert(dstId < Lanes_.size());
    return LaneFetch(*Lanes_[dstId], Finished_, rowSet, watermark);
}

bool TBroadcastConnection::Readable(size_t, size_t dstId) const {
    assert(dstId < Lanes_.size());
    return !Lanes_[dstId]->Queue.Empty() || Finished_.load(std::memory_order_acquire);
}

void TBroadcastConnection::Close(size_t dstId) {
    assert(dstId < Lanes_.size());
    Lanes_[dstId]->Closed.store(true, std::memory_order_release);
}

} // namespace NScheduler
} // namespace NQdb
