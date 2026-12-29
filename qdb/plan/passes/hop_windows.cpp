#include <qdb/plan/passes/hop_windows.h>

#include <qdb/io/table.h>
#include <qdb/plan/ops/aggregate.h>
#include <qdb/plan/ops/cte_ref.h>
#include <qdb/plan/ops/filter.h>
#include <qdb/plan/ops/hop.h>
#include <qdb/plan/ops/join.h>
#include <qdb/plan/ops/limit.h>
#include <qdb/plan/ops/project.h>
#include <qdb/plan/ops/sort.h>
#include <qdb/plan/ops/source.h>
#include <qdb/plan/ops/union.h>
#include <qdb/plan/ops/window.h>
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

// The input of a SEMI, ANTI or mark join that only filters the rows of the other; nullopt for the
// joins that output the rows of both.
std::optional<size_t> FilteringInput(EJoinType type) {
    if (type == EJoinType::RightSemi || type == EJoinType::RightAnti) {
        return 0;
    }
    if (type == EJoinType::LeftSemi || type == EJoinType::LeftAnti || type == EJoinType::LeftMark) {
        return 1;
    }
    return std::nullopt;
}

// The property of `op` from those of its inputs. Two inputs other than tables are refused here,
// so the first such one decides.
TStreamProperty OwnStream(const TOperatorPtr& op) {
    if (auto ref = TMaybeOp<TCteRef>(op)) {
        return Windowing(ref.Cast()->Def()->Plan);
    }
    if (auto source = TMaybeOp<TSourceOperator>(op)) {
        return {.Unbounded = source.Cast()->GetTable()->IsStream()};
    }
    const auto inputs = op->Inputs();
    // The rows of a SEMI or ANTI join are those of its kept input; the walk refuses anything but
    // tables on the other.
    if (auto join = TMaybeOp<TJoinOperator>(op)) {
        if (const auto filtering = FilteringInput(join.Cast()->JoinType())) {
            return Windowing(inputs[1 - *filtering]);
        }
    }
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

// "<construct> over <what the rows of `input` are> is not supported[: <why>]".
NQumir::TError NotSupported(std::string_view construct, const TStreamProperty& input, std::string_view why = {}) {
    const std::string_view over = !input.Unbounded ? "windows of HOP"
        : input.Windows == EWindows::Rows ? "a stream"
        : input.Windows == EWindows::Windowed ? "windows of a stream"
        : "a windowed aggregate of a stream";
    auto text = std::string(construct) + " over " + std::string(over) + " is not supported";
    return NQumir::TError(why.empty() ? text : text + ": " + std::string(why));
}

// A windowed row keeps the $window_start of exactly one HOP, never a NULL one. A stream joins only
// a table without HOP, and the join never waits for it to end: a SEMI or ANTI join stores its
// filtering side whole, and per-window filtering is not there yet (wiki Stream-breakers-plan).
std::expected<void, NQumir::TError> CheckJoin(const TJoinOperator& join) {
    const auto type = join.JoinType();
    const auto& left = Windowing(join.Left());
    const auto& right = Windowing(join.Right());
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
    if (const auto side = FilteringInput(type); side && !Windowing(join.Inputs()[*side]).Plain()) {
        const auto& filtering = Windowing(join.Inputs()[*side]);
        const std::string forms = " on the filtering side of [NOT] IN, [NOT] EXISTS, a SEMI join, INTERSECT or EXCEPT";
        return std::unexpected(NQumir::TError(filtering.Windows == EWindows::Rows
            ? "a stream" + forms + " is not supported: a stream never ends; filter by the windows of HOP over it"
            : "windows of HOP" + forms + " are not supported"));
    }
    // The windowed aggregate of a stream passes its watermarks on after its windows, and only
    // row-by-row operators pass them on (Watermarks-plan), so only they may read its windows.
    if (const auto& stream = left.Plain() ? right : left; stream.Unbounded && stream.Windows == EWindows::Aggregated) {
        return std::unexpected(NQumir::TError("a join with a windowed aggregate of a stream is not supported"));
    }
    return {};
}

// What a breaker, LIMIT, UNION ALL or HOP may read besides tables (wiki Stream-breakers-plan); a
// stage of that plan turns a `false` into `true`. Nothing but filters and projections reads the
// windowed aggregate of a stream yet.
struct TStreamRule {
    std::string_view Op;
    // The SQL forms of the operator, for the refusals.
    std::string_view Name;
    // It must see all of its input, so over the rows of a stream it never answers.
    bool Breaker;
    bool OverStream;
    bool OverStreamWindows;
    bool OverTableWindows;
};

constexpr TStreamRule StreamRules[] = {
    {THopOperator::OpId, "HOP", false, true, false, true},
    {TAggregateOperator::OpId, "an aggregate or DISTINCT", true, false, true, true},
    {TSortOperator::OpId, "ORDER BY", true, false, false, true},
    {TWindowOperator::OpId, "a window function", true, false, false, false},
    {TLimitOperator::OpId, "LIMIT", false, false, false, true},
    {TUnionAllOperator::OpId, "UNION [ALL]", false, false, false, false},
};

// The rule for `op` other than a join, whose inputs passed theirs.
std::expected<void, NQumir::TError> CheckOperator(const TOperatorPtr& op) {
    const auto inputs = op->Inputs();
    const auto found = std::ranges::find_if(inputs, [](const TOperatorPtr& input) {
        return !Windowing(input).Plain();
    });
    // Everything runs over tables, and filters and projections run row by row over anything.
    if (found == inputs.end() || TMaybeOp<TFilterOperator>(op) || TMaybeOp<TProjectOperator>(op)
        || TMaybeOp<TJoinOperator>(op))
    {
        return {};
    }
    const auto rule = std::ranges::find(StreamRules, op->RelName(), &TStreamRule::Op);
    if (rule == std::end(StreamRules)) {
        throw std::logic_error("no stream rule for " + std::string(op->RelName()));
    }
    const auto& input = Windowing(*found);
    const bool rows = input.Windows == EWindows::Rows;
    if (!(rows ? rule->OverStream
        : !input.Unbounded ? rule->OverTableWindows
        : input.Windows == EWindows::Windowed && rule->OverStreamWindows))
    {
        return std::unexpected(NotSupported(
            rule->Name, input, rows && rule->Breaker ? "a stream never ends; use the windows of HOP" : ""));
    }
    auto aggregate = TMaybeOp<TAggregateOperator>(op);
    if (!aggregate || !input.Unbounded) {
        return {};
    }
    // The partial step of grouping sets has no flush on a watermark yet.
    if (!aggregate.Cast()->GroupingSets().empty()) {
        return std::unexpected(NotSupported("GROUPING SETS, ROLLUP or CUBE", input));
    }
    // It closes its windows on watermarks, which come from the event time of a stream column.
    if (!input.EventTime) {
        return std::unexpected(NQumir::TError(
            std::string(rule->Name) + " over a stream is not supported: " + input.EventTime.error().what()));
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

// Post-order, so that the operators below are checked and the inner aggregate of COUNT(DISTINCT)
// groups by the window first.
std::expected<void, NQumir::TError> GroupByWindows(TOperatorPtr& op, TGrouping& grouping) {
    if (auto ref = TMaybeOp<TCteRef>(op)) {
        auto& def = *ref.Cast()->Def();
        if (!grouping.Definitions.insert(&def).second) {
            return {};
        }
        return GroupByWindows(def.Plan, grouping);
    }
    // A SEMI or ANTI join is checked before its inputs, so that it names the stream on its filtering
    // side whatever that side does with it. Other joins come after their inputs, like every operator,
    // so that the ANTI join of NOT IN reports before the join with its list's counts above it.
    auto maybeJoin = TMaybeOp<TJoinOperator>(op);
    const auto* join = maybeJoin ? maybeJoin.Cast().Get() : nullptr;
    const bool joinFirst = join && FilteringInput(join->JoinType()).has_value();
    if (joinFirst) {
        if (auto checked = CheckJoin(*join); !checked) {
            return checked;
        }
    }
    for (auto& input : op->MutableInputs()) {
        if (auto grouped = GroupByWindows(input, grouping); !grouped) {
            return grouped;
        }
    }
    if (join && !joinFirst) {
        if (auto checked = CheckJoin(*join); !checked) {
            return checked;
        }
    }
    if (auto checked = CheckOperator(op); !checked) {
        return checked;
    }
    auto maybeAggregate = TMaybeOp<TAggregateOperator>(op);
    if (!maybeAggregate) {
        return {};
    }
    auto aggregate = maybeAggregate.Cast();
    const auto& input = Windowing(aggregate->Input());
    // The builder grouped by the window start it saw in the aggregate input.
    if (input.Windows == EWindows::Rows
        || (!aggregate->GroupKeys().empty() && aggregate->GroupKeys().front() == THopOperator::WindowStartColumn))
    {
        return {};
    }
    const auto& start = THopOperator::WindowStartColumn;
    auto sets = aggregate->GroupingSets();
    if (!sets.empty()) {
        // The grouping-sets driver reads its input as [keys..., arguments...], which the builder's
        // projection below gives it, so the key goes first there too.
        auto& projections = TMaybeOp<TProjectOperator>(aggregate->Input()).Cast()->MutableProjections();
        projections.insert(projections.begin(),
            {.Name = start, .Expression = NQumir::MakeIntrusive<TIdentExpr>(NQumir::TLocation{}, start)});
        for (auto& set : sets) {
            for (auto& key : set) {
                ++key;
            }
            set.insert(set.begin(), 0);
        }
    }
    PassWindowStart(aggregate->Input());
    std::vector<std::string> keys{start};
    keys.insert(keys.end(), aggregate->GroupKeys().begin(), aggregate->GroupKeys().end());
    // Rebuilt: an aggregate without GROUP BY is global, and it no longer is.
    auto rebuilt = NQumir::MakeIntrusive<TAggregateOperator>(
        grouping.Types, aggregate->Input(), std::move(keys), aggregate->Aggs());
    rebuilt->MutableGroupingSets() = std::move(sets);
    op = std::move(rebuilt);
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
