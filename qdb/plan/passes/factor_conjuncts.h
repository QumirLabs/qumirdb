#pragma once

#include <qumir/parser/ast.h>

#include <string>
#include <vector>

namespace NQdb {

// Canonical structural key: equal expressions map to the same key. Operands of
// commutative operators are ordered, so `a == b` and `b == a` match.
std::string ExprKey(const NQumir::NAst::TExprPtr& expr);

// The conjuncts that every branch has, in the order of the first branch, and what
// is left of each branch:  (a AND x) OR (a AND y)  gives  a  and  [x], [y].
struct TFactoredBranches {
    std::vector<NQumir::NAst::TExprPtr> Common;
    std::vector<std::vector<NQumir::NAst::TExprPtr>> Rest;
};
TFactoredBranches FactorBranches(std::vector<std::vector<NQumir::NAst::TExprPtr>> branches);
// The OR of what is left, each branch once; null when nothing is left of some
// branch, which the common conjuncts then imply.
NQumir::NAst::TExprPtr AnyRest(const TFactoredBranches& factored);

// Splits `expr` into top-level conjuncts, additionally factoring atoms common to
// every branch of a disjunction:  (a AND x) OR (a AND y) == a AND (x OR y).  The
// hoisted common atoms and the reduced disjunction are appended to `out`. This
// exposes a join equality buried inside an OR to key extraction.
void FactorConjuncts(const NQumir::NAst::TExprPtr& expr, std::vector<NQumir::NAst::TExprPtr>& out);

} // namespace NQdb
