#pragma once

#include <qdb/scheduler/connection.h>

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <vector>

namespace NQdb {
namespace NScheduler {

struct TConnectionLane;
union TSlot; // slot.h

class TLocalConnection : public IConnection {
protected:
    // Push/can-push against a single lane, updating counters. Shared by the
    // single-lane connections (one-to-one, gather). On a failed push the rowset
    // is left untouched for a retry.
    bool LaneCanPush(TConnectionLane& lane) const;
    bool LanePush(TConnectionLane& lane, TRowSet& rowSet) const;
    bool LanePush(TConnectionLane& lane, TSlot slot) const;
    bool LaneReadable(const TConnectionLane& lane) const;
    // The lane's next item, or NO_DATA. A watermark below the lane's last one is a bug, and
    // so is any for a reader that takes none (null `watermark`).
    EFetchResult LanePop(TConnectionLane& lane, TRowSet& rowSet, TWatermark* watermark) const;
    // LanePop, and FINISHED once `finished` is set and the lane is empty.
    EFetchResult LaneFetch(TConnectionLane& lane, const std::atomic<bool>& finished,
        TRowSet& rowSet, TWatermark* watermark) const;
};

class TOneToOneConnection : public TLocalConnection {
public:
    explicit TOneToOneConnection(size_t capacity = 1);
    ~TOneToOneConnection() override;

    EConnectionKind Kind() const override;
    void Resize(size_t srcCount, size_t dstCount) override;
    size_t SrcCount() const override;
    size_t DstCount() const override;

    bool CanPush(size_t srcId) const override;
    bool Push(size_t srcId, TRowSet&& rowSet) override;
    bool PushWatermark(size_t srcId, TWatermark watermark) override;
    void Finish(size_t srcId) override;

    using IConnection::Fetch;
    EFetchResult Fetch(size_t dstId, TRowSet& rowSet, TWatermark* watermark) override;
    bool Readable(size_t srcId, size_t dstId) const override;

    size_t Capacity() const;

private:
    size_t Capacity_;
    size_t Size_ = 0;
    std::vector<std::unique_ptr<TConnectionLane>> Lanes_;
};

// N producers, one consumer. The consumer gets the minimum of the lanes' latest
// watermarks, over the lanes not yet drained and not idle, each time it rises; so the
// watermark it gets never goes down. A lane is idle from its idle mark to its next item.
// Once every lane not drained is idle, the consumer gets an idle mark, and once one is
// not, a watermark again (wiki Stream-correctness-plan, stage 4).
class TGatherConnection : public TLocalConnection {
public:
    explicit TGatherConnection(size_t capacity = 1);
    ~TGatherConnection() override;

    EConnectionKind Kind() const override;
    void Resize(size_t srcCount, size_t dstCount) override;
    size_t SrcCount() const override;
    size_t DstCount() const override;

    bool CanPush(size_t srcId) const override;
    bool Push(size_t srcId, TRowSet&& rowSet) override;
    bool PushWatermark(size_t srcId, TWatermark watermark) override;
    void Finish(size_t srcId) override;

    using IConnection::Fetch;
    EFetchResult Fetch(size_t dstId, TRowSet& rowSet, TWatermark* watermark) override;
    bool Readable(size_t srcId, size_t dstId) const override;

    size_t Capacity() const;

private:
    // The next row set of any lane from the one after the last, or a watermark that
    // MergeWatermark sends; the others are absorbed.
    EFetchResult PopAny(TRowSet& rowSet, TWatermark* watermark);
    // The consumer's next watermark, if the lanes not drained give one: their minimum over the
    // lanes not idle once it rose, an idle mark once all are idle, and the end of that mark.
    bool MergeWatermark(TWatermark& watermark);
    // When the last lane passed `bound`, the minimum that the watermark sent rises to; drops
    // the marks below it.
    std::chrono::steady_clock::time_point PassedAt(uint64_t bound);

    size_t Capacity_;
    size_t Size_ = 0;
    size_t FetchId_ = 0;
    // The consumer's: the last watermark it sent, whether that was an idle mark, the highest
    // time a lane brought, and whether a lane ever sent an idle mark.
    TWatermark SentWatermark_;
    bool SentIdle_ = false;
    uint64_t HighestWatermark_ = 0;
    bool SawIdle_ = false;
    std::atomic<size_t> FinishedCount_ = 0;
    std::vector<std::unique_ptr<TConnectionLane>> Lanes_;
};

// One producer, N consumers: every pushed rowset and watermark is replicated
// (shared) to all destination lanes. Used to broadcast a small side (e.g. a
// scalar) to every partition of the vector side in a cross join.
class TBroadcastConnection : public TLocalConnection {
public:
    explicit TBroadcastConnection(size_t capacity = 1);
    ~TBroadcastConnection() override;

    EConnectionKind Kind() const override;
    void Resize(size_t srcCount, size_t dstCount) override;
    size_t SrcCount() const override;
    size_t DstCount() const override;

    bool CanPush(size_t srcId) const override;
    bool Push(size_t srcId, TRowSet&& rowSet) override;
    bool PushWatermark(size_t srcId, TWatermark watermark) override;
    void Finish(size_t srcId) override;

    using IConnection::Fetch;
    EFetchResult Fetch(size_t dstId, TRowSet& rowSet, TWatermark* watermark) override;
    bool Readable(size_t srcId, size_t dstId) const override;
    void Close(size_t dstId) override;

    size_t Capacity() const;

private:
    size_t Capacity_;
    size_t DstCount_ = 0;
    std::atomic<bool> Finished_ = false;
    std::vector<std::unique_ptr<TConnectionLane>> Lanes_;
};

} // namespace NScheduler
} // namespace NQdb
