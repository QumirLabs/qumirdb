#include <qdb/plan/passes/eager_aggregation.h>

#include <qdb/kernel/gen.h>
#include <qdb/plan/clone_expr.h>
#include <qdb/plan/internal_names.h>
#include <qdb/plan/ops/aggregate.h>
#include <qdb/plan/ops/filter.h>
#include <qdb/plan/ops/join.h>
#include <qdb/plan/ops/project.h>
#include <qdb/plan/passes/estimate_stats.h>
#include <qdb/plan/passes/hop_windows.h>
#include <qdb/plan/passes/unbound_vars.h>
#include <qdb/plan/sql_lowering.h>
#include <qdb/plan/types/nullable.h>

#include <qumir/parser/core/printer.h>

#include <algorithm>
#include <optional>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace NQdb {

using namespace NQumir::NAst;

namespace {

// The rows per group a preaggregate must promise, as the partial phase of an
// aggregate asks of itself (TAggregateSettings::PartialMinReductionFactor).
constexpr double MinReduction = 8.0;

// What the plan above a point reads from the rows of that point.
struct TDemand {
    // The arguments of the aggregate over the point's columns; null for count(*).
    std::vector<TExprPtr> Args;
    // The columns anything else reads: group keys, join keys, predicates.
    std::unordered_set<std::string> Columns;
    // A LEFT or RIGHT join above pads the point's columns with NULLs.
    bool NullExtended = false;
};

// An operator between the aggregate and its preaggregate, which reads the
// preaggregated rows from Input; Demand is on the rows of Op.
struct TStep {
    TOperatorPtr Op;
    size_t Input = 0;
    TDemand Demand;
};

// A preaggregate of the rows of Input, which reach the aggregate through Path.
struct TPlacement {
    std::vector<TStep> Path; // from the aggregate down
    TOperatorPtr Input;
    TDemand Demand;
    double Saving = 0.0;
};

bool ReadsOnly(const TExprPtr& expr, const TStructType* columns) {
    return std::ranges::all_of(FindUnboundVars(expr), [&](const std::string& name) {
        return FieldType(columns, name) != nullptr;
    });
}

// The demand on the input of a projection: the arguments and the demanded
// columns in terms of its input. Nullopt for a struct projection, whose columns
// are not expressions of their own, and for an argument that would grow.
std::optional<TDemand> DemandBelow(const TProjectOperator& project, const TDemand& demand) {
    std::unordered_map<std::string, TRemapTarget> definitions;
    for (const auto& projection : project.Projections()) {
        if (!projection.ColumnAliases.empty()) {
            return std::nullopt;
        }
        definitions.try_emplace(projection.Name, TRemapTarget{.Expr = projection.Expression});
    }
    TDemand below{.NullExtended = demand.NullExtended};
    for (const auto& column : demand.Columns) {
        below.Columns.merge(FindUnboundVars(definitions.at(column).Expr));
    }
    // An expression put in place of each of its reads doubles the argument at
    // every projection it passes, so the second read of one ends the descent.
    for (const auto& arg : demand.Args) {
        std::unordered_set<std::string> read;
        for (const auto& ident : FindUnboundIdents(arg)) {
            if (!read.insert(ident->Name).second
                && !definitions.at(ident->Name).Expr->Children().empty()) {
                return std::nullopt;
            }
        }
    }
    for (const auto& arg : demand.Args) {
        below.Args.push_back(arg ? CloneExpr(arg) : nullptr);
        if (arg) {
            RemapIdents(below.Args.back(), definitions);
        }
    }
    return below;
}

TDemand DemandBelow(const TFilterOperator& filter, TDemand demand) {
    demand.Columns.merge(FindUnboundVars(filter.Predicate()));
    return demand;
}

// The demand on input `side` of a join, or nullopt when its rows cannot be
// preaggregated: the output must hold each row of the input as often as the row
// matches, which only depends on the columns the join reads. Semi and anti
// joins are left alone: the groups of an aggregate above one are not estimated,
// so the cost rule has nothing to compare with. So are FULL and mark joins.
std::optional<TDemand> DemandBelow(const TJoinOperator& join, size_t side, const TDemand& demand) {
    const auto type = join.JoinType();
    if (type != EJoinType::Inner && type != EJoinType::Left && type != EJoinType::Right) {
        return std::nullopt;
    }
    const bool padded = type == (side == 0 ? EJoinType::Right : EJoinType::Left);
    const auto* columns = join.Inputs()[side]->OutputColumns();
    for (const auto& arg : demand.Args) {
        // A row padded with NULLs has no group below the join. Its state is NULL,
        // which is right only for an argument that is NULL there too: a column of
        // this input, not count(*) and not an expression computed above the join.
        if (padded && !(arg && TMaybeNode<TIdentExpr>(arg))) {
            return std::nullopt;
        }
        if (arg && !ReadsOnly(arg, columns)) {
            return std::nullopt;
        }
    }
    return TDemand{
        .Args = demand.Args,
        .Columns = join.RequiredColumnsForChild(side, demand.Columns),
        .NullExtended = demand.NullExtended || padded};
}

// The demanded columns of `input`, the keys of its preaggregate, in its order.
std::vector<std::string> PreaggregateKeys(const TOperatorPtr& input, const TDemand& demand) {
    std::vector<std::string> keys;
    for (const auto& [name, _] : input->OutputColumns()->Fields) {
        if (demand.Columns.contains(name)) {
            keys.push_back(name);
        }
    }
    return keys;
}

// Whether a preaggregate of `input` gives the answer of the plan. It needs a key:
// without one it is a global aggregate, which has a row over an empty input. A
// group holds one value of a key, so the key must not be a float: 0 and -0 are
// one group, and a join key or an expression above tells them apart. It also
// computes the arguments for rows that a join or a filter above drops, so an
// argument that is not a plain column must not be able to fail.
bool CanPreaggregate(
    TTypeFactory& types,
    const NKernel::TAnnotationContext& annotation,
    const TOperatorPtr& input,
    const TDemand& demand)
{
    const auto keys = PreaggregateKeys(input, demand);
    if (keys.empty() || std::ranges::any_of(keys, [&](const std::string& key) {
        return TMaybeType<TFloatType>(UnwrapNullableType(FieldType(input->OutputColumns(), key)));
    })) {
        return false;
    }
    return std::ranges::all_of(demand.Args, [&](const TExprPtr& arg) {
        return !arg || TMaybeNode<TIdentExpr>(arg) || NKernel::IsTotal(
            NKernel::ExpandKernelExpr(types, arg, *input->OutputColumns(), annotation).first);
    });
}

// The rows the operators of `path` and the aggregate above them no longer read
// when `input` is aggregated by its demanded columns first, less the rows the
// preaggregate and the projection of its arguments read; 0 when the estimates
// do not promise MinReduction or the preaggregate has more groups than the
// aggregate above. A lookup costs the more the larger its table is (Manegold,
// Boncz and Kersten, VLDB 2002), so a preaggregate with a larger table than the
// aggregate's own is refused. With one no larger the path between them is taken
// for the saving, though a table per scan lane can still cost more than one.
double EstimateSaving(
    const std::vector<TStep>& path,
    const TOperatorPtr& input,
    const TDemand& demand,
    uint64_t aggregateGroups)
{
    if (!input->Stats_) {
        return 0.0;
    }
    double read = static_cast<double>(input->Stats_->RowCount);
    const double rows = read;
    for (const auto& step : path) {
        if (!step.Op->Stats_) {
            return 0.0;
        }
        read += static_cast<double>(step.Op->Stats_->RowCount);
    }
    const auto groups = EstimateGroups(input, PreaggregateKeys(input, demand));
    // A guessed NDV is no evidence of a reduction. Row counts are estimates
    // rounded down to whole rows, so a difference of one row is rounding.
    if (groups.Known != groups.Guessed || rows < MinReduction * groups.Known
        || static_cast<uint64_t>(groups.Known) > aggregateGroups + 1) {
        return 0.0;
    }
    const bool computes = std::ranges::any_of(demand.Args, [](const TExprPtr& arg) {
        return arg && !TMaybeNode<TIdentExpr>(arg);
    });
    return (1.0 - groups.Known / rows) * read - (computes ? 2.0 : 1.0) * rows;
}

// Finds the points below an aggregate where a preaggregate is correct and pays:
// the inputs that projections, filters and joins hand on to the aggregate.
class TPlacementSearch {
public:
    TPlacementSearch(TTypeFactory& types, const NKernel::TAnnotationContext& annotation, uint64_t aggregateGroups)
        : Types_(types)
        , Annotation_(annotation)
        , AggregateGroups_(aggregateGroups)
    {}

    // `belowJoin`: a join is on the path, so the preaggregate has rows to save.
    void Visit(const TOperatorPtr& op, const TDemand& demand, bool belowJoin) {
        if (belowJoin && CanPreaggregate(Types_, Annotation_, op, demand)) {
            const double saving = EstimateSaving(Path_, op, demand, AggregateGroups_);
            if (saving > 0.0) {
                Placements_.push_back({.Path = Path_, .Input = op, .Demand = demand, .Saving = saving});
            }
        }
        if (auto project = TMaybeOp<TProjectOperator>(op)) {
            Descend(op, 0, demand, DemandBelow(*project.Cast(), demand), belowJoin);
        } else if (auto filter = TMaybeOp<TFilterOperator>(op)) {
            Descend(op, 0, demand, DemandBelow(*filter.Cast(), demand), belowJoin);
        } else if (auto join = TMaybeOp<TJoinOperator>(op)) {
            Descend(op, 0, demand, DemandBelow(*join.Cast(), 0, demand), true);
            Descend(op, 1, demand, DemandBelow(*join.Cast(), 1, demand), true);
        }
    }

    std::vector<TPlacement>& Placements() {
        return Placements_;
    }

private:
    void Descend(
        const TOperatorPtr& op,
        size_t input,
        const TDemand& demand,
        const std::optional<TDemand>& below,
        bool belowJoin)
    {
        if (!below) {
            return;
        }
        Path_.push_back({.Op = op, .Input = input, .Demand = demand});
        Visit(op->Inputs()[input], *below, belowJoin);
        Path_.pop_back();
    }

    TTypeFactory& Types_;
    const NKernel::TAnnotationContext& Annotation_;
    uint64_t AggregateGroups_;
    std::vector<TStep> Path_;
    std::vector<TPlacement> Placements_;
};

// Puts the preaggregate of `placement` into the plan of `aggregate` and makes
// the aggregate merge its states. Returns the root of the rewritten plan.
TOperatorPtr Preaggregate(
    TTypeFactory& types,
    const NQumir::TIntrusivePtr<TAggregateOperator>& aggregate,
    const TPlacement& placement)
{
    const auto keys = PreaggregateKeys(placement.Input, placement.Demand);
    // The input of the preaggregate when an argument is computed: the keys, then
    // the arguments, equal ones once.
    std::vector<TProjectionSpec> columns;
    std::unordered_set<std::string> passed;
    std::unordered_map<std::string, std::string> computed; // printed argument -> column
    for (const auto& key : keys) {
        passed.insert(key);
        columns.push_back({.Name = key, .Expression = Ident({}, key)});
    }
    // No other column on the path has the name of a state: the states of
    // another preaggregate end at its aggregate.
    std::vector<TAggregateSpec> states;
    std::vector<TAggregateSpec> merges;
    std::vector<std::string> stateNames;
    bool restoreCount = false;
    for (size_t i = 0; i < aggregate->Aggs().size(); ++i) {
        const auto& agg = aggregate->Aggs()[i];
        auto arg = placement.Demand.Args[i];
        if (auto ident = TMaybeNode<TIdentExpr>(arg)) {
            if (passed.insert(ident.Cast()->Name).second) {
                columns.push_back({.Name = ident.Cast()->Name, .Expression = Ident({}, ident.Cast()->Name)});
            }
        } else if (arg) {
            auto [it, inserted] = computed.try_emplace(
                NCore::PrintAst(arg), InternalName("preagg_arg_" + std::to_string(computed.size())));
            if (inserted) {
                columns.push_back({.Name = it->second, .Expression = arg});
            }
            arg = Ident({}, it->second);
        }
        const auto state = InternalName("preagg_" + std::to_string(i));
        // SUM of sums and of counts, MIN of minima, MAX of maxima. SUM wraps on
        // overflow, so the sum of a part cannot fail where the whole sum does not.
        const bool count = agg.Func == "count";
        states.push_back({.Name = state, .Func = agg.Func, .Arg = std::move(arg)});
        merges.push_back({
            .Name = agg.Name,
            .Func = count ? "sum" : agg.Func,
            .Arg = Ident({}, state),
            .EmptyIsZero = count || agg.EmptyIsZero});
        stateNames.push_back(state);
        restoreCount |= count && placement.Demand.NullExtended;
    }
    TOperatorPtr input = placement.Input;
    if (!computed.empty()) {
        input = NQumir::MakeIntrusive<TProjectOperator>(types, std::move(input), std::move(columns));
    }
    const auto& last = placement.Path.back();
    last.Op->MutableInputs()[last.Input] = NQumir::MakeIntrusive<TAggregateOperator>(
        types, std::move(input), keys, std::move(states));

    // A projection on the path keeps what the plan above still reads and passes
    // the states; the arguments it computed are computed below now.
    for (const auto& step : placement.Path) {
        auto project = TMaybeOp<TProjectOperator>(step.Op);
        if (!project) {
            continue;
        }
        auto& projections = project.Cast()->MutableProjections();
        std::erase_if(projections, [&](const TProjectionSpec& projection) {
            return !step.Demand.Columns.contains(projection.Name);
        });
        for (const auto& state : stateNames) {
            projections.push_back({.Name = state, .Expression = Ident({}, state)});
        }
    }
    aggregate->MutableAggs() = std::move(merges);
    if (!restoreCount) {
        return aggregate;
    }

    // The states of rows padded by an outer join are NULL. SUM skips them, and
    // is NULL for a group of padded rows only, whose COUNT is 0.
    auto outputs = PassThroughProjections(*aggregate->OutputColumns());
    const size_t firstAgg = outputs.size() - aggregate->Aggs().size();
    for (size_t i = 0; i < aggregate->Aggs().size(); ++i) {
        if (!aggregate->Aggs()[i].EmptyIsZero) {
            continue;
        }
        auto& output = outputs[firstAgg + i];
        output.Expression = NQumir::MakeIntrusive<TCallExpr>(
            NQumir::TLocation{}, Ident({}, "coalesce"),
            std::vector<TExprPtr>{output.Expression,
                NQumir::MakeIntrusive<TNumberExpr>(NQumir::TLocation{}, int64_t{0}, types)});
    }
    auto result = NQumir::MakeIntrusive<TProjectOperator>(types, aggregate, std::move(outputs));
    result->AtMostOneRow = aggregate->AtMostOneRow;
    return result;
}

// The groups of the largest table the aggregate keeps: one per grouping set.
uint64_t LargestGrouping(const TAggregateOperator& aggregate) {
    const auto groups = [&](const std::vector<std::string>& keys) {
        return static_cast<uint64_t>(EstimateGroups(aggregate.Input(), keys).Known);
    };
    if (aggregate.GroupingSets().empty()) {
        return groups(aggregate.GroupKeys());
    }
    uint64_t largest = 0;
    for (const auto& set : aggregate.GroupingSets()) {
        std::vector<std::string> keys;
        for (const size_t index : set) {
            keys.push_back(aggregate.GroupKeys()[index]);
        }
        largest = std::max(largest, groups(keys));
    }
    return largest;
}

} // namespace

bool ApplyEagerAggregation(
    TTypeFactory& types,
    TOperatorPtr& root,
    const NKernel::TAnnotationContext& annotation)
{
    bool changed = false;
    for (auto& input : root->MutableInputs()) {
        changed |= ApplyEagerAggregation(types, input, annotation);
    }
    auto maybeAggregate = TMaybeOp<TAggregateOperator>(root);
    if (!maybeAggregate) {
        return changed;
    }
    auto aggregate = maybeAggregate.Cast();
    // The aggregate of a stream or of HOP windows closes its groups by
    // watermarks, which a preaggregate would have to take from it.
    if (Windowing(aggregate->Input()) != EWindowing::None) {
        return changed;
    }
    TDemand demand;
    for (const auto& agg : aggregate->Aggs()) {
        demand.Args.push_back(agg.Arg);
    }
    demand.Columns.insert(aggregate->GroupKeys().begin(), aggregate->GroupKeys().end());
    TPlacementSearch search(types, annotation, LargestGrouping(*aggregate));
    search.Visit(aggregate->Input(), demand, false);
    if (search.Placements().empty()) {
        return changed;
    }
    root = Preaggregate(types, aggregate, *std::ranges::max_element(search.Placements(), {}, &TPlacement::Saving));
    return true;
}

} // namespace NQdb
