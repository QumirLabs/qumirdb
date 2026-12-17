#pragma once

#include <qdb/kernel/annotate_type.h>
#include <qdb/plan/ops/operator.h>

namespace NQdb {

// `context` for a kernel over the rows of `input`: a DECIMAL column read unchanged from a
// Parquet column, through renaming projections, the operators that pass input columns on,
// UNION ALL, group keys and MIN/MAX, has the range of that column's min/max statistics
// (TAnnotationContext::DecimalRange).
NKernel::TAnnotationContext KernelInputContext(const NKernel::TAnnotationContext& context, const TOperatorPtr& input);

} // namespace NQdb
