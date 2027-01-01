#include <qdb/plan/clone_operator.h>

#include <qdb/plan/clone_expr.h>

namespace NQdb {

TOperatorPtr CloneOperator(const TOperatorPtr& op) {
    auto clone = op->Copy();
    for (auto& input : clone->MutableInputs()) {
        input = CloneOperator(input);
    }
    for (auto* expr : clone->MutableExprs()) {
        if (*expr) {
            *expr = CloneExpr(*expr);
        }
    }
    return clone;
}

} // namespace NQdb
