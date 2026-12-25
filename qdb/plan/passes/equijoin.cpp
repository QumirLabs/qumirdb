#include "equijoin.h"

#include <qdb/plan/ops/aggregate.h>
#include <qdb/plan/ops/filter.h>
#include <qdb/plan/ops/hop.h>
#include <qdb/plan/ops/join.h>
#include <qdb/plan/ops/limit.h>
#include <qdb/plan/ops/project.h>
#include <qdb/plan/ops/sort.h>
#include <qdb/plan/ops/union.h>
#include <qdb/plan/ops/window.h>
#include <qdb/plan/clone_expr.h>
#include <qdb/plan/internal_names.h>
#include <qdb/plan/passes/simplify_outer_joins.h>
#include <qdb/plan/passes/unbound_vars.h>
#include <qdb/plan/types/nullable.h>
#include <qdb/utils/union_find.h>

#include "factor_conjuncts.h"
#include "flatten_conjuncts.h"
#include "flatten_disjuncts.h"
#include "const_fold.h"

#include <algorithm>
#include <iterator>
#include <optional>
#include <set>
#include <stdexcept>
#include <unordered_map>
#include <unordered_set>
#include <utility>

namespace NQdb {

using namespace NQumir::NAst;
using namespace NQumir::NAst::NLiterals;

namespace {

// PushOnly pushes single-side predicates to leaves but leaves joins empty-key;
// ExtractKeys additionally lifts equalities into join keys.
enum class EMode { PushOnly, ExtractKeys };

struct TConjuct {
    TExprPtr Expr = nullptr;
    bool equiv = false;
    std::string left;
    std::string right;
};

TExprPtr ConjuctExpr(const TConjuct& conj) {
    if (conj.Expr) {
        return conj.Expr;
    } else {
        return
            NQumir::MakeIntrusive<TBinaryExpr>(NQumir::TLocation{}, TOperator("=="),
                NQumir::MakeIntrusive<TIdentExpr>(NQumir::TLocation{}, conj.left),
                NQumir::MakeIntrusive<TIdentExpr>(NQumir::TLocation{}, conj.right));
    }
}

TExprPtr Conjoin(const std::vector<TConjuct>& conjucts) {
    TExprPtr result;
    for (const auto& conj : conjucts) {
        auto expr = ConjuctExpr(conj);
        result = result
            ? NQumir::MakeIntrusive<TBinaryExpr>(expr->Location, TOperator("&&"), result, expr)
            : expr;
    }
    return result;
}

TOperatorPtr Materialize(NQumir::NAst::TTypeFactory& types, TOperatorPtr result, const std::vector<TConjuct>& conjucts) {
    return conjucts.empty()
        ? result
        : NQumir::MakeIntrusive<TFilterOperator>(types, std::move(result), Conjoin(conjucts));
}

std::vector<TJoinKey> ExtractJoinKeys(const std::set<std::string>& leftCols, std::set<std::string> rightCols, TUnionFind<std::string>& unionFind)
{
    std::vector<TJoinKey> joinKeys;
    for (const auto& left : leftCols) {
        std::optional<std::string> found;
        for (const auto& right : rightCols) {
            if (unionFind.Connected(left, right)) {
                found = right;
                break;
            }
        }
        if (found) {
            joinKeys.emplace_back(left, *found);
            rightCols.erase(*found);
        }
    }
    return joinKeys;
}

void ExtractConjucts(std::vector<TConjuct>& ret, const TExprPtr& expr) {
    std::vector<TExprPtr> conjucts;
    FactorConjuncts(expr, conjucts);
    for (auto conj : conjucts) {
        auto& cur = ret.emplace_back(TConjuct{conj});
        auto maybeBinary = TMaybeNode<TBinaryExpr>(conj);
        if (!maybeBinary) {
            continue;
        }
        auto binary = maybeBinary.Cast();
        if (binary->Operator != "==") {
            continue;
        }
        auto identLeft = TMaybeNode<TIdentExpr>(binary->Left());
        auto identRight = TMaybeNode<TIdentExpr>(binary->Right());
        if (!identLeft) {
            continue;
        }
        if (!identRight) {
            continue;
        }
        cur.equiv = true;
        cur.left = identLeft.Cast()->Name;
        cur.right = identRight.Cast()->Name;
    }
}

std::unordered_set<std::string> JoinColumns(int side, const NQumir::TIntrusivePtr<TJoinOperator>& join) {
    std::unordered_set<std::string> ret;
    auto sideInput = side == 0
        ? join->Left()
        : join->Right();
    auto&& schema = sideInput->OutputColumns();
    if (!schema) {
        return ret;
    }

    for (const auto& [name, _] : schema->Fields) {
        ret.insert(name);
    }
    return ret;
}

std::unordered_set<std::string> ColumnsOf(const TConjuct& conj) {
    if (conj.equiv) {
        return {conj.left, conj.right};
    }
    return FindUnboundVars(conj.Expr);
}

bool Covers(
    const std::unordered_set<std::string>& cols,
    const std::unordered_set<std::string>& side)
{
    for (const auto& col : cols) {
        if (side.count(col) == 0) {
            return false;
        }
    }
    return true;
}

// True when every column shares the same qualifier (alias) prefix, i.e. the
// conjunct constrains a single relation. Only these are pushed to leaves in
// PushOnly mode; multi-relation conjuncts (join edges) stay in the top filter.
bool SingleRelation(const TConjuct& conj) {
    std::string prefix;
    bool first = true;
    for (const auto& col : ColumnsOf(conj)) {
        auto dot = col.find('.');
        std::string rel = dot == std::string::npos ? col : col.substr(0, dot);
        if (first) {
            prefix = rel;
            first = false;
        } else if (rel != prefix) {
            return false;
        }
    }
    return !first;
}

// Weakens a disjunction into a single-side necessary condition: per disjunct,
// keep only the atoms over `side`; if a disjunct constrains no `side` column,
// nothing can be derived. Returns null when there is nothing to push.
TExprPtr DeriveSideFilter(const TExprPtr& expr, const std::unordered_set<std::string>& side) {
    std::vector<TExprPtr> disjuncts;
    FlattenDisjuncts(expr, disjuncts);
    if (disjuncts.size() < 2) {
        return nullptr;
    }

    std::vector<TExprPtr> parts;
    for (const auto& disjunct : disjuncts) {
        std::vector<TExprPtr> atoms;
        FlattenConjuncts(disjunct, atoms);

        std::vector<TExprPtr> kept;
        for (const auto& atom : atoms) {
            if (Covers(FindUnboundVars(atom), side)) {
                kept.push_back(atom);
            }
        }
        if (kept.empty()) {
            return nullptr;
        }
        parts.push_back(Combine(kept, TOperator("&&")));
    }
    return Combine(parts, TOperator("||"));
}

struct TRemapTarget {
    std::string Name;
    NQumir::NAst::TExprPtr Expr;
};

void RemapIdents(
    NQumir::NAst::TExprPtr& expr,
    const std::unordered_map<std::string, TRemapTarget>& renameFromTo,
    TSharedNodes& remapped)
{
    // A shared node is remapped once, as a second rename could map it again.
    auto* result = remapped.Result(expr);
    if (result && *result) {
        expr = *result;
        return;
    }
    if (auto maybeIdent = TMaybeNode<NQumir::NAst::TIdentExpr>(expr)) {
        auto ident = maybeIdent.Cast();
        auto name = ident->Name;
        auto maybeRename = renameFromTo.find(name);
        if (maybeRename != renameFromTo.end()) {
            auto target = maybeRename->second;
            if (target.Expr) {
                // Clone: the substituted expression is shared with its source
                // (a projection spec / branch constant) and must stay independent
                // of further in-place rewrites of the pushed predicate.
                expr = CloneExpr(target.Expr);
            } else {
                ident->Name = target.Name;
            }
        }
    } else {
        for (auto& child : expr->MutableChildren()) {
            RemapIdents(child, renameFromTo, remapped);
        }
    }
    if (result) {
        *result = expr;
    }
}

void RemapIdents(NQumir::NAst::TExprPtr& expr, const std::unordered_map<std::string, TRemapTarget>& renameFromTo) {
    TSharedNodes remapped;
    RemapIdents(expr, renameFromTo, remapped);
}

struct TContext {
    std::vector<TConjuct> Conjucts;
    EMode Mode = EMode::ExtractKeys;
    TConstFolder& Folder;
};

TOperatorPtr Process(NQumir::NAst::TTypeFactory& types, TOperatorPtr node, TContext ctx);

TOperatorPtr ProcessAggregate(NQumir::NAst::TTypeFactory& types, NQumir::TIntrusivePtr<TAggregateOperator> aggregate, TContext ctx) {
    if (!aggregate->GroupingSets().empty()) {
        aggregate->MutableInput() = Process(types, aggregate->Input(), {{}, ctx.Mode, ctx.Folder});
        return Materialize(types, aggregate, ctx.Conjucts);
    }

    std::unordered_set<std::string> groupCols(
        aggregate->GroupKeys().begin(), aggregate->GroupKeys().end());

    // A global aggregate owns its group even when the input is empty, so a
    // predicate on it (HAVING NULL) must not be pushed below it.
    std::vector<TConjuct> pushable;
    std::vector<TConjuct> keep;
    for (auto& conj : ctx.Conjucts) {
        if (!aggregate->IsGlobal() && !groupCols.empty() && Covers(ColumnsOf(conj), groupCols)) {
            pushable.push_back(std::move(conj));
        } else {
            keep.push_back(std::move(conj));
        }
    }

    aggregate->MutableInput() = Process(types, aggregate->Input(), {pushable, ctx.Mode, ctx.Folder});
    return Materialize(types, aggregate, keep);
}

TOperatorPtr ProcessLimit(NQumir::NAst::TTypeFactory& types, NQumir::TIntrusivePtr<TLimitOperator> limit, TContext ctx) {
    limit->MutableInput() = Process(types, limit->Input(), {{}, ctx.Mode, ctx.Folder});
    return Materialize(types, limit, ctx.Conjucts);
}

// In PushOnly mode a project is not a barrier: a predicate over its output
// columns is rewritten into the input namespace (each output column replaced by
// its defining projection expression) and pushed below.
TOperatorPtr ProcessProject(NQumir::NAst::TTypeFactory& types, NQumir::TIntrusivePtr<TProjectOperator> project, TContext ctx) {
    // ExtractKeys keeps the barrier: its conjuncts carry equi-key info (the
    // `equiv` flag lifted into join keys downstream); rewriting `col == col`
    // through the projection would flatten it to a plain predicate and lose keys.
    if (ctx.Mode != EMode::PushOnly) {
        project->MutableInput() = Process(types, project->Input(), {{}, ctx.Mode, ctx.Folder});
        return Materialize(types, project, ctx.Conjucts);
    }

    std::unordered_map<std::string, TRemapTarget> rewrite;
    for (const auto& spec : project->Projections()) {
        rewrite[spec.Name] = TRemapTarget{.Expr = spec.Expression};
    }

    std::vector<TConjuct> pushable;
    std::vector<TConjuct> keep;
    for (auto& conj : ctx.Conjucts) {
        bool mapped = true;
        for (const auto& col : ColumnsOf(conj)) {
            if (!rewrite.count(col)) {
                mapped = false;
                break;
            }
        }
        if (!mapped) {
            keep.push_back(std::move(conj));
            continue;
        }
        auto rewritten = CloneExpr(ConjuctExpr(conj));
        RemapIdents(rewritten, rewrite);
        pushable.push_back(TConjuct{std::move(rewritten)});
    }

    project->MutableInput() = Process(types, project->Input(), {std::move(pushable), ctx.Mode, ctx.Folder});
    return Materialize(types, project, keep);
}

TOperatorPtr ProcessSort(NQumir::NAst::TTypeFactory& types, NQumir::TIntrusivePtr<TSortOperator> sort, TContext ctx) {
    sort->MutableInput() = Process(types, sort->Input(), {{}, ctx.Mode, ctx.Folder});
    return Materialize(types, sort, ctx.Conjucts);
}

TOperatorPtr ProcessTopSort(NQumir::NAst::TTypeFactory& types, NQumir::TIntrusivePtr<TTopSortOperator> topSort, TContext ctx) {
    topSort->MutableInput() = Process(types, topSort->Input(), {{}, ctx.Mode, ctx.Folder});
    return Materialize(types, topSort, ctx.Conjucts);
}

// A window is a partial barrier: a predicate over PARTITION BY columns only can
// pass below it (dropping whole partitions never changes a per-partition window
// result), while predicates over its output columns or non-partition inputs stay
// above.
TOperatorPtr ProcessWindow(NQumir::NAst::TTypeFactory& types, NQumir::TIntrusivePtr<TWindowOperator> window, TContext ctx) {
    std::unordered_set<std::string> partitionCols(
        window->PartitionKeys().begin(), window->PartitionKeys().end());

    std::vector<TConjuct> pushable;
    std::vector<TConjuct> keep;
    for (auto& conj : ctx.Conjucts) {
        if (!partitionCols.empty() && Covers(ColumnsOf(conj), partitionCols)) {
            pushable.push_back(std::move(conj));
        } else {
            keep.push_back(std::move(conj));
        }
    }

    window->MutableInput() = Process(types, window->Input(), {std::move(pushable), ctx.Mode, ctx.Folder});
    return Materialize(types, window, keep);
}

// HOP repeats each row once per window and computes only the window column, so
// a predicate over its input columns holds for the copies as for the row.
TOperatorPtr ProcessHop(NQumir::NAst::TTypeFactory& types, NQumir::TIntrusivePtr<THopOperator> hop, TContext ctx) {
    std::unordered_set<std::string> inputCols;
    for (const auto& [name, _] : hop->Input()->OutputColumns()->Fields) {
        inputCols.insert(name);
    }

    std::vector<TConjuct> pushable;
    std::vector<TConjuct> keep;
    for (auto& conj : ctx.Conjucts) {
        if (Covers(ColumnsOf(conj), inputCols)) {
            pushable.push_back(std::move(conj));
        } else {
            keep.push_back(std::move(conj));
        }
    }

    hop->MutableInput() = Process(types, hop->Input(), {std::move(pushable), ctx.Mode, ctx.Folder});
    return Materialize(types, hop, keep);
}

// A closed projection is a constant within its branch, so it can be substituted
// for the column in a pushed predicate and then const-folded (e.g. the
// `'s'`/`'c'`/`'w'` sale_type tags of a UNION ALL). Returns nullptr when the
// branch has no top Project, `pos` is out of range, or the projection still
// references input columns.
TExprPtr ClosedBranchProjection(const TOperatorPtr& branch, size_t pos) {
    auto project = TMaybeOp<TProjectOperator>(branch);
    if (!project) {
        return nullptr;
    }
    const auto& projections = project.Cast()->Projections();
    if (pos >= projections.size()) {
        return nullptr;
    }
    const auto& expr = projections[pos].Expression;
    if (!expr || !FindUnboundVars(expr).empty()) {
        return nullptr;
    }
    return expr;
}

TOperatorPtr ProcessUnion(NQumir::NAst::TTypeFactory& types, NQumir::TIntrusivePtr<TUnionAllOperator> unionAll, TContext ctx) {
    const auto outColumns = unionAll->OutputColumns();
    const auto& outFields = outColumns->Fields;
    // 1: build column name -> column id mapping
    std::unordered_map<std::string, int> columnNameToId;
    for (const auto& [field, _] : outFields) {
        columnNameToId[field] = columnNameToId.size();
    }

    auto branches = unionAll->Inputs();
    std::vector<TOperatorPtr> newInputs; newInputs.reserve(branches.size());
    for (const auto& branch : branches) {
        std::unordered_map<std::string, TRemapTarget> remapFromTo;
        const auto branchColumns = branch->OutputColumns();
        const auto& branchFields = branchColumns->Fields;
        std::vector<TConjuct> branchConjucts;
        branchConjucts.reserve(ctx.Conjucts.size());
        std::vector<NQumir::NAst::TExprPtr> branchConstColumns(branchFields.size());
        for (int i = 0; i < branchConstColumns.size(); ++i) {
            branchConstColumns[i] = ClosedBranchProjection(branch, i);
        }

        bool branchIsDead = false;
        // 2. build cloned predicates with remapped columns
        for (const auto& conj : ctx.Conjucts) {
            for (const auto& col : ColumnsOf(conj)) {
                auto idx = columnNameToId.at(col);
                if (branchConstColumns[idx]) {
                    remapFromTo[col] = TRemapTarget {
                        .Expr = branchConstColumns[idx]
                    };
                } else {
                    remapFromTo[col] = TRemapTarget {
                        .Name = branchFields[idx].first
                    };
                }
            }

            auto cloned = CloneExpr(conj.Expr);
            RemapIdents(cloned, remapFromTo);
            cloned = ctx.Folder.Fold(cloned);
            std::optional<bool> branchValue;
            if (auto maybeNumber = TMaybeNode<TNumberExpr>(cloned)) {
                auto number = maybeNumber.Cast();
                if (number->IsFloat()) {
                    branchValue = number->FloatValue != 0.0;
                } else {
                    branchValue = number->IntValue != 0;
                }
            }

            if (branchValue) {
                if (*branchValue == false) {
                    branchIsDead = true;
                    break;
                }
            } else {
                auto newConj = conj; newConj.Expr = std::move(cloned);
                branchConjucts.push_back(std::move(newConj));
            }
        }

        if (!branchIsDead) {
            newInputs.emplace_back(Process(types, branch, {std::move(branchConjucts), ctx.Mode, ctx.Folder}));
        }
    }

    if (newInputs.empty()) {
        // all branches folded => empty operator
        return NQumir::MakeIntrusive<TLimitOperator>(types, branches.front(), 0);
    }
    if (newInputs.size() == 1) {
        return newInputs[0];
    }
    unionAll->SetInputs(std::move(newInputs));
    return Materialize(types, unionAll, {});
}

// Outer joins are excluded: pushing onto the null-extended side changes results.
bool IsRedistributable(EJoinType type) {
    return type == EJoinType::Inner
        || type == EJoinType::LeftSemi || type == EJoinType::LeftAnti
        || type == EJoinType::RightSemi || type == EJoinType::RightAnti;
}

TOperatorPtr ProcessJoin(NQumir::NAst::TTypeFactory& types, NQumir::TIntrusivePtr<TJoinOperator> join, TContext ctx)
{
    if (ctx.Mode == EMode::PushOnly) {
        auto leftCols = JoinColumns(0, join);
        auto rightCols = JoinColumns(1, join);
        std::vector<TConjuct> leftConjucts;
        std::vector<TConjuct> rightConjucts;
        std::vector<TConjuct> keep;
        for (const auto& conj : ctx.Conjucts) {
            auto cols = ColumnsOf(conj);
            if (Covers(cols, leftCols)) {
                leftConjucts.emplace_back(conj);
            } else if (Covers(cols, rightCols)) {
                rightConjucts.emplace_back(conj);
            } else {
                keep.emplace_back(conj);
            }
        }
        join->MutableLeft() = Process(types, join->Left(), {std::move(leftConjucts), ctx.Mode, ctx.Folder});
        join->MutableRight() = Process(types, join->Right(), {std::move(rightConjucts), ctx.Mode, ctx.Folder});
        return Materialize(types, join, keep);
    }

    // An anti join returns the rows of one input that match nothing, and its
    // own condition decides what matches. A conjunct of that condition may
    // narrow only the other input; one that reads just the preserved input
    // stays in the residual. Predicates from above read only the output, which
    // is the preserved input, and go there.
    const bool preservesLeft = join->JoinType() == EJoinType::LeftAnti;
    const bool preservesRight = join->JoinType() == EJoinType::RightAnti;
    std::vector<TConjuct> above;
    if (preservesLeft || preservesRight) {
        above = std::exchange(ctx.Conjucts, {});
    }

    // Fold the join's own residual into the pool so explicit JOIN ON and
    // decorrelated semi/anti correlations feed key extraction too.
    std::vector<TConjuct>& pool = ctx.Conjucts;
    if (join->Filter()) {
        ExtractConjucts(pool, join->Filter());
        join->MutableFilter() = nullptr;
        join->MutableDerivedSideFilters().clear();
    }

    TUnionFind<std::string> unionFind;
    for (const auto& conj : pool) {
        if (conj.equiv) {
            unionFind.Union(conj.left, conj.right);
        }
    }

    auto leftCols = JoinColumns(0, join);
    auto rightCols = JoinColumns(1, join);

    auto addEquivConjuct = [](std::vector<TConjuct>& out, const std::string& left, const std::string& right) {
        if (left != right) {
            out.emplace_back(TConjuct{nullptr, true, left, right});
        }
    };

    std::vector<TConjuct> newConjucts;
    std::vector<std::string> equivCols;
    std::unordered_set<std::string> seenEquivCols;
    for (const auto& conj : pool) {
        if (!conj.equiv) {
            newConjucts.emplace_back(conj);
            continue;
        }
        if (seenEquivCols.insert(conj.left).second) {
            equivCols.push_back(conj.left);
        }
        if (seenEquivCols.insert(conj.right).second) {
            equivCols.push_back(conj.right);
        }
    }

    auto& keys = join->MutableKeys();
    std::unordered_set<std::string> assignedEquivCols;
    for (const auto& root : equivCols) {
        if (assignedEquivCols.count(root)) {
            continue;
        }

        std::vector<std::string> cls;
        for (const auto& col : equivCols) {
            if (unionFind.Connected(root, col)) {
                cls.push_back(col);
                assignedEquivCols.insert(col);
            }
        }

        std::vector<std::string> left;
        std::vector<std::string> right;
        for (const auto& col : cls) {
            if (leftCols.count(col)) {
                left.push_back(col);
            } else if (rightCols.count(col)) {
                right.push_back(col);
            } else {
                // The column is part of an equi-join class but exists in neither
                // input schema - it cannot become a key nor be pushed to a child,
                // so the edge would be silently dropped (turning the join into an
                // accidental cross product). This means an upstream column stayed
                // unqualified/unresolved; fail loudly instead of producing a plan
                // that materializes a cartesian.
                throw std::logic_error(
                    "ExtractEquiJoins: equi-join column '" + col +
                    "' is absent from both join inputs (unqualified or unresolved "
                    "column); the join edge would be dropped");
            }
        }

        if (!left.empty() && !right.empty()) {
            keys.emplace_back(left.front(), right.front());

            for (size_t i = 1; i < left.size(); ++i) {
                addEquivConjuct(newConjucts, left.front(), left[i]);
            }
            for (size_t i = 1; i < right.size(); ++i) {
                addEquivConjuct(newConjucts, right.front(), right[i]);
            }
        } else if (left.size() > 1) {
            for (size_t i = 1; i < left.size(); ++i) {
                addEquivConjuct(newConjucts, left.front(), left[i]);
            }
        } else if (right.size() > 1) {
            for (size_t i = 1; i < right.size(); ++i) {
                addEquivConjuct(newConjucts, right.front(), right[i]);
            }
        }
    }

    std::vector<TConjuct> leftConjucts;
    std::vector<TConjuct> rightConjucts;
    std::vector<TConjuct> residualConjucts;
    std::vector<TExprPtr> derivedFilters;
    for (const auto& conj : newConjucts) {
        auto cols = ColumnsOf(conj);
        if (!preservesLeft && Covers(cols, leftCols)) {
            leftConjucts.emplace_back(conj);
        } else if (!preservesRight && Covers(cols, rightCols)) {
            rightConjucts.emplace_back(conj);
        } else {
            residualConjucts.emplace_back(conj);
            if (conj.Expr && !preservesLeft) {
                if (auto derived = DeriveSideFilter(conj.Expr, leftCols)) {
                    leftConjucts.emplace_back(TConjuct{derived});
                    derivedFilters.push_back(std::move(derived));
                }
            }
            if (conj.Expr && !preservesRight) {
                if (auto derived = DeriveSideFilter(conj.Expr, rightCols)) {
                    rightConjucts.emplace_back(TConjuct{derived});
                    derivedFilters.push_back(std::move(derived));
                }
            }
        }
    }
    if (preservesLeft) {
        leftConjucts.insert(leftConjucts.end(), above.begin(), above.end());
    } else if (preservesRight) {
        rightConjucts.insert(rightConjucts.end(), above.begin(), above.end());
    }

    if (!residualConjucts.empty()) {
        join->MutableFilter() = Conjoin(residualConjucts);
        join->MutableDerivedSideFilters() = std::move(derivedFilters);
    }

    join->MutableLeft() = Process(types, join->Left(), {std::move(leftConjucts), ctx.Mode, ctx.Folder});
    join->MutableRight() = Process(types, join->Right(), {std::move(rightConjucts), ctx.Mode, ctx.Folder});
    return join;
}

// The columns of a null-extended input that the ON condition of a LEFT or RIGHT
// join equates with columns of the preserved input, keyed by the preserved
// column: the keys and the column equalities of the residual. Only columns of
// one type pair up, so that equal values satisfy the same predicates.
std::unordered_map<std::string, TRemapTarget> EquatedNullExtendedColumns(
    const TJoinOperator& join, bool preservesLeft)
{
    std::unordered_map<std::string, TTypePtr> leftTypes;
    std::unordered_map<std::string, TTypePtr> rightTypes;
    for (const auto& [name, type] : join.Left()->OutputColumns()->Fields) {
        leftTypes.emplace(name, type);
    }
    for (const auto& [name, type] : join.Right()->OutputColumns()->Fields) {
        rightTypes.emplace(name, type);
    }

    std::unordered_map<std::string, TRemapTarget> equated;
    auto equate = [&](const std::string& left, const std::string& right) {
        auto leftType = leftTypes.find(left);
        auto rightType = rightTypes.find(right);
        if (leftType == leftTypes.end() || rightType == rightTypes.end()
            || UnwrapNullableType(leftType->second) != UnwrapNullableType(rightType->second))
        {
            return;
        }
        if (preservesLeft) {
            equated.emplace(left, TRemapTarget{.Name = right});
        } else {
            equated.emplace(right, TRemapTarget{.Name = left});
        }
    };
    for (const auto& key : join.Keys()) {
        equate(key.Left, key.Right);
    }
    if (join.Filter()) {
        std::vector<TConjuct> on;
        ExtractConjucts(on, join.Filter());
        for (const auto& conj : on) {
            if (conj.equiv) {
                equate(conj.left, conj.right);
                equate(conj.right, conj.left);
            }
        }
    }
    return equated;
}

// A predicate over preserved columns that the ON condition equates with
// null-extended ones also restricts the null-extended input. A row of that
// input matches only preserved rows whose equated columns hold the same
// non-NULL values, and every preserved row satisfies the predicate. The rows
// the restriction drops therefore match nothing, and a LEFT or RIGHT join never
// returns unmatched rows of its null-extended input. Only a null-rejecting
// predicate is transferred: it also drops the rows whose equated columns are
// NULL, so it is the whole restriction the matches imply. This is the inference
// through equalities of predicate move-around (Levy, Mumick and Sagiv, VLDB
// 1994) in the one direction an outer join allows: an unmatched preserved row
// is returned whatever the other input holds.
void TransferThroughEqualities(
    const TConjuct& conj,
    const std::unordered_set<std::string>& cols,
    const std::unordered_map<std::string, TRemapTarget>& equated,
    std::vector<TConjuct>& out)
{
    if (!std::ranges::all_of(cols, [&](const auto& col) { return equated.contains(col); })
        || !RejectsNulls(ConjuctExpr(conj), cols))
    {
        return;
    }
    auto transferred = CloneExpr(ConjuctExpr(conj));
    RemapIdents(transferred, equated);
    ExtractConjucts(out, transferred);
}

// Outer join. WHERE predicates from above may only be pushed onto the preserved
// side (Left keeps left, Right keeps right, Full neither). The ON residual is
// different: a non-key ON conjunct constraining only the null-extended side can
// be filtered on that side before the join - equivalent for an outer join, and
// it keeps the conjunct out of the join residual.
TOperatorPtr ProcessOuterJoin(NQumir::NAst::TTypeFactory& types, NQumir::TIntrusivePtr<TJoinOperator> join, TContext ctx) {
    EJoinType type = join->JoinType();
    auto leftCols = JoinColumns(0, join);
    auto rightCols = JoinColumns(1, join);

    std::vector<TConjuct> leftConjucts;
    std::vector<TConjuct> rightConjucts;

    // Pull equi keys out of the ON residual (keys + residual together stay equal
    // to the original ON); push the null-extended side's own conjuncts down to it.
    if (ctx.Mode == EMode::ExtractKeys && join->Filter()) {
        std::vector<TConjuct> on;
        ExtractConjucts(on, join->Filter());

        TUnionFind<std::string> unionFind;
        for (const auto& conj : on) {
            if (conj.equiv) {
                unionFind.Union(conj.left, conj.right);
            }
        }

        std::unordered_set<std::string> used;
        auto& keys = join->MutableKeys();
        // Ordered traversal keeps key selection and composite key layout stable
        // across standard libraries, including runtime-filter key projections.
        const std::set<std::string> orderedLeftCols(leftCols.begin(), leftCols.end());
        std::set<std::string> orderedRightCols(rightCols.begin(), rightCols.end());
        for (auto& key : ExtractJoinKeys(orderedLeftCols, std::move(orderedRightCols), unionFind)) {
            used.insert(key.Left);
            used.insert(key.Right);
            keys.push_back(std::move(key));
        }

        std::vector<TConjuct> residual;
        for (const auto& conj : on) {
            if (conj.equiv && used.count(conj.left) && used.count(conj.right)) {
                continue;
            }
            auto cols = ColumnsOf(conj);
            if (type == EJoinType::Left && Covers(cols, rightCols)) {
                rightConjucts.emplace_back(conj);
            } else if (type == EJoinType::Right && Covers(cols, leftCols)) {
                leftConjucts.emplace_back(conj);
            } else {
                residual.emplace_back(conj);
            }
        }
        join->MutableFilter() = residual.empty() ? nullptr : Conjoin(residual);
    }

    std::unordered_map<std::string, TRemapTarget> equated;
    if (type == EJoinType::Left || type == EJoinType::Right) {
        equated = EquatedNullExtendedColumns(*join, type == EJoinType::Left);
    }
    std::vector<TConjuct> keep;
    for (const auto& conj : ctx.Conjucts) {
        auto cols = ColumnsOf(conj);
        if (type == EJoinType::Left && Covers(cols, leftCols)) {
            leftConjucts.emplace_back(conj);
            TransferThroughEqualities(conj, cols, equated, rightConjucts);
        } else if (type == EJoinType::Right && Covers(cols, rightCols)) {
            rightConjucts.emplace_back(conj);
            TransferThroughEqualities(conj, cols, equated, leftConjucts);
        } else {
            keep.emplace_back(conj);
        }
    }

    join->MutableLeft() = Process(types, join->Left(), {std::move(leftConjucts), ctx.Mode, ctx.Folder});
    join->MutableRight() = Process(types, join->Right(), {std::move(rightConjucts), ctx.Mode, ctx.Folder});
    return Materialize(types, join, keep);
}

TOperatorPtr Process(NQumir::NAst::TTypeFactory& types, TOperatorPtr node, TContext ctx) {
    if (auto maybeFilter = TMaybeOp<TFilterOperator>(node)) {
        auto filter = maybeFilter.Cast();
        if (ctx.Mode == EMode::PushOnly) {
            // Push only single-relation predicates down; keep the rest (join
            // edges) materialized here so the join chain stays intact.
            std::vector<TConjuct> all;
            ExtractConjucts(all, filter->Predicate());
            std::vector<TConjuct> kept;
            for (auto& conj : all) {
                if (SingleRelation(conj)) {
                    ctx.Conjucts.push_back(std::move(conj));
                } else {
                    kept.push_back(std::move(conj));
                }
            }
            auto inner = Process(types, filter->Input(), std::move(ctx));
            return Materialize(types, inner, kept);
        }
        ExtractConjucts(ctx.Conjucts, filter->Predicate());
        // drop the filter: its conjuncts move down into keys / lower nodes
        return Process(types, filter->Input(), std::move(ctx));
    } else if (auto maybeJoin = TMaybeOp<TJoinOperator>(node)) {
        auto join = maybeJoin.Cast();
        return IsRedistributable(join->JoinType())
            ? ProcessJoin(types, join, std::move(ctx))
            : ProcessOuterJoin(types, join, std::move(ctx));
    } else if (auto maybeProject = TMaybeOp<TProjectOperator>(node)) {
        auto project = maybeProject.Cast();
        return ProcessProject(types, project, std::move(ctx));
    } else if (auto maybeAggregate = TMaybeOp<TAggregateOperator>(node)) {
        auto aggregate = maybeAggregate.Cast();
        return ProcessAggregate(types, aggregate, std::move(ctx));
    } else if (auto maybeLimit = TMaybeOp<TLimitOperator>(node)) {
        auto limit = maybeLimit.Cast();
        return ProcessLimit(types, limit, std::move(ctx));
    } else if (auto maybeSort = TMaybeOp<TSortOperator>(node)) {
        auto sort = maybeSort.Cast();
        return ProcessSort(types, sort, std::move(ctx));
    } else if (auto maybeTopSort = TMaybeOp<TTopSortOperator>(node)) {
        auto topSort = maybeTopSort.Cast();
        return ProcessTopSort(types, topSort, std::move(ctx));
    } else if (auto maybeWindow = TMaybeOp<TWindowOperator>(node)) {
        auto window = maybeWindow.Cast();
        return ProcessWindow(types, window, std::move(ctx));
    } else if (auto maybeHop = TMaybeOp<THopOperator>(node)) {
        return ProcessHop(types, maybeHop.Cast(), std::move(ctx));
    } else if (auto maybeUnion = TMaybeOp<TUnionAllOperator>(node)) {
        auto unionAll = maybeUnion.Cast();
        return ProcessUnion(types, unionAll, std::move(ctx));
    }

    return Materialize(types, node, ctx.Conjucts);
}

// The operands of `conjunct`, left input first, when it equates an expression
// over one input with an expression over the other and at least one of them is
// not a plain column (column pairs are keyed through equivalence classes).
std::optional<std::pair<TExprPtr, TExprPtr>> SplitEquality(
    const TExprPtr& conjunct,
    const std::unordered_set<std::string>& leftCols,
    const std::unordered_set<std::string>& rightCols)
{
    auto maybeBinary = TMaybeNode<TBinaryExpr>(conjunct);
    if (!maybeBinary) {
        return std::nullopt;
    }
    auto binary = maybeBinary.Cast();
    if (binary->Operator != "=="_op
        || (TMaybeNode<TIdentExpr>(binary->Left()) && TMaybeNode<TIdentExpr>(binary->Right())))
    {
        return std::nullopt;
    }
    const auto lhs = FindUnboundVars(binary->Left());
    const auto rhs = FindUnboundVars(binary->Right());
    auto only = [](const auto& vars, const auto& side, const auto& other) {
        return !vars.empty() && Covers(vars, side) && !Covers(vars, other);
    };
    if (only(lhs, leftCols, rightCols) && only(rhs, rightCols, leftCols)) {
        return std::pair{binary->Left(), binary->Right()};
    }
    if (only(lhs, rightCols, leftCols) && only(rhs, leftCols, rightCols)) {
        return std::pair{binary->Right(), binary->Left()};
    }
    return std::nullopt;
}

// The key column of operand `expr`: the column itself, or a new column of the
// input that computes it.
std::string KeyColumn(const TExprPtr& expr, std::vector<TProjectionSpec>& computed, size_t& aliasCounter) {
    if (auto ident = TMaybeNode<TIdentExpr>(expr)) {
        return ident.Cast()->Name;
    }
    auto name = InternalName("join_expr_" + std::to_string(aliasCounter++));
    computed.push_back({.Name = name, .Expression = expr});
    return name;
}

// `input` with the `computed` columns added after all of its own.
TOperatorPtr AddComputedColumns(
    NQumir::NAst::TTypeFactory& types,
    const TOperatorPtr& input,
    std::vector<TProjectionSpec> computed)
{
    if (computed.empty()) {
        return input;
    }
    auto projections = PassThroughProjections(*input->OutputColumns());
    std::ranges::move(computed, std::back_inserter(projections));
    return NQumir::MakeIntrusive<TProjectOperator>(types, input, std::move(projections));
}

// Turns the residual equalities between an expression over one input and an
// expression over the other into hash keys: a projection below the join
// computes each expression on its own input, which avoids a nested loop over
// all pairs.
void KeyExpressionEqualities(NQumir::NAst::TTypeFactory& types, TOperatorPtr& root, size_t& aliasCounter) {
    for (auto& input : root->MutableInputs()) {
        KeyExpressionEqualities(types, input, aliasCounter);
    }
    auto maybeJoin = TMaybeOp<TJoinOperator>(root);
    if (!maybeJoin) {
        return;
    }
    auto join = maybeJoin.Cast();
    if (!join->Filter()) {
        return;
    }
    const auto leftCols = JoinColumns(0, join);
    const auto rightCols = JoinColumns(1, join);
    std::vector<TExprPtr> conjuncts;
    FactorConjuncts(join->Filter(), conjuncts);
    std::vector<TExprPtr> residual;
    std::vector<TProjectionSpec> leftComputed;
    std::vector<TProjectionSpec> rightComputed;
    for (const auto& conjunct : conjuncts) {
        auto operands = SplitEquality(conjunct, leftCols, rightCols);
        if (!operands) {
            residual.push_back(conjunct);
            continue;
        }
        join->MutableKeys().push_back({
            KeyColumn(operands->first, leftComputed, aliasCounter),
            KeyColumn(operands->second, rightComputed, aliasCounter),
        });
    }
    if (residual.size() == conjuncts.size()) {
        return;
    }
    join->MutableFilter() = Combine(residual, "&&"_op);

    // A semi or anti join outputs one input as is; project the computed key
    // columns away again when they were added to that input.
    const auto type = join->JoinType();
    const bool outputChanged =
        ((type == EJoinType::LeftSemi || type == EJoinType::LeftAnti) && !leftComputed.empty())
        || ((type == EJoinType::RightSemi || type == EJoinType::RightAnti) && !rightComputed.empty());
    auto restored = outputChanged
        ? PassThroughProjections(*join->OutputColumns())
        : std::vector<TProjectionSpec>{};
    join->MutableLeft() = AddComputedColumns(types, join->Left(), std::move(leftComputed));
    join->MutableRight() = AddComputedColumns(types, join->Right(), std::move(rightComputed));
    if (outputChanged) {
        root = NQumir::MakeIntrusive<TProjectOperator>(types, root, std::move(restored));
    }
}

bool IsNullJoinKey(
    const TConjuct& conjunct,
    const TJoinOperator& join,
    bool rightKey)
{
    auto call = TMaybeNode<TCallExpr>(conjunct.Expr);
    if (!call || call.Cast()->Args().size() != 1) {
        return false;
    }
    auto callee = TMaybeNode<TIdentExpr>(call.Cast()->Callee());
    auto column = TMaybeNode<TIdentExpr>(call.Cast()->Args().front());
    if (!callee || callee.Cast()->Name != "qdb_is_null" || !column) {
        return false;
    }
    return std::ranges::any_of(join.Keys(), [&](const TJoinKey& key) {
        return !key.NullsEqual
            && (rightKey ? key.Right : key.Left) == column.Cast()->Name;
    });
}

TOperatorPtr RewriteAntiJoins(
    NQumir::NAst::TTypeFactory& types,
    TOperatorPtr root,
    const std::unordered_set<std::string>& needed,
    bool& changed)
{
    if (auto filter = TMaybeOp<TFilterOperator>(root)) {
        auto join = TMaybeOp<TJoinOperator>(filter.Cast()->Input());
        if (join && (join.Cast()->JoinType() == EJoinType::Left
            || join.Cast()->JoinType() == EJoinType::Right))
        {
            // TPC-DS Q78's store-sales CTE includes:
            // SELECT ss_item_sk, sum(ss_quantity) FROM store_sales
            // LEFT JOIN store_returns ON sr_ticket_number = ss_ticket_number
            //                        AND sr_item_sk = ss_item_sk
            // WHERE sr_ticket_number IS NULL GROUP BY ss_item_sk
            // is an anti join: ordinary equality cannot match a NULL key,
            // even when the source key is nullable. A nullable payload such
            // as returns.comment is not a marker: matched rows may have NULL there.
            // Keep the whole ON condition, including any residual, and reject
            // the rewrite if a consumer or another WHERE conjunct needs returns.*.
            // RIGHT JOIN is the same rule with inputs and key pairs swapped;
            // normalize it to LeftAnti, which the executor already supports.
            const bool swapped = join.Cast()->JoinType() == EJoinType::Right;
            std::vector<TConjuct> conjuncts;
            ExtractConjucts(conjuncts, filter.Cast()->Predicate());
            std::vector<TConjuct> remaining;
            bool hasMarker = false;
            for (const auto& conjunct : conjuncts) {
                if (IsNullJoinKey(conjunct, *join.Cast(), !swapped)) {
                    hasMarker = true;
                } else {
                    remaining.push_back(conjunct);
                }
            }
            const auto preservedColumns = JoinColumns(swapped ? 1 : 0, join.Cast());
            if (hasMarker && Covers(needed, preservedColumns)
                && std::ranges::all_of(remaining, [&](const TConjuct& conjunct) {
                    return Covers(ColumnsOf(conjunct), preservedColumns);
                }))
            {
                auto keys = join.Cast()->Keys();
                if (swapped) {
                    for (auto& key : keys) {
                        std::swap(key.Left, key.Right);
                    }
                }
                auto anti = NQumir::MakeIntrusive<TJoinOperator>(
                    types, swapped ? join.Cast()->Right() : join.Cast()->Left(),
                    swapped ? join.Cast()->Left() : join.Cast()->Right(), std::move(keys),
                    EJoinType::LeftAnti, join.Cast()->Filter());
                anti->Location = join.Cast()->Location;
                root = Materialize(types, std::move(anti), remaining);
                changed = true;
            }
        }
    }

    auto inputs = root->MutableInputs();
    for (size_t index = 0; index < inputs.size(); ++index) {
        inputs[index] = RewriteAntiJoins(
            types, inputs[index], root->RequiredColumnsForChild(index, needed), changed);
    }
    return root;
}

} // namespace

TOperatorPtr PushDownPredicates(TOperatorPtr root, TConstFolder& folder) {
    return Process(folder.Types(), root, {{}, EMode::PushOnly, folder});
}

TOperatorPtr ExtractEquiJoins(TOperatorPtr root, TConstFolder& folder) {
    root = Process(folder.Types(), root, {{}, EMode::ExtractKeys, folder});
    size_t aliasCounter = 0;
    KeyExpressionEqualities(folder.Types(), root, aliasCounter);
    return root;
}

bool RewriteOuterJoinAsAnti(NQumir::NAst::TTypeFactory& types, TOperatorPtr& root) {
    if (!root) {
        return false;
    }
    std::unordered_set<std::string> needed;
    for (const auto& [name, type] : root->OutputColumns()->Fields) {
        needed.insert(name);
    }
    bool changed = false;
    root = RewriteAntiJoins(types, root, needed, changed);
    return changed;
}

} // namespace NQdb
