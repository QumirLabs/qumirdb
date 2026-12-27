#pragma once

#include <qdb/io/rowset.h>
#include <qdb/scheduler/connection.h>

#include <cstdint>
#include <type_traits>

namespace NQdb {
namespace NScheduler {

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
