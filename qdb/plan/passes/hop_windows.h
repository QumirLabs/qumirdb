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
    // The rows of HOP over a stream, through the same operators. Told apart from
    // Stream only by HOP over it, which is refused.
    WindowedStream,
};

// Sees through CTE references.
EWindowing Windowing(const TOperatorPtr& plan);

// $window_end over $window_start, as the projection over the HOP that `plan` reads
// computes it (BuildHop); null without HOP. Does not see through CTE references.
NQumir::NAst::TExprPtr WindowEnd(const TOperatorPtr& plan);

// The input that `join` builds whatever the statistics say when the other one is
// a stream, which never ends; nullopt without a stream.
std::optional<EJoinFilterSide> StreamJoinBuildSide(const TJoinOperator& join);

// Makes an aggregate over windowed rows group by $window_start first and retypes the
// plan; refuses aggregates over streams and the joins that would give a row two
// windows or none, or wait for a stream to end (wiki HOP-windows).
std::expected<void, NQumir::TError> GroupByHopWindows(
    NQumir::NAst::TTypeFactory& types,
    TOperatorPtr& plan,
    const NKernel::TAnnotationContext& context);

// Drops $window_end and the projection over HOP that computes it when nothing reads
// it, and retypes the plan. Pruning would leave that projection as a step that only
// passes the columns of HOP on.
void DropUnreadWindowEnds(
    NQumir::NAst::TTypeFactory& types,
    TOperatorPtr& plan,
    const NKernel::TAnnotationContext& context);

} // namespace NQdb
