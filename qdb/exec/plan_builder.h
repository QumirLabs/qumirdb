#pragma once

#include <qdb/exec/plan.h>
#include <qdb/scheduler/lowering/plan_lowerer.h>

#include <expected>
#include <string>

namespace NQdb {

std::expected<TExecPlan, std::string> BuildExecPlan(
    const NScheduler::TLoweredPlan& lowered);

// The numbers of a limit stage, whose operator is a limit or a skip.
TExecPlanLimit StageLimit(TExecStageId stageId, const IOperator& op);

} // namespace NQdb
