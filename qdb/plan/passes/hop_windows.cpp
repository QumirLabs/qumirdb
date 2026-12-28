#include <qdb/plan/passes/hop_windows.h>

#include <qdb/io/table.h>
#include <qdb/plan/ops/aggregate.h>
#include <qdb/plan/ops/cte_ref.h>
#include <qdb/plan/ops/filter.h>
#include <qdb/plan/ops/hop.h>
#include <qdb/plan/ops/join.h>
#include <qdb/plan/ops/project.h>
#include <qdb/plan/ops/source.h>
#include <qdb/plan/passes/typing.h>

#include <algorithm>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <vector>

namespace NQdb {

using namespace NQumir::NAst;

namespace {

using TDefinitionWindowing = std::unordered_map<const TCteDefinition*, EWindowing>;

bool IsStream(EWindowing windowing) {
    return windowing == EWindowing::Stream || windowing == EWindowing::WindowedStream
        || windowing == EWindowing::AggregatedStream;
}

// The windowing of `op` from those of its inputs. Two inputs other than tables are
// refused (joins here, set operations in the builder), so the first such one decides.
EWindowing OwnWindowing(const TOperatorPtr& op, const std::vector<EWindowing>& inputs) {
    if (auto source = TMaybeOp<TSourceOperator>(op)) {
        return source.Cast()->GetTable()->IsStream() ? EWindowing::Stream : EWindowing::None;
    }
    // A SEMI or ANTI join outputs the rows of one input alone: the windows of HOP over a stream on
    // the other stay behind, and the rows are a stream's, with no event time.
    if (auto join = TMaybeOp<TJoinOperator>(op)) {
        const auto type = join.Cast()->JoinType();
        const bool left = type == EJoinType::LeftSemi || type == EJoinType::LeftAnti;
        if ((left || type == EJoinType::RightSemi || type == EJoinType::RightAnti)
            && inputs[left ? 0 : 1] == EWindowing::None && inputs[left ? 1 : 0] == EWindowing::WindowedStream)
        {
            return EWindowing::Stream;
        }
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
    if (TMaybeOp<TAggregateOperator>(op) && input == EWindowing::WindowedStream) {
        return EWindowing::AggregatedStream;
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

// The refusal of `op` over the windows of an aggregate of a stream, which only filters and
// projections read: the builder refuses the other constructs over them.
NQumir::TError NotSupportedOverStreamWindows(const TOperatorPtr& op) {
    if (TMaybeOp<TJoinOperator>(op)) {
        return NQumir::TError("a join with a windowed aggregate of a stream is not supported");
    }
    if (TMaybeOp<TAggregateOperator>(op)) {
        return NQumir::TError("an aggregate over a windowed aggregate of a stream is not supported");
    }
    throw std::logic_error("a windowed aggregate of a stream under " + std::string(op->RelName()));
}

bool HasColumn(const TOperatorPtr& op, const std::string& column) {
    return std::ranges::contains(op->OutputColumns()->Fields, column, &std::pair<std::string, TTypePtr>::first);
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
        const auto& name = THopOperator::WindowStartColumn;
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
    // The windowed aggregate of a stream passes its watermarks on after its windows, and only
    // row-by-row operators pass them on (Watermarks-plan), so only they may read its windows.
    if (std::ranges::contains(inputs, EWindowing::AggregatedStream)
        && !TMaybeOp<TFilterOperator>(op) && !TMaybeOp<TProjectOperator>(op))
    {
        return std::unexpected(NotSupportedOverStreamWindows(op));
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
    // Without HOP it never finishes. Checked on the plan, so it covers every route to an aggregate.
    if (windowing == EWindowing::Stream) {
        return std::unexpected(NQumir::TError("an aggregate over a stream is not supported"));
    }
    auto aggregate = maybeAggregate.Cast();
    // Over HOP it closes its windows on watermarks, which come from the event time of a stream column.
    if (windowing == EWindowing::AggregatedStream) {
        if (auto traced = TraceEventTime(StreamHop(aggregate->Input())); !traced) {
            return std::unexpected(NQumir::TError(
                std::string("an aggregate over a stream is not supported: ") + traced.error().what()));
        }
    }
    if (windowing != EWindowing::Aggregated && windowing != EWindowing::AggregatedStream) {
        return windowing;
    }
    // The builder grouped by the window start it saw in the aggregate input.
    if (!aggregate->GroupKeys().empty() && aggregate->GroupKeys().front() == THopOperator::WindowStartColumn) {
        return windowing;
    }
    PassWindowStart(aggregate->Input());
    std::vector<std::string> keys{THopOperator::WindowStartColumn};
    keys.insert(keys.end(), aggregate->GroupKeys().begin(), aggregate->GroupKeys().end());
    // Rebuilt: an aggregate without GROUP BY is global, and it no longer is.
    op = NQumir::MakeIntrusive<TAggregateOperator>(
        grouping.Types, aggregate->Input(), std::move(keys), aggregate->Aggs());
    grouping.Changed = true;
    return windowing;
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

const THopOperator& StreamHop(const TOperatorPtr& plan) {
    std::vector<TOperatorPtr> pending{plan};
    while (!pending.empty()) {
        auto op = std::move(pending.back());
        pending.pop_back();
        if (auto hop = TMaybeOp<THopOperator>(op)) {
            return *hop.Cast();
        }
        if (auto ref = TMaybeOp<TCteRef>(op)) {
            pending.push_back(ref.Cast()->Def()->Plan);
            continue;
        }
        pending.insert(pending.end(), op->Inputs().begin(), op->Inputs().end());
    }
    throw std::logic_error("a windowed stream without HOP");
}

std::expected<TEventTime, NQumir::TError> TraceEventTime(const THopOperator& hop) {
    const auto name = "HOP's time column " + BareColumnName(hop.TimeColumn());
    auto column = hop.TimeColumn();
    auto op = hop.Input();
    for (;;) {
        if (auto ref = TMaybeOp<TCteRef>(op)) {
            op = ref.Cast()->Def()->Plan;
        } else if (auto filter = TMaybeOp<TFilterOperator>(op)) {
            op = filter.Cast()->Input();
        } else if (auto maybeProject = TMaybeOp<TProjectOperator>(op)) {
            auto project = maybeProject.Cast();
            const auto& projections = project->Projections();
            const auto found = std::ranges::find(projections, column, &TProjectionSpec::Name);
            if (found == projections.end()) {
                throw std::logic_error("HOP's time column " + column + " is not an output of its input");
            }
            auto ident = TMaybeNode<TIdentExpr>(found->Expression);
            if (!ident) {
                return std::unexpected(NQumir::TError(name + " is computed by an expression"));
            }
            column = ident.Cast()->Name;
            op = project->Input();
        } else if (auto maybeJoin = TMaybeOp<TJoinOperator>(op)) {
            // A table carries no event time. The trace stops at the probe side too: nothing checks
            // that a join sends every row of a probe batch before the watermark after it (#1310).
            auto join = maybeJoin.Cast();
            const auto side = HasColumn(join->Left(), column) ? join->Left() : join->Right();
            if (!IsStream(Windowing(side))) {
                return std::unexpected(NQumir::TError(name + " comes from a table joined with the stream"));
            }
            return std::unexpected(NQumir::TError(
                "the rows of the stream pass a join before HOP; join the windows of HOP instead"));
        } else if (auto maybeSource = TMaybeOp<TSourceOperator>(op); maybeSource
            && maybeSource.Cast()->GetTable()->IsStream())
        {
            auto source = maybeSource.Cast();
            for (const auto& tableColumn : source->TableSchema().Columns) {
                if (source->OutputColumnName(tableColumn.Name) == column) {
                    return TEventTime{.Scan = source.Get(), .Column = std::string(tableColumn.Name)};
                }
            }
            throw std::logic_error("HOP's time column " + column + " is not a column of its stream");
        } else {
            throw std::logic_error("HOP over a stream reads " + std::string(op->RelName()));
        }
    }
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

} // namespace NQdb
