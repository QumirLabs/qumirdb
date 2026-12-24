#include <qdb/plan/passes/hop_windows.h>

#include <qdb/plan/ops/aggregate.h>
#include <qdb/plan/ops/cte_ref.h>
#include <qdb/plan/ops/hop.h>
#include <qdb/plan/ops/project.h>
#include <qdb/plan/passes/typing.h>

#include <algorithm>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace NQdb {

using namespace NQumir::NAst;

namespace {

using TDefinitionWindowing = std::unordered_map<const TCteDefinition*, EWindowing>;

EWindowing Windowing(const TOperatorPtr& plan, TDefinitionWindowing& definitions) {
    if (TMaybeOp<THopOperator>(plan)) {
        return EWindowing::Windowed;
    }
    if (auto ref = TMaybeOp<TCteRef>(plan)) {
        const auto* def = ref.Cast()->Def().get();
        if (auto found = definitions.find(def); found != definitions.end()) {
            return found->second;
        }
        const auto windowing = Windowing(def->Plan, definitions);
        definitions.emplace(def, windowing);
        return windowing;
    }
    auto windowing = EWindowing::None;
    for (const auto& input : plan->Inputs()) {
        windowing = std::max(windowing, Windowing(input, definitions));
    }
    if (windowing != EWindowing::None && TMaybeOp<TAggregateOperator>(plan)) {
        return EWindowing::Aggregated;
    }
    return windowing;
}

// Makes the windowed rows of `op` carry $window_start.
void PassWindowStart(const TOperatorPtr& op) {
    // HOP computes it; a windowed aggregate below, rewritten first, groups by it.
    if (TMaybeOp<THopOperator>(op) || TMaybeOp<TAggregateOperator>(op)) {
        return;
    }
    if (auto ref = TMaybeOp<TCteRef>(op)) {
        PassWindowStart(ref.Cast()->Def()->Plan);
        return;
    }
    if (auto project = TMaybeOp<TProjectOperator>(op)) {
        const std::string name(THopOperator::WindowStartColumn);
        auto& projections = project.Cast()->MutableProjections();
        if (std::ranges::none_of(projections, [&](const TProjectionSpec& spec) { return spec.Name == name; })) {
            projections.push_back({.Name = name, .Expression = NQumir::MakeIntrusive<TIdentExpr>(NQumir::TLocation{}, name)});
        }
    }
    for (const auto& input : op->Inputs()) {
        if (Windowing(input) != EWindowing::None) {
            PassWindowStart(input);
        }
    }
}

struct TGrouping {
    TTypeFactory& Types;
    std::unordered_set<const TCteDefinition*> Definitions;
    bool Changed = false;
};

// Post-order, so that the inner aggregate of COUNT(DISTINCT) groups by the window first.
void GroupByWindows(TOperatorPtr& op, TGrouping& grouping) {
    if (auto ref = TMaybeOp<TCteRef>(op)) {
        auto& def = *ref.Cast()->Def();
        if (grouping.Definitions.insert(&def).second) {
            GroupByWindows(def.Plan, grouping);
        }
        return;
    }
    for (auto& input : op->MutableInputs()) {
        GroupByWindows(input, grouping);
    }
    auto maybeAggregate = TMaybeOp<TAggregateOperator>(op);
    if (!maybeAggregate || Windowing(maybeAggregate.Cast()->Input()) == EWindowing::None) {
        return;
    }
    auto aggregate = maybeAggregate.Cast();
    PassWindowStart(aggregate->Input());
    std::vector<std::string> keys{std::string(THopOperator::WindowStartColumn)};
    keys.insert(keys.end(), aggregate->GroupKeys().begin(), aggregate->GroupKeys().end());
    // Rebuilt: an aggregate without GROUP BY is global, and it no longer is.
    op = NQumir::MakeIntrusive<TAggregateOperator>(
        grouping.Types, aggregate->Input(), std::move(keys), aggregate->Aggs());
    grouping.Changed = true;
}

} // namespace

EWindowing Windowing(const TOperatorPtr& plan) {
    TDefinitionWindowing definitions;
    return Windowing(plan, definitions);
}

void GroupByHopWindows(
    NQumir::NAst::TTypeFactory& types,
    TOperatorPtr& plan,
    const NKernel::TAnnotationContext& context)
{
    TGrouping grouping{.Types = types};
    GroupByWindows(plan, grouping);
    if (!grouping.Changed) {
        return;
    }
    for (const auto& def : CollectCteDefinitions(plan)) {
        AnnotateTypes(types, def->Plan, context);
        def->OutputType = def->Plan->OutputColumns();
    }
    AnnotateTypes(types, plan, context);
}

} // namespace NQdb
