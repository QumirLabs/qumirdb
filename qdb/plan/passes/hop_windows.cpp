#include <qdb/plan/passes/hop_windows.h>

#include <qdb/plan/ops/aggregate.h>
#include <qdb/plan/ops/cte_ref.h>
#include <qdb/plan/ops/hop.h>
#include <qdb/plan/ops/join.h>
#include <qdb/plan/ops/project.h>
#include <qdb/plan/ops/source.h>
#include <qdb/plan/passes/typing.h>

#include <algorithm>
#include <string>
#include <unordered_map>
#include <vector>

namespace NQdb {

using namespace NQumir::NAst;

namespace {

using TDefinitionWindowing = std::unordered_map<const TCteDefinition*, EWindowing>;

bool IsStream(EWindowing windowing) {
    return windowing == EWindowing::Stream || windowing == EWindowing::WindowedStream;
}

// The windowing of `op` from those of its inputs. Two inputs other than tables are
// refused (joins here, set operations in the builder), so the first such one decides.
EWindowing OwnWindowing(const TOperatorPtr& op, const std::vector<EWindowing>& inputs) {
    if (auto source = TMaybeOp<TSourceOperator>(op)) {
        return source.Cast()->GetTable()->IsStream() ? EWindowing::Stream : EWindowing::None;
    }
    const auto found = std::ranges::find_if(inputs, [](EWindowing input) {
        return input != EWindowing::None;
    });
    const auto input = found == inputs.end() ? EWindowing::None : *found;
    if (TMaybeOp<THopOperator>(op)) {
        return input == EWindowing::Stream ? EWindowing::WindowedStream : EWindowing::Windowed;
    }
    if (TMaybeOp<TAggregateOperator>(op) && input == EWindowing::Windowed) {
        return EWindowing::Aggregated;
    }
    return input;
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

// A windowed row keeps the $window_start of exactly one HOP, never a NULL one. A
// stream joins only a table without HOP, and the join never waits for it to end.
std::expected<void, NQumir::TError> CheckJoin(EJoinType type, EWindowing left, EWindowing right) {
    if (IsStream(left) && IsStream(right)) {
        return std::unexpected(NQumir::TError("a join of two streams is not supported"));
    }
    if (left != EWindowing::None && right != EWindowing::None) {
        return std::unexpected(NQumir::TError(IsStream(left) || IsStream(right)
            ? "a join of a stream with HOP over a table is not supported"
            : "HOP on both sides of a join is not supported"));
    }
    const bool padsLeft = type == EJoinType::Right || type == EJoinType::Full;
    const bool padsRight = type == EJoinType::Left || type == EJoinType::Full;
    const auto padded = padsLeft && left != EWindowing::None ? left
        : padsRight ? right
        : EWindowing::None;
    if (padded != EWindowing::None) {
        return std::unexpected(NQumir::TError(IsStream(padded)
            ? "a stream on the null-supplying side of an outer join is not supported"
            : "HOP on the null-supplying side of an outer join is not supported"));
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
    if (!maybeAggregate) {
        return windowing;
    }
    // Without HOP it never finishes; over HOP it needs watermarks and a window flush,
    // which do not exist yet. Checked on the plan, so it covers every route to an aggregate.
    if (IsStream(windowing)) {
        return std::unexpected(NQumir::TError("an aggregate over a stream is not supported"));
    }
    if (windowing != EWindowing::Aggregated) {
        return windowing;
    }
    auto aggregate = maybeAggregate.Cast();
    // The builder grouped by the window start it saw in the aggregate input.
    if (!aggregate->GroupKeys().empty() && aggregate->GroupKeys().front() == THopOperator::WindowStartColumn) {
        return windowing;
    }
    PassWindowStart(aggregate->Input());
    std::vector<std::string> keys{std::string(THopOperator::WindowStartColumn)};
    keys.insert(keys.end(), aggregate->GroupKeys().begin(), aggregate->GroupKeys().end());
    // Rebuilt: an aggregate without GROUP BY is global, and it no longer is.
    op = NQumir::MakeIntrusive<TAggregateOperator>(
        grouping.Types, aggregate->Input(), std::move(keys), aggregate->Aggs());
    grouping.Changed = true;
    return windowing;
}

bool HasHop(const TOperatorPtr& op) {
    return TMaybeOp<THopOperator>(op) || std::ranges::any_of(op->Inputs(), HasHop);
}

bool ReadsWindowEnd(const TOperatorPtr& op) {
    return op->ComputeReferencedColumns().contains(std::string(THopOperator::WindowEndColumn))
        || std::ranges::any_of(op->Inputs(), ReadsWindowEnd);
}

// Takes $window_end out of the projections over HOP, and drops the ones left passing
// the columns of HOP on: one renamed in place, as SeparateRight does, stays.
void DropWindowEnds(TOperatorPtr& op) {
    if (auto maybeProject = TMaybeOp<TProjectOperator>(op)) {
        auto project = maybeProject.Cast();
        if (TMaybeOp<THopOperator>(project->Input())) {
            auto& projections = project->MutableProjections();
            std::erase_if(projections, [](const TProjectionSpec& spec) {
                return spec.Name == THopOperator::WindowEndColumn;
            });
            const bool passes = std::ranges::all_of(projections, [](const TProjectionSpec& spec) {
                auto ident = TMaybeNode<TIdentExpr>(spec.Expression);
                return ident && ident.Cast()->Name == spec.Name;
            });
            if (passes) {
                op = project->Input();
            }
        }
    }
    for (auto& input : op->MutableInputs()) {
        DropWindowEnds(input);
    }
}

void Retype(TTypeFactory& types, TOperatorPtr& plan, const NKernel::TAnnotationContext& context) {
    for (const auto& def : CollectCteDefinitions(plan)) {
        AnnotateTypes(types, def->Plan, context);
        def->OutputType = def->Plan->OutputColumns();
    }
    AnnotateTypes(types, plan, context);
}

} // namespace

EWindowing Windowing(const TOperatorPtr& plan) {
    TDefinitionWindowing definitions;
    return Windowing(plan, definitions);
}

NQumir::NAst::TExprPtr WindowEnd(const TOperatorPtr& plan) {
    if (auto maybeProject = TMaybeOp<TProjectOperator>(plan)) {
        auto project = maybeProject.Cast();
        if (TMaybeOp<THopOperator>(project->Input())) {
            const auto& projections = project->Projections();
            const auto end = std::ranges::find(projections, THopOperator::WindowEndColumn, &TProjectionSpec::Name);
            return end == projections.end() ? nullptr : end->Expression;
        }
    }
    for (const auto& input : plan->Inputs()) {
        if (auto end = WindowEnd(input)) {
            return end;
        }
    }
    return nullptr;
}

std::optional<EJoinFilterSide> StreamJoinBuildSide(const TJoinOperator& join) {
    if (IsStream(Windowing(join.Left()))) {
        return EJoinFilterSide::Right;
    }
    if (IsStream(Windowing(join.Right()))) {
        return EJoinFilterSide::Left;
    }
    return std::nullopt;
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
    if (grouping.Changed) {
        Retype(types, plan, context);
    }
    return {};
}

void DropUnreadWindowEnds(
    NQumir::NAst::TTypeFactory& types,
    TOperatorPtr& plan,
    const NKernel::TAnnotationContext& context)
{
    const auto definitions = CollectCteDefinitions(plan);
    std::vector<TOperatorPtr*> plans{&plan};
    for (const auto& def : definitions) {
        plans.push_back(&def->Plan);
    }
    const auto any = [&](bool (*test)(const TOperatorPtr&)) {
        return std::ranges::any_of(plans, [&](const TOperatorPtr* each) {
            return test(*each);
        });
    };
    if (!any(HasHop) || any(ReadsWindowEnd)) {
        return;
    }
    for (auto* each : plans) {
        DropWindowEnds(*each);
    }
    Retype(types, plan, context);
}

} // namespace NQdb
