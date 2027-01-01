#pragma once

#include <qdb/plan/ops/operator.h>

namespace NQdb {

// Rewrites `limit(project(x)) -> project(limit(x))`, valid because a projection
// preserves row count and order. Run before ApplyTopSort so a limit separated
// from its sort by a strip projection (an ORDER BY key absent from the select
// list) still fuses into a top-sort. A skip sinks through projections too, and
// `limit n (skip m (x))` becomes `skip m (limit n + m (x))`.
// Recursion visits all relational inputs. A limit moves only across projects and
// skips; it stays above filters, joins, unions, windows and other operators.
TOperatorPtr PushDownLimits(NQumir::NAst::TTypeFactory& types, const TOperatorPtr& root);

} // namespace NQdb
