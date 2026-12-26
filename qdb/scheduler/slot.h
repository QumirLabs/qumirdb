#pragma once

#include <qdb/io/rowset.h>

#include <cstdint>
#include <type_traits>

namespace NQdb {
namespace NScheduler {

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

} // namespace NScheduler
} // namespace NQdb
