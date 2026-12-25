#include <qdb/plan/passes/push_outer_join_count.h>

#include <qdb/plan/internal_names.h>
#include <qdb/plan/ops/aggregate.h>
#include <qdb/plan/ops/join.h>
#include <qdb/plan/ops/project.h>

#include <algorithm>

namespace NQdb {

using namespace NQumir::NAst;

namespace {

bool ReducesJoinInput(const TStatsPtr& stats, const std::vector<std::string>& keys) {
    if (!stats) {
        return false;
    }
    // Preaggregation adds a hash table and an exchange. Require a substantial
    // estimated reduction even if each key can have one additional NULL group.
    const auto maxGroups = stats->RowCount / 4;
    uint64_t groups = 1;
    for (const auto& key : keys) {
        const auto it = stats->ColumnStats.find(key);
        if (it == stats->ColumnStats.end() || !it->second || !it->second->Ndv) {
            return false;
        }
        const auto ndv = *it->second->Ndv;
        if (ndv >= maxGroups / groups) {
            return false;
        }
        groups *= ndv + 1;
    }
    return true;
}

TOperatorPtr Rewrite(NQumir::NAst::TTypeFactory& types, const TAggregateOperator& aggregate) {
    auto maybeJoin = TMaybeOp<TJoinOperator>(aggregate.Input());
    if (!maybeJoin || aggregate.IsGlobal() || aggregate.GroupKeys().empty() ||
        !aggregate.GroupingSets().empty() || aggregate.Aggs().empty())
    {
        return nullptr;
    }
    const auto& join = *maybeJoin.Cast();
    if ((join.JoinType() != EJoinType::Left && join.JoinType() != EJoinType::Right) ||
        join.Keys().empty() || join.Filter())
    {
        return nullptr;
    }
    const size_t optionalSide = join.JoinType() == EJoinType::Left ? 1 : 0;
    const auto& optional = join.Inputs()[optionalSide];
    const auto* optionalSchema = optional->OutputColumns();
    const auto* preservedSchema = join.Inputs()[1 - optionalSide]->OutputColumns();
    if (!optionalSchema || !preservedSchema ||
        !std::ranges::all_of(aggregate.GroupKeys(), [&](const auto& key) {
            return FieldType(preservedSchema, key) != nullptr;
        }))
    {
        return nullptr;
    }
    for (const auto& agg : aggregate.Aggs()) {
        auto ident = TMaybeNode<TIdentExpr>(agg.Arg);
        if (agg.Func != "count" || !ident || !FieldType(optionalSchema, ident.Cast()->Name)) {
            return nullptr;
        }
    }

    std::vector<std::string> keys;
    for (const auto& key : join.Keys()) {
        const auto& name = optionalSide == 1 ? key.Right : key.Left;
        if (std::ranges::find(keys, name) == keys.end()) {
            keys.push_back(name);
        }
    }
    if (!ReducesJoinInput(optional->Stats_, keys)) {
        return nullptr;
    }

    std::vector<TAggregateSpec> counts;
    std::vector<TAggregateSpec> sums;
    std::vector<TProjectionSpec> outputs = PassThroughProjections(*aggregate.OutputColumns());
    size_t nextState = 0;
    for (size_t i = 0; i < aggregate.Aggs().size(); ++i) {
        const auto& agg = aggregate.Aggs()[i];
        std::string state;
        do {
            state = InternalName("join_count_" + std::to_string(nextState++));
        } while (FieldType(join.OutputColumns(), state));

        counts.push_back({.Name = state, .Func = "count", .Arg = agg.Arg});
        sums.push_back({
            .Name = agg.Name,
            .Func = "sum",
            .Arg = NQumir::MakeIntrusive<TIdentExpr>(NQumir::TLocation{}, state),
        });
        // The join has no count for an unmatched row. SUM ignores it unless
        // every row in the preserved group is unmatched, when COUNT returns 0.
        auto& output = outputs[aggregate.GroupKeys().size() + i];
        output.Expression = NQumir::MakeIntrusive<TCallExpr>(
            NQumir::TLocation{}, NQumir::MakeIntrusive<TIdentExpr>(NQumir::TLocation{}, "coalesce"),
            std::vector<TExprPtr>{output.Expression,
                NQumir::MakeIntrusive<TNumberExpr>(NQumir::TLocation{}, int64_t{0}, types)});
    }

    auto preaggregate = NQumir::MakeIntrusive<TAggregateOperator>(
        types, optional, std::move(keys), std::move(counts));
    auto countedJoin = NQumir::MakeIntrusive<TJoinOperator>(
        types, optionalSide == 0 ? TOperatorPtr(preaggregate) : join.Left(),
        optionalSide == 1 ? TOperatorPtr(preaggregate) : join.Right(),
        join.Keys(), join.JoinType(), nullptr);
    auto finalAggregate = NQumir::MakeIntrusive<TAggregateOperator>(
        types, std::move(countedJoin), aggregate.GroupKeys(), std::move(sums));
    auto result = NQumir::MakeIntrusive<TProjectOperator>(types, std::move(finalAggregate), std::move(outputs));
    result->AtMostOneRow = aggregate.AtMostOneRow;
    return result;
}

} // namespace

bool PushOuterJoinCount(NQumir::NAst::TTypeFactory& types, TOperatorPtr& root) {
    bool changed = false;
    for (auto& input : root->MutableInputs()) {
        changed |= PushOuterJoinCount(types, input);
    }
    if (auto aggregate = TMaybeOp<TAggregateOperator>(root)) {
        if (auto replacement = Rewrite(types, *aggregate.Cast())) {
            root = std::move(replacement);
            changed = true;
        }
    }
    return changed;
}

} // namespace NQdb
