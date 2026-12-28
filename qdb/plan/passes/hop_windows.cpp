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
#include <unordered_set>
#include <vector>

namespace NQdb {

using namespace NQumir::NAst;

namespace {

using EWindows = TStreamProperty::EWindows;

bool HasColumn(const TOperatorPtr& op, const std::string& column) {
    return std::ranges::contains(op->OutputColumns()->Fields, column, &std::pair<std::string, TTypePtr>::first);
}

// Traces HOP's time column down through filters, plain renames and CTE references to a column of
// a stream scan (wiki Watermarks-plan, stage 6), the time column of its table if the table names
// one; the error says what stops it.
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
            if (!Windowing(side).Unbounded) {
                return std::unexpected(NQumir::TError(name + " comes from a table joined with the stream"));
            }
            return std::unexpected(NQumir::TError(
                "the rows of the stream pass a join before HOP; join the windows of HOP instead"));
        } else if (auto maybeSource = TMaybeOp<TSourceOperator>(op); maybeSource
            && maybeSource.Cast()->GetTable()->IsStream())
        {
            auto source = maybeSource.Cast();
            const auto& table = *source->GetTable();
            for (const auto& tableColumn : source->TableSchema().Columns) {
                if (source->OutputColumnName(tableColumn.Name) != column) {
                    continue;
                }
                // A table that names its time column has its lateness and dedup TTL in its units.
                if (const auto time = table.TimeColumn(); time && *time != tableColumn.Name) {
                    return std::unexpected(NQumir::TError(
                        name + " is not " + *time + ", the time column of " + table.Path()));
                }
                return TEventTime{.Table = &table, .Column = std::string(tableColumn.Name)};
            }
            throw std::logic_error("HOP's time column " + column + " is not a column of its stream");
        } else {
            return std::unexpected(NQumir::TError(name + " comes through " + std::string(op->RelName())));
        }
    }
}

// The property of `op` from those of its inputs. Two inputs other than tables are refused (joins
// here, set operations in the builder), so the first such one decides.
TStreamProperty OwnStream(const TOperatorPtr& op) {
    if (auto ref = TMaybeOp<TCteRef>(op)) {
        return Windowing(ref.Cast()->Def()->Plan);
    }
    if (auto source = TMaybeOp<TSourceOperator>(op)) {
        return {.Unbounded = source.Cast()->GetTable()->IsStream()};
    }
    // A SEMI or ANTI join outputs the rows of one input alone: the windows of HOP over a stream on
    // the other stay behind, and the rows are a stream's, with no event time.
    if (auto maybeJoin = TMaybeOp<TJoinOperator>(op)) {
        auto join = maybeJoin.Cast();
        const auto type = join->JoinType();
        const bool left = type == EJoinType::LeftSemi || type == EJoinType::LeftAnti;
        if (left || type == EJoinType::RightSemi || type == EJoinType::RightAnti) {
            const auto& other = Windowing(left ? join->Right() : join->Left());
            if (Windowing(left ? join->Left() : join->Right()).Plain() && other.Unbounded
                && other.Windows == EWindows::Windowed)
            {
                return {.Unbounded = true};
            }
        }
    }
    const auto inputs = op->Inputs();
    const auto found = std::ranges::find_if(inputs, [](const TOperatorPtr& input) {
        return !Windowing(input).Plain();
    });
    auto property = found == inputs.end() ? TStreamProperty{} : Windowing(*found);
    if (auto hop = TMaybeOp<THopOperator>(op)) {
        property.Windows = EWindows::Windowed;
        if (property.Unbounded) {
            property.EventTime = TraceEventTime(*hop.Cast());
        }
    } else if (TMaybeOp<TAggregateOperator>(op) && property.Windows == EWindows::Windowed) {
        property.Windows = EWindows::Aggregated;
    }
    return property;
}

bool IsStreamWindows(const TStreamProperty& property) {
    return property.Unbounded && property.Windows == EWindows::Aggregated;
}

// A windowed row keeps the $window_start of exactly one HOP, never a NULL one. A
// stream joins only a table without HOP, and the join never waits for it to end.
std::expected<void, NQumir::TError> CheckJoin(
    EJoinType type, const TStreamProperty& left, const TStreamProperty& right)
{
    if (left.Unbounded && right.Unbounded) {
        return std::unexpected(NQumir::TError("a join of two streams is not supported"));
    }
    if (!left.Plain() && !right.Plain()) {
        return std::unexpected(NQumir::TError(left.Unbounded || right.Unbounded
            ? "a join of a stream with HOP over a table is not supported"
            : "HOP on both sides of a join is not supported"));
    }
    const bool padsLeft = type == EJoinType::Right || type == EJoinType::Full;
    const bool padsRight = type == EJoinType::Left || type == EJoinType::Full;
    const auto* padded = padsLeft && !left.Plain() ? &left
        : padsRight && !right.Plain() ? &right
        : nullptr;
    if (padded) {
        return std::unexpected(NQumir::TError(padded->Unbounded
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
        if (!Windowing(input).Plain()) {
            PassWindowStart(input);
        }
    }
}

struct TGrouping {
    TTypeFactory& Types;
    std::unordered_set<const TCteDefinition*> Definitions;
    bool Changed = false;
};

// Post-order, so that the joins below are checked and the inner aggregate of COUNT(DISTINCT)
// groups by the window first.
std::expected<void, NQumir::TError> GroupByWindows(TOperatorPtr& op, TGrouping& grouping) {
    if (auto ref = TMaybeOp<TCteRef>(op)) {
        auto& def = *ref.Cast()->Def();
        if (!grouping.Definitions.insert(&def).second) {
            return {};
        }
        return GroupByWindows(def.Plan, grouping);
    }
    for (auto& input : op->MutableInputs()) {
        if (auto grouped = GroupByWindows(input, grouping); !grouped) {
            return grouped;
        }
    }
    // The windowed aggregate of a stream passes its watermarks on after its windows, and only
    // row-by-row operators pass them on (Watermarks-plan), so only they may read its windows.
    const auto inputs = op->Inputs();
    if (std::ranges::any_of(inputs, [](const TOperatorPtr& input) { return IsStreamWindows(Windowing(input)); })
        && !TMaybeOp<TFilterOperator>(op) && !TMaybeOp<TProjectOperator>(op))
    {
        return std::unexpected(NotSupportedOverStreamWindows(op));
    }
    if (auto join = TMaybeOp<TJoinOperator>(op)) {
        if (auto checked = CheckJoin(join.Cast()->JoinType(), Windowing(inputs[0]), Windowing(inputs[1])); !checked) {
            return checked;
        }
    }
    auto maybeAggregate = TMaybeOp<TAggregateOperator>(op);
    if (!maybeAggregate) {
        return {};
    }
    auto aggregate = maybeAggregate.Cast();
    const auto& input = Windowing(aggregate->Input());
    // Without HOP it never finishes. Checked on the plan, so it covers every route to an aggregate.
    if (input.Unbounded && input.Windows == EWindows::Rows) {
        return std::unexpected(NQumir::TError("an aggregate over a stream is not supported"));
    }
    // Over HOP it closes its windows on watermarks, which come from the event time of a stream column.
    if (input.Unbounded && !input.EventTime) {
        return std::unexpected(NQumir::TError(
            std::string("an aggregate over a stream is not supported: ") + input.EventTime.error().what()));
    }
    // The builder grouped by the window start it saw in the aggregate input.
    if (input.Windows == EWindows::Rows
        || (!aggregate->GroupKeys().empty() && aggregate->GroupKeys().front() == THopOperator::WindowStartColumn))
    {
        return {};
    }
    PassWindowStart(aggregate->Input());
    std::vector<std::string> keys{THopOperator::WindowStartColumn};
    keys.insert(keys.end(), aggregate->GroupKeys().begin(), aggregate->GroupKeys().end());
    // Rebuilt: an aggregate without GROUP BY is global, and it no longer is.
    op = NQumir::MakeIntrusive<TAggregateOperator>(
        grouping.Types, aggregate->Input(), std::move(keys), aggregate->Aggs());
    grouping.Changed = true;
    return {};
}

void Retype(TTypeFactory& types, TOperatorPtr& plan, const NKernel::TAnnotationContext& context) {
    for (const auto& def : CollectCteDefinitions(plan)) {
        AnnotateTypes(types, def->Plan, context);
        def->OutputType = def->Plan->OutputColumns();
    }
    AnnotateTypes(types, plan, context);
}

} // namespace

const TStreamProperty& Windowing(const TOperatorPtr& plan) {
    if (!plan->Stream) {
        plan->Stream = OwnStream(plan);
    }
    return *plan->Stream;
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
    if (Windowing(join.Left()).Unbounded) {
        return EJoinFilterSide::Right;
    }
    if (Windowing(join.Right()).Unbounded) {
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
    if (auto grouped = GroupByWindows(plan, grouping); !grouped) {
        return grouped;
    }
    if (grouping.Changed) {
        Retype(types, plan, context);
    }
    return {};
}

} // namespace NQdb
