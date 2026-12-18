#pragma once

#include <qumir/parser/ast.h>

namespace NQdb {
namespace NKernel {

// Evaluates each repeated subexpression of `expr` once. `expr` is what a kernel evaluates
// for one row: a SQL expression, or a block of them in order. An occurrence that runs on
// every path to the later ones is bound to a local where it ran, and they read the local;
// an occurrence in a branch that may not run (an if arm, the right operand of && and ||)
// is never moved out of it. A row error stays the one the expression raised before. An
// `expr` that holds one node twice (not a tree) is left as is.
void EvaluateRepeatsOnce(NQumir::NAst::TExprPtr& expr);

} // namespace NKernel
} // namespace NQdb
