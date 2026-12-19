#pragma once

#include <qumir/parser/ast.h>

#include <string>
#include <unordered_set>

namespace NQdb {

void FlattenConjuncts(const NQumir::NAst::TExprPtr& expr, std::vector<NQumir::NAst::TExprPtr>& out);

// parts[0] op parts[1] op ..., left-deep: the inverse of FlattenConjuncts and FlattenDisjuncts.
NQumir::NAst::TExprPtr Combine(const std::vector<NQumir::NAst::TExprPtr>& parts, NQumir::NAst::TOperator op);

} // namespace NQdb
