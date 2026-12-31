#include <qdb/scheduler/connections/local.h>

#include <qdb/io/rowset.h>
#include <qdb/scheduler/slot.h>
#include <qdb/scheduler/utils/spsc.h>

#include <algorithm>
#include <atomic>
#include <cassert>
#include <deque>
#include <format>
#include <iterator>
#include <memory>
#include <optional>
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

    bool HasRoom() const {
        return Queue.CanPush() || Closed.load(std::memory_order_acquire);
    }

    // The producer's, before a push. Without room it leaves a mark and looks once more: the
    // consumer first makes room and then takes the mark, so one of the two sees the other.
    // Both exchange the mark, as a store could pass the look that follows it.
    bool Claim() {
        if (HasRoom()) {
            return true;
        }
        Refused.exchange(true, std::memory_order_acq_rel);
        return HasRoom();
    }

    // The consumer's, after it has made room: whether the producer waits for it.
    bool TakeRefusal() {
        return Refused.exchange(false, std::memory_order_acq_rel);
    }

    // After Claim.
    void Push(TSlot slot) {
        [[maybe_unused]] const bool pushed = Queue.TryPush(std::move(slot));
        assert(pushed);
        News = true;
    }

    TSPSC<TSlot> Queue;
    std::atomic<bool> Finished = false;
    std::atomic<bool> Closed = false;
    // The producer found no room here, and nobody has woken it for that yet.
    std::atomic<bool> Refused = false;
    // The producer's: it has pushed or finished since TakeNews.
    bool News = false;
    // The consumer's: it has emptied the lane for a waiting producer since TakeRoom.
    bool Room = false;
    // The consumer's: the last watermark it took.
    TWatermark Watermark;
    // In a gather: the first mark of each time it took that the bound sent may still reach, in
    // order. Times never fall, so the first that passes a bound dates when the lane passed it.
    // Idle marks pass any bound until a row set or an active mark ends them.
    std::deque<TWatermark> Marks;

    bool Idle() const {
        return !Marks.empty() && Marks.back().Idle();
    }

    void Take(const TWatermark& mark) {
        if (!mark.Idle()) {
            EndIdle();
        }
        if (mark.Idle() || Marks.empty() || mark.Time > Marks.back().Time) {
            Marks.push_back(mark);
        }
    }

    // The idle marks at the back pass only their times from now on.
    void EndIdle() {
        auto idle = Marks.end();
        while (idle != Marks.begin() && std::prev(idle)->Idle()) {
            --idle;
        }
        auto kept = idle;
        for (auto mark = idle; mark != Marks.end(); ++mark) {
            if (kept == Marks.begin() || mark->Time > std::prev(kept)->Time) {
                *kept = *mark;
                kept->Tag = TWatermark::ActiveTag;
                ++kept;
            }
        }
        Marks.erase(kept, Marks.end());
    }
};

TLocalConnection::~TLocalConnection() = default;

// A one-to-one lane has the same index on both sides; a gather has one consumer, 0, and a
// broadcast one producer, 0.
bool TLocalConnection::TakeNews(size_t srcId, size_t dstId) {
    auto& lane = *Lanes_[std::max(srcId, dstId)];
    return lane.News && std::exchange(lane.News, false);
}

bool TLocalConnection::TakeRoom(size_t srcId, size_t dstId) {
    auto& lane = *Lanes_[std::max(srcId, dstId)];
    return lane.Room && std::exchange(lane.Room, false);
}

bool TLocalConnection::LaneCanPush(TConnectionLane& lane) const {
    const bool canPush = lane.Claim();
    if (!canPush) {
        CountBlockedPush();
    }
    return canPush;
}

bool TLocalConnection::LanePush(TConnectionLane& lane, TRowSet& rowSet) const {
    if (!LanePush(lane, TSlot{.RowSet = rowSet})) {
        return false;
    }
    rowSet = {};
    return true;
}

bool TLocalConnection::LanePush(TConnectionLane& lane, TSlot slot) const {
    if (!LaneCanPush(lane)) {
        return false;
    }
    lane.Push(std::move(slot));
    CountPushed();
    return true;
}

EFetchResult TLocalConnection::LanePop(TConnectionLane& lane, TRowSet& rowSet, TWatermark* watermark) const {
    TSlot slot;
    if (!lane.Queue.TryPop(slot)) {
        return EFetchResult::NO_DATA;
    }
    CountPopped();
    if (lane.Queue.Empty() && lane.TakeRefusal()) {
        lane.Room = true;
    }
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
    Lanes_[srcId]->News = true;
}

EFetchResult TOneToOneConnection::Fetch(size_t dstId, TRowSet& rowSet, TWatermark* watermark) {
    assert(dstId < Size_);
    auto& lane = *Lanes_[dstId];
    return LaneFetch(lane, lane.Finished, rowSet, watermark);
}

TGatherConnection::TGatherConnection(size_t capacity)
    : Capacity_(capacity)
{
    Resize(1, 1);
}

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
    Lanes_[srcId]->News = true;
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
            lane.Take(*watermark);
            SawIdle_ = SawIdle_ || watermark->Idle();
            HighestWatermark_ = std::max(HighestWatermark_, watermark->Time);
            if (MergeWatermark(*watermark)) {
                return EFetchResult::WATERMARK;
            }
            result = LanePop(lane, rowSet, watermark);
        }
        if (result == EFetchResult::OK) {
            // A row set ends the idle mark of its lane, and the consumer's that it goes on to.
            lane.EndIdle();
            SentIdle_ = false;
            return result;
        }
    }
    return EFetchResult::NO_DATA;
}

bool TGatherConnection::MergeWatermark(TWatermark& watermark) {
    std::optional<uint64_t> minimum;
    bool open = false;
    for (const auto& lane : Lanes_) {
        // Finished first: the queue then holds all that the lane will ever bring.
        if (lane->Finished.load(std::memory_order_acquire) && lane->Queue.Empty()) {
            continue;
        }
        open = true;
        if (!lane->Idle() && (!minimum || lane->Watermark.Time < *minimum)) {
            minimum = lane->Watermark.Time;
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
    if (*minimum <= SentWatermark_.Time && !SentIdle_) {
        return false;
    }
    // A lane back from idle may be below the watermark sent, which stays.
    if (*minimum > SentWatermark_.Time) {
        SentWatermark_ = {.Time = *minimum, .Reached = PassedAt(*minimum)};
    }
    SentIdle_ = false;
    watermark = SentWatermark_;
    return true;
}

std::chrono::steady_clock::time_point TGatherConnection::PassedAt(uint64_t bound) {
    std::chrono::steady_clock::time_point passed;
    for (const auto& lane : Lanes_) {
        auto& marks = lane->Marks;
        while (!marks.empty() && !marks.front().Idle() && marks.front().Time < bound) {
            marks.pop_front();
        }
        // A drained lane that never passed it has none left.
        if (!marks.empty()) {
            passed = std::max(passed, marks.front().Reached);
        }
    }
    return passed;
}

TBroadcastConnection::TBroadcastConnection(size_t capacity)
    : Capacity_(capacity)
{
    Resize(1, 1);
}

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
        if (!lane->Claim()) {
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
        lane->Push(TSlot{.RowSet = copy});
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
        lane->Push(TSlot{.Watermark = watermark});
    }
    CountPushed();
    return true;
}

void TBroadcastConnection::Finish(size_t srcId) {
    assert(srcId == 0);
    if (!Finished_.exchange(true, std::memory_order_acq_rel)) {
        CountFinished();
    }
    for (auto& lane : Lanes_) {
        lane->News = true;
    }
}

EFetchResult TBroadcastConnection::Fetch(size_t dstId, TRowSet& rowSet, TWatermark* watermark) {
    assert(dstId < Lanes_.size());
    return LaneFetch(*Lanes_[dstId], Finished_, rowSet, watermark);
}

bool TBroadcastConnection::Close(size_t dstId) {
    assert(dstId < Lanes_.size());
    Lanes_[dstId]->Closed.store(true, std::memory_order_release);
    return Lanes_[dstId]->TakeRefusal();
}

} // namespace NScheduler
} // namespace NQdb
