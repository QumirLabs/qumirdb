#pragma once

#include <qdb/kernel/annotate_type.h>
#include <qdb/plan/ops/operator.h>

#include <qumir/error.h>

#include <expected>

namespace NQdb {

// How the rows of a plan come from HOP windows.
enum class EWindowing {
    // No HOP below.
    None,
    // The rows of HOP, through filters, projections and joins with HOP on one side.
    Windowed,
    // The groups of an aggregate over windowed rows, through the same operators.
    Aggregated,
};

// Sees through CTE references.
EWindowing Windowing(const TOperatorPtr& plan);

// An aggregate over windowed rows groups per window, as in the Dataflow model:
// $window_start becomes its first group key, so without GROUP BY it gives one row
// per non-empty window. The projections between HOP and the aggregate pass
// $window_start on. Retypes the plan and its CTE definitions when it changes them.
// Refuses the joins that would give a row two windows or none: HOP on both sides,
// or on the null-supplying side of an outer join.
std::expected<void, NQumir::TError> GroupByHopWindows(
    NQumir::NAst::TTypeFactory& types,
    TOperatorPtr& plan,
    const NKernel::TAnnotationContext& context);

} // namespace NQdb
