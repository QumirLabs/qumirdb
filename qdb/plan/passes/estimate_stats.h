#pragma once

#include <qdb/plan/ops/operator.h>

#include <qumir/parser/ast.h>
#include <qumir/parser/type.h>

#include <cstdint>
#include <memory>
#include <string>
#include <unordered_set>
#include <utility>
#include <vector>

namespace NQdb {

class TConstEvaluator;

// `evaluator` folds the constants of the estimated predicates; the estimates of
// one query share it.
TStatsPtr EstimateStats(TOperatorPtr op, TConstEvaluator& evaluator);

// EstimateStats after a rewrite late in the pipeline. An operator that cannot be
// estimated any more, such as a join above a CTE consumer, keeps its estimate.
void ReestimateStats(const TOperatorPtr& op, TConstEvaluator& evaluator);

class TJoinOperator;
struct TJoinKey;

// Statistics of `join` from the estimated stats of its inputs, which the join
// order search also uses for the joins it considers. With `columns`, only
// those columns get statistics: the search reads the ones of its keys and
// residuals.
TStatsPtr EstimateJoinStats(
    const NQumir::TIntrusivePtr<TJoinOperator>& join,
    TConstEvaluator& evaluator,
    const std::unordered_set<std::string>* columns = nullptr);

// The row count EstimateJoinStats gives an inner join of `left` and `right`
// on `keys` with `residual` (null for none), without the join's column
// statistics: the join order search estimates every split it considers.
uint64_t EstimateInnerJoinRows(
    const TOperatorPtr& left,
    const TOperatorPtr& right,
    const std::vector<TJoinKey>& keys,
    const NQumir::NAst::TExprPtr& residual,
    TConstEvaluator& evaluator);

// The combinations of values a set of columns holds, the groups of an
// aggregate over them. See "Group count" in docs/arch/optimizations.md.
struct TGroupCount {
    // Of the columns with an NDV in `input` or below; the others can only add
    // groups.
    double Known = 1.0;
    // Of all columns, with a default NDV for those without one.
    double Guessed = 1.0;
};

// `input` carries its estimated stats.
TGroupCount EstimateGroups(const TOperatorPtr& input, const std::vector<std::string>& keys);

// Width estimate used by the CBO cost model. Strings are costed as the
// materialized StringView (ptr + size), not as their payload bytes.
double EstimateTypeWidth(const NQumir::NAst::TTypePtr& type);

// Width of a named output column of `op` (8.0 when unknown).
double ColumnWidth(const TOperatorPtr& op, const std::string& name);

// The key width EstimateJoinCost takes for a join of `left` and `right` on `keys`.
double JoinKeyWidth(const TOperatorPtr& left, const TOperatorPtr& right,
    const std::vector<TJoinKey>& keys);

// Browser/native neutral join work model. Units are abstract byte-ish work:
// child costs + key scan work + materialized output width + per-output-batch
// overhead. The batch overhead intentionally mirrors the browser join
// materialization granularity so bushy plans that create many wide rowsets are
// visible to CBO.
double EstimateJoinCost(
    double leftCost,
    double rightCost,
    double leftRows,
    double rightRows,
    double outputRows,
    double outputRowWidth,
    double keyWidth);

// The part of EstimateJoinCost that grows with the left rows, per left row, of
// a join that outputs `share` of them; the per-batch overhead is spread per row.
double JoinCostPerLeftRow(double share, double outputRowWidth, double keyWidth);

} // namespace NQdb
