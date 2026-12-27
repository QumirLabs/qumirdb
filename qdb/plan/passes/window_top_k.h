#pragma once

#include <qdb/plan/ops/operator.h>
#include <qdb/plan/passes/const_eval.h>

namespace NQdb {

// Bounds a ranking window that a filter bounds by a constant rank: the window
// keeps only the rows of the first ranks of each partition (TWindowTopK).
void ApplyWindowTopK(const TOperatorPtr& root, TConstEvaluator& evaluator);

} // namespace NQdb
