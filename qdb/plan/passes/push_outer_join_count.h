#pragma once

#include <qdb/plan/ops/operator.h>

namespace NQdb {

bool PushOuterJoinCount(NQumir::NAst::TTypeFactory& types, TOperatorPtr& root);

} // namespace NQdb
