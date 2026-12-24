#include <qdb/plan/passes/hop_windows.h>

#include <qdb/plan/ops/aggregate.h>
#include <qdb/plan/ops/cte_ref.h>
#include <qdb/plan/ops/hop.h>
#include <qdb/plan/ops/join.h>
#include <qdb/plan/ops/project.h>
#include <qdb/plan/passes/typing.h>

#include <algorithm>
#include <string>
#include <unordered_map>
#include <vector>

namespace NQdb {

using namespace NQumir::NAst;

namespace {

using TDefinitionWindowing = std::unordered_map<const TCteDefinition*, EWindowing>;

// The windowing of `op` from those of its inputs. Two windowed inputs are refused
// (joins here, set operations in the builder), so the first windowed one decides.
EWindowing OwnWindowing(const TOperatorPtr& op, const std::vector<EWindowing>& inputs) {
    if (TMaybeOp<THopOperator>(op)) {
        return EWindowing::Windowed;
    }
    const auto windowed = std::ranges::find_if(inputs, [](EWindowing input) {
        return input != EWindowing::None;
    });
    if (windowed == inputs.end()) {
        return EWindowing::None;
    }
    return TMaybeOp<TAggregateOperator>(op) ? EWindowing::Aggregated : *windowed;
}

EWindowing Windowing(const TOperatorPtr& plan, TDefinitionWindowing& definitions) {
    if (auto ref = TMaybeOp<TCteRef>(plan)) {
        const auto* def = ref.Cast()->Def().get();
        if (auto found = definitions.find(def); found != definitions.end()) {
            return found->second;
        }
        const auto windowing = Windowing(def->Plan, definitions);
        definitions.emplace(def, windowing);
        return windowing;
    }
    std::vector<EWindowing> inputs;
    for (const auto& input : plan->Inputs()) {
        inputs.push_back(Windowing(input, definitions));
    }
    return OwnWindowing(plan, inputs);
}

// A windowed row keeps the $window_start of exactly one HOP, never a NULL one.
std::expected<void, NQumir::TError> CheckJoin(EJoinType type, EWindowing left, EWindowing right) {
    const bool leftHop = left != EWindowing::None;
    const bool rightHop = right != EWindowing::None;
    if (leftHop && rightHop) {
        return std::unexpected(NQumir::TError("HOP on both sides of a join is not supported"));
    }
    const bool padsLeft = type == EJoinType::Right || type == EJoinType::Full;
    const bool padsRight = type == EJoinType::Left || type == EJoinType::Full;
    if ((padsLeft && leftHop) || (padsRight && rightHop)) {
        return std::unexpected(NQumir::TError("HOP on the null-supplying side of an outer join is not supported"));
    }
    return {};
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
    TDefinitionWindowing Definitions;
    bool Changed = false;
};

// Returns the windowing of `op`. Post-order, so that the joins below are checked and
// the inner aggregate of COUNT(DISTINCT) groups by the window first.
std::expected<EWindowing, NQumir::TError> GroupByWindows(TOperatorPtr& op, TGrouping& grouping) {
    if (auto ref = TMaybeOp<TCteRef>(op)) {
        auto& def = *ref.Cast()->Def();
        if (auto found = grouping.Definitions.find(&def); found != grouping.Definitions.end()) {
            return found->second;
        }
        auto windowing = GroupByWindows(def.Plan, grouping);
        if (windowing) {
            grouping.Definitions.emplace(&def, *windowing);
        }
        return windowing;
    }
    std::vector<EWindowing> inputs;
    for (auto& input : op->MutableInputs()) {
        auto windowing = GroupByWindows(input, grouping);
        if (!windowing) {
            return windowing;
        }
        inputs.push_back(*windowing);
    }
    if (auto join = TMaybeOp<TJoinOperator>(op)) {
        if (auto checked = CheckJoin(join.Cast()->JoinType(), inputs[0], inputs[1]); !checked) {
            return std::unexpected(checked.error());
        }
    }
    const auto windowing = OwnWindowing(op, inputs);
    auto maybeAggregate = TMaybeOp<TAggregateOperator>(op);
    if (!maybeAggregate || windowing == EWindowing::None) {
        return windowing;
    }
    auto aggregate = maybeAggregate.Cast();
    PassWindowStart(aggregate->Input());
    std::vector<std::string> keys{std::string(THopOperator::WindowStartColumn)};
    keys.insert(keys.end(), aggregate->GroupKeys().begin(), aggregate->GroupKeys().end());
    // Rebuilt: an aggregate without GROUP BY is global, and it no longer is.
    op = NQumir::MakeIntrusive<TAggregateOperator>(
        grouping.Types, aggregate->Input(), std::move(keys), aggregate->Aggs());
    grouping.Changed = true;
    return windowing;
}

} // namespace

EWindowing Windowing(const TOperatorPtr& plan) {
    TDefinitionWindowing definitions;
    return Windowing(plan, definitions);
}

std::expected<void, NQumir::TError> GroupByHopWindows(
    NQumir::NAst::TTypeFactory& types,
    TOperatorPtr& plan,
    const NKernel::TAnnotationContext& context)
{
    TGrouping grouping{.Types = types};
    if (auto windowing = GroupByWindows(plan, grouping); !windowing) {
        return std::unexpected(windowing.error());
    }
    if (!grouping.Changed) {
        return {};
    }
    for (const auto& def : CollectCteDefinitions(plan)) {
        AnnotateTypes(types, def->Plan, context);
        def->OutputType = def->Plan->OutputColumns();
    }
    AnnotateTypes(types, plan, context);
    return {};
}

} // namespace NQdb
