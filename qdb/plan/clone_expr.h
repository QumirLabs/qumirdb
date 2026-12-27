#pragma once

#include <qumir/parser/ast.h>

#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace NQdb {

// Deep-clones an expression (every node freshly allocated). Passes such as
// QualifyColumns mutate expression nodes in place, so a subtree referenced more
// than once (e.g. a CTE inlined several times) must be cloned to keep the copies
// independent. A node shared within the expression, like the operand of BETWEEN,
// stays one node in the clone. Throws NQumir::TError on an unsupported node type.
NQumir::NAst::TExprPtr CloneExpr(const NQumir::NAst::TExprPtr& expr);

// CloneExpr of several expressions at once: a node they share stays one node.
std::vector<NQumir::NAst::TExprPtr> CloneExprs(const std::vector<NQumir::NAst::TExprPtr>& exprs);

// The clone or rewrite of each node an expression shares, like the operand of BETWEEN,
// made once by a walk over it, so that every slot of the node gets the same result.
class TSharedNodes {
public:
    // Where the result for `node` goes, empty on its first visit and valid while more
    // nodes are added. Null for a node with one owner, which no other slot can reach.
    NQumir::NAst::TExprPtr* Result(const NQumir::NAst::TExprPtr& node);

private:
    // The key node is held so its address stays unique.
    std::unordered_map<const NQumir::NAst::TExpr*,
        std::pair<NQumir::NAst::TExprPtr, NQumir::NAst::TExprPtr>> Results_;
};

// What RemapIdents puts in place of a column: another column name, or a clone of Expr.
struct TRemapTarget {
    std::string Name;
    NQumir::NAst::TExprPtr Expr;
};

// Replaces every identifier of `expr` that `renameFromTo` names, in place.
void RemapIdents(NQumir::NAst::TExprPtr& expr, const std::unordered_map<std::string, TRemapTarget>& renameFromTo);

} // namespace NQdb
