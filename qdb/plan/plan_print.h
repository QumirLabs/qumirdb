#pragma once

#include <qdb/plan/ops/operator.h>
#include <qdb/plan/ops/aggregate.h>
#include <qdb/plan/ops/join.h>
#include <qdb/plan/ops/sort.h>

#include <qdb/scheduler/settings/settings_fwd.h>

#include <qumir/parser/ast.h>

#include <iosfwd>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace NQdb {

std::string ExprLine(const NQumir::NAst::TExprPtr& expr);
// " [l = r, ...]" with the names as EXPLAIN shows them; empty for a join without keys.
std::string JoinKeysLabel(const TJoinOperator& join);
// A join line names its build side only when `joinTable` is given: the side
// depends on the table the engine runs.
std::string JoinPlanLabel(
    const TJoinOperator& join,
    std::optional<NScheduler::EJoinTableKind> joinTable = std::nullopt);
std::string AggregatePlanLabel(const TAggregateOperator& aggregate);
std::string SortPlanLabel(
    std::string_view kind,
    const std::vector<TSortKey>& keys,
    std::optional<int64_t> limit = std::nullopt);
std::string PlanLabel(
    const TOperatorPtr& op,
    std::optional<NScheduler::EJoinTableKind> joinTable = std::nullopt);

struct TPlanPrintOptions {
    // The row and cost estimates of each operator, as EXPLAIN prints them.
    bool Estimates = true;
    // The join table of the engine; set, join lines print their build side.
    std::optional<NScheduler::EJoinTableKind> JoinTable;
};

void PrintPlanTree(
    std::ostream& out,
    const TOperatorPtr& op,
    TPlanPrintOptions options = {},
    const std::string& prefix = "",
    bool isLast = true,
    bool isRoot = true);

// Prints each CTE definition tree followed by the main tree, so references
// (cte-ref/cte-consumer #id) can be looked up.
void PrintPlanTreeWithCtes(std::ostream& out, const TOperatorPtr& plan, TPlanPrintOptions options = {});

} // namespace NQdb
