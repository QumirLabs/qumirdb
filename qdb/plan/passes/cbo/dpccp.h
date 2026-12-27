#pragma once

#include <qdb/plan/ops/operator.h>
#include <qdb/plan/passes/estimate_stats.h>

#include <qumir/parser/ast.h>

#include <cstddef>
#include <string>
#include <vector>

// DPccp join ordering: https://www.vldb.org/conf/2006/p930-moerkotte.pdf

namespace NQdb {
namespace NCbo {

// Join-graph edge: equality between columns of two leaves.
struct TJoinEdge {
    std::string LeftCol;
    std::string RightCol;
};

constexpr size_t MaxRelations = 12;

// Work budget of the enumeration with implied-equality edges, in emitted
// csg-cmp pairs; any graph of up to seven relations stays below it. Past it the
// order is solved with written edges only, following the idea of switching the search
// strategy by problem size (Neumann and Radke, SIGMOD 2018,
// https://doi.org/10.1145/3183713.3183733).
constexpr size_t CsgCmpPairBudget = 5000;

// What a DpccpJoinOrder call spent.
struct TDpccpStats {
    // Connected subset pairs the enumeration with implied-equality edges
    // emitted; it stops counting at the budget.
    size_t CsgCmpPairs = 0;
    // The budget ran out and the order was solved with written-predicate edges only.
    bool FellBack = false;
};

// Optimal bushy inner-join tree minimizing the planner cost stored in Stats_;
// joins are key-less (ExtractEquiJoins keys them later). nullptr when DP does
// not apply (n > MaxRelations or disconnected graph). Leaves must carry Stats_.
// Each join considered is estimated as the plan estimates it: it has a key for
// each equivalence class of the edges' columns with columns in both inputs,
// and its residual are the `residuals` that read columns of both inputs and of
// no other relation. Residuals do not connect leaves.
TOperatorPtr DpccpJoinOrder(
    NQumir::NAst::TTypeFactory& types,
    const std::vector<TOperatorPtr>& leaves,
    const std::vector<TJoinEdge>& edges,
    const std::vector<NQumir::NAst::TExprPtr>& residuals,
    TConstEvaluator& evaluator,
    TDpccpStats* stats = nullptr);

} // namespace NCbo
} // namespace NQdb
