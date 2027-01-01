#pragma once

#include <qdb/plan/ops/operator.h>

namespace NQdb {

namespace NKernel {
struct TAnnotationContext;
}

// Aggregates of one group that are inputs of the same cross join and read the same plan
// through different filters become one aggregate over one read of that plan, see section 2.4
// of docs/arch/optimizations.md. Requires annotated types; returns whether the plan changed.
bool FuseAggregates(
    NQumir::NAst::TTypeFactory& types,
    TOperatorPtr& root,
    const NKernel::TAnnotationContext& annotation);

} // namespace NQdb
