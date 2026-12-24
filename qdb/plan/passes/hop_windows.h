#pragma once

#include <qdb/kernel/annotate_type.h>
#include <qdb/plan/ops/join.h>
#include <qdb/plan/ops/operator.h>

#include <qumir/error.h>

#include <expected>
#include <optional>

namespace NQdb {

// How the rows of a plan come from streams (ITable::IsStream) and HOP windows.
enum class EWindowing {
    // A table: no stream or HOP below.
    None,
    // The rows of HOP over a table, through filters, projections and joins with a table.
    Windowed,
    // The groups of an aggregate over windowed rows, through the same operators.
    Aggregated,
    // The rows of a stream, through the same operators.
    Stream,
    // The rows of HOP over a stream, through the same operators.
    WindowedStream,
    // The groups of an aggregate over a windowed stream, through the same operators.
    AggregatedStream,
};

// Sees through CTE references.
EWindowing Windowing(const TOperatorPtr& plan);

// The input that `join` builds whatever the statistics say when the other one is
// a stream, which never ends; nullopt without a stream.
std::optional<EJoinFilterSide> StreamJoinBuildSide(const TJoinOperator& join);

// An aggregate over windowed rows groups per window, as in the Dataflow model:
// $window_start becomes its first group key, so without GROUP BY it gives one row
// per non-empty window. The projections between HOP and the aggregate pass
// $window_start on. Retypes the plan and its CTE definitions when it changes them.
// Refuses an aggregate over a stream without HOP, which never finishes, and the
// joins that would give a row two windows or none, or that would wait for a stream
// to end: two streams, HOP on both sides, a stream with HOP over a table, and
// either on the null-supplying side of an outer join.
std::expected<void, NQumir::TError> GroupByHopWindows(
    NQumir::NAst::TTypeFactory& types,
    TOperatorPtr& plan,
    const NKernel::TAnnotationContext& context);

} // namespace NQdb
