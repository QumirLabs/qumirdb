#pragma once

#include <qumir/parser/ast.h>

namespace NQdb {

// Deep-clones an expression (every node freshly allocated). Passes such as
// QualifyColumns mutate expression nodes in place, so a subtree referenced more
// than once (e.g. a CTE inlined several times) must be cloned to keep the copies
// independent. A node shared within the expression, like the operand of BETWEEN,
// stays one node in the clone. Throws NQumir::TError on an unsupported node type.
NQumir::NAst::TExprPtr CloneExpr(const NQumir::NAst::TExprPtr& expr);

} // namespace NQdb
