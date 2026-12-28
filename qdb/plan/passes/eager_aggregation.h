#pragma once

#include <qdb/kernel/annotate_type.h>
#include <qdb/plan/ops/operator.h>

namespace NQdb {

// Eager aggregation (Yan and Larson, VLDB 1995): an aggregate over joins gets a
// preaggregate of one join input, grouped by the columns the plan above reads
// from that input, and then merges the groups instead of the rows. See "Eager
// aggregation" in docs/arch/optimizations.md for the conditions. Requires
// annotated types, pruned columns and estimated stats; true when the plan changed.
bool ApplyEagerAggregation(
    NQumir::NAst::TTypeFactory& types,
    TOperatorPtr& root,
    const NKernel::TAnnotationContext& annotation);

} // namespace NQdb
