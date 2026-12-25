#pragma once

#include <qdb/io/io_fwd.h>
#include <qdb/io/rowset_ops.h>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <type_traits>
#include <vector>

namespace NQdb {
namespace NScheduler {

enum class EConnectionKind {
    OneToOne = 0,
    Gather = 1,
    Broadcast = 2,
};

enum class EFetchResult {
    OK = 0,
    NO_DATA = 1,
    FINISHED = 2,
    // Only for a reader that takes watermarks.
    WATERMARK = 3,
};

// An event-time watermark of a lane: every later row on it has an event time >= Time.
// Tag shares the place of TRowSet::ColumnCount, which no row set has negative.
struct TWatermark {
    int64_t Tag = -1;
    uint64_t Time = 0;
};

// An item of a lane: a row set or a watermark, told apart through the common initial
// sequence of the two. RowSet{} keeps the default constructor, which Tag's initializer
// would otherwise delete.
union TSlot {
    TRowSet RowSet{};
    TWatermark Watermark;

    bool IsWatermark() const
    {
        return RowSet.ColumnCount < 0;
    }
};

static_assert(sizeof(TSlot) == 64);
static_assert(std::is_trivially_copyable_v<TSlot>);

struct TConnectionStats {
    uint64_t Pushed = 0;
    uint64_t Popped = 0;
    uint64_t Finished = 0;
    uint64_t BlockedPush = 0;
    uint64_t EmptyFetch = 0;
    uint64_t FinishedFetch = 0;
};

class IConnection {
public:
    virtual ~IConnection() = default;

    virtual EConnectionKind Kind() const = 0;
    virtual void Resize(size_t srcCount, size_t dstCount) = 0;
    virtual size_t SrcCount() const = 0;
    virtual size_t DstCount() const = 0;

    virtual bool CanPush(size_t srcId) const = 0;
    virtual bool Push(size_t srcId, TRowSet&& rowSet) = 0;
    // A watermark of lane `srcId`, after the row sets pushed before it. A lane's
    // watermarks never go down.
    virtual bool PushWatermark(size_t srcId, uint64_t time) = 0;
    virtual void Finish(size_t srcId) = 0;

    // OK with a row set, WATERMARK with the time of a watermark in `watermark`, NO_DATA or
    // FINISHED. Null `watermark`: the reader takes none, and any watermark on its lane is a
    // bug (std::logic_error), one a gather would absorb included.
    virtual EFetchResult Fetch(size_t dstId, TRowSet& rowSet, uint64_t* watermark) = 0;
    EFetchResult Fetch(size_t dstId, TRowSet& rowSet);
    // Whether the lane from producer `srcId` to consumer `dstId` holds a rowset
    // or has finished. Read by the producer after its run: a lane its consumer
    // has emptied gives that consumer nothing to wake for.
    virtual bool Readable(size_t srcId, size_t dstId) const = 0;
    // The consumer of lane `dstId` reads no more: it finished or was abandoned,
    // maybe while it still runs on another thread. A broadcast then feeds only its
    // open lanes; other connections keep the lane as it is.
    virtual void Close(size_t dstId);

    void SetDebugName(std::string name);
    const std::string& DebugName() const;
    void SetStatsEnabled(bool enabled);
    TConnectionStats Stats() const;
    std::optional<uint32_t> Id() const;

    // Row descriptor, one entry per column; empty until the graph builder sets it.
    // Set while building the graph, before Seal; sinks keep spans into it, so it must not change later.
    void SetRowLayouts(std::vector<TValueLayout> layouts);
    std::span<const TValueLayout> RowLayouts() const;

    // Auxiliary batches (window carries) are no rows of the query:
    // operator instrumentation does not count them.
    void SetAuxiliary() { Auxiliary_ = true; }
    bool Auxiliary() const { return Auxiliary_; }

protected:
    friend class TTaskGraph;
    void SetId(uint32_t id);

    void CountPushed(uint64_t count = 1) const;
    void CountPopped(uint64_t count = 1) const;
    void CountFinished(uint64_t count = 1) const;
    void CountBlockedPush(uint64_t count = 1) const;
    void CountEmptyFetch(uint64_t count = 1) const;
    void CountFinishedFetch(uint64_t count = 1) const;

private:
    std::string DebugName_;
    std::optional<uint32_t> Id_;
    std::vector<TValueLayout> RowLayouts_;
    bool StatsEnabled_ = false;
    bool Auxiliary_ = false;
    mutable std::atomic<uint64_t> Pushed_ = 0;
    mutable std::atomic<uint64_t> Popped_ = 0;
    mutable std::atomic<uint64_t> Finished_ = 0;
    mutable std::atomic<uint64_t> BlockedPush_ = 0;
    mutable std::atomic<uint64_t> EmptyFetch_ = 0;
    mutable std::atomic<uint64_t> FinishedFetch_ = 0;
};

} // namespace NScheduler
} // namespace NQdb
