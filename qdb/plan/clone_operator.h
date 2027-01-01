#pragma once

#include <qdb/plan/ops/operator.h>

namespace NQdb {

// Independent deep copy of an operator subtree (new nodes + cloned expressions).
TOperatorPtr CloneOperator(const TOperatorPtr& op);

} // namespace NQdb
