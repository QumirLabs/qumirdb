#include <qdb/plan/passes/fuse_aggregates.h>

#include <qdb/io/table.h>
#include <qdb/kernel/annotate_type.h>
#include <qdb/kernel/gen.h>
#include <qdb/plan/clone_expr.h>
#include <qdb/plan/internal_names.h>
#include <qdb/plan/ops/aggregate.h>
#include <qdb/plan/ops/filter.h>
#include <qdb/plan/ops/join.h>
#include <qdb/plan/ops/project.h>
#include <qdb/plan/ops/source.h>
#include <qdb/plan/passes/factor_conjuncts.h>
#include <qdb/plan/passes/flatten_conjuncts.h>
#include <qdb/plan/passes/predicate_requirements.h>
#include <qdb/plan/passes/typing.h>
#include <qdb/plan/passes/unbound_vars.h>
#include <qdb/plan/sql_lowering.h>

#include <algorithm>
#include <optional>
#include <ranges>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace NQdb {

using namespace NQumir::NAst;
using namespace NQumir::NAst::NLiterals;

namespace {

using TRenames = std::unordered_map<std::string, TRemapTarget>;
using TAggregatePtr = NQumir::TIntrusivePtr<TAggregateOperator>;

// Fuse of Bruno et al. for several plans (the members) at once: one plan that
// has the rows of every member.
struct TFusion {
    TOperatorPtr Plan;
    // Per member: its columns over the columns of Plan.
    std::vector<TRenames> Columns;
    // Per member: conjuncts over the columns of Plan that select its rows.
    std::vector<std::vector<TExprPtr>> Rows;

    // `expr` of member `i` over the columns of Plan.
    TExprPtr Renamed(size_t i, const TExprPtr& expr) const {
        auto renamed = CloneExpr(expr);
        RemapIdents(renamed, Columns[i]);
        return renamed;
    }
};

// An aggregate whose functions see the rows of one member each. Equal masks,
// arguments and functions are computed once.
class TFusedAggregate {
public:
    TFusedAggregate(TTypeFactory& types, std::vector<std::string> keys)
        : Types_(types)
        , Keys_(std::move(keys))
    {
        for (const auto& key : Keys_) {
            Names_.Reserve(key);
        }
    }

    void AddKey(const std::string& name, TExprPtr value) {
        Args_.push_back({.Name = name, .Expression = std::move(value)});
    }

    // The BOOLEAN column that is true for the rows that `conjuncts` select.
    std::string AddMask(const std::vector<TExprPtr>& conjuncts) {
        return AddColumn(Masks_, "mask", Call({}, "qdb_is_true", {CloneExpr(Combine(conjuncts, "&&"_op))}));
    }

    // The output column of `func` over `arg` for the rows of `mask`, for all rows if it is empty.
    std::string Add(const std::string& func, bool emptyIsZero, const std::string& mask, TExprPtr arg) {
        if (!mask.empty()) {
            // The functions skip the NULL of a row of another member, and `arg` is not computed
            // for it. A sum of counts must stay 0, not NULL, when no row is left: it adds 0.
            arg = NQumir::MakeIntrusive<TIfExpr>(
                NQumir::TLocation{},
                Ident({}, mask),
                arg ? std::move(arg) : I64Literal(Types_, {}, 1),
                emptyIsZero ? I64Literal(Types_, {}, 0) : Call({}, "qdb_sql_null", {}));
        }
        // sum and count of one avg share the column of their argument.
        const auto column = arg ? AddColumn(Args_, "arg", std::move(arg)) : std::string();
        auto [known, added] = Known_.try_emplace(func + (emptyIsZero ? " 0 " : " ") + column);
        if (added) {
            known->second = Names_.Next(func);
            Aggs_.push_back({
                .Name = known->second,
                .Func = func,
                .Arg = column.empty() ? nullptr : Ident({}, column),
                .EmptyIsZero = emptyIsZero});
        }
        return known->second;
    }

    TOperatorPtr Build(TOperatorPtr input, bool global) {
        if (!Masks_.empty()) {
            auto columns = PassThroughProjections(*input->OutputColumns());
            std::ranges::move(Masks_, std::back_inserter(columns));
            input = NQumir::MakeIntrusive<TProjectOperator>(Types_, std::move(input), std::move(columns));
        }
        // count(*) alone reads no column.
        if (!Args_.empty()) {
            input = NQumir::MakeIntrusive<TProjectOperator>(Types_, std::move(input), std::move(Args_));
        }
        return NQumir::MakeIntrusive<TAggregateOperator>(
            Types_, std::move(input), std::move(Keys_), std::move(Aggs_), global);
    }

private:
    std::string AddColumn(std::vector<TProjectionSpec>& columns, const std::string& kind, TExprPtr value) {
        auto [known, added] = Known_.try_emplace(kind + ' ' + ExprKey(value));
        if (added) {
            known->second = Names_.Next(InternalName(kind));
            columns.push_back({.Name = known->second, .Expression = std::move(value)});
        }
        return known->second;
    }

    TTypeFactory& Types_;
    std::vector<std::string> Keys_;
    std::vector<TProjectionSpec> Masks_;
    std::vector<TProjectionSpec> Args_;
    std::vector<TAggregateSpec> Aggs_;
    TFreshNames Names_;
    std::unordered_map<std::string, std::string> Known_; // what it computes -> column
};

class TFuser {
public:
    TFuser(TTypeFactory& types, const NKernel::TAnnotationContext& annotation)
        : Types_(types)
        , Annotation_(annotation)
    {}

    // A filter is not a part of the fused plan: its conjuncts select the rows of
    // its member, and the aggregate above makes the fused filter and the masks.
    std::optional<TFusion> Fuse(std::vector<TOperatorPtr> members) {
        std::vector<std::vector<TExprPtr>> predicates(members.size());
        for (size_t i = 0; i < members.size(); ++i) {
            while (auto filter = TMaybeOp<TFilterOperator>(members[i])) {
                predicates[i].push_back(filter.Cast()->Predicate());
                members[i] = filter.Cast()->Input();
            }
        }
        const auto kind = members.front()->RelName();
        if (std::ranges::any_of(members, [&](const TOperatorPtr& member) { return member->RelName() != kind; })) {
            return std::nullopt;
        }
        auto fusion = kind == TSourceOperator::OpId ? FuseSources(members)
            : kind == TJoinOperator::OpId ? FuseJoins(members)
            : kind == TAggregateOperator::OpId ? FuseAggregates(members)
            : std::nullopt;
        if (!fusion) {
            return std::nullopt;
        }
        for (size_t i = 0; i < members.size(); ++i) {
            for (const auto& predicate : predicates[i] | std::views::reverse) {
                FlattenConjuncts(fusion->Renamed(i, predicate), fusion->Rows[i]);
            }
        }
        return fusion;
    }

private:
    // Reads of one table: the read of the first member under its names.
    std::optional<TFusion> FuseSources(const std::vector<TOperatorPtr>& members) {
        auto first = TMaybeOp<TSourceOperator>(members.front()).Cast();
        TFusion fusion{.Plan = first, .Columns{members.size()}, .Rows{members.size()}};
        for (size_t i = 0; i < members.size(); ++i) {
            auto source = TMaybeOp<TSourceOperator>(members[i]).Cast();
            if (source->GetTable()->IsStream() || source->GetTable()->Path() != first->GetTable()->Path()) {
                return std::nullopt;
            }
            for (const auto& column : source->TableSchema().Columns) {
                fusion.Columns[i][source->OutputColumnName(column.Name)] = {
                    .Name = first->OutputColumnName(column.Name)};
            }
        }
        return fusion;
    }

    // Cross joins of the fused inputs: FlattenInnerJoins has put the conditions of inner
    // joins into the filter above them.
    std::optional<TFusion> FuseJoins(const std::vector<TOperatorPtr>& members) {
        std::vector<TOperatorPtr> lefts;
        std::vector<TOperatorPtr> rights;
        for (const auto& member : members) {
            auto join = TMaybeOp<TJoinOperator>(member).Cast();
            if (join->JoinType() != EJoinType::Inner || !join->Keys().empty() || join->Filter()) {
                return std::nullopt;
            }
            lefts.push_back(join->Left());
            rights.push_back(join->Right());
        }
        auto fusion = Fuse(lefts);
        auto right = fusion ? Fuse(rights) : std::nullopt;
        if (!right) {
            return std::nullopt;
        }
        fusion->Plan = NQumir::MakeIntrusive<TJoinOperator>(
            Types_, fusion->Plan, right->Plan, std::vector<TJoinKey>{}, EJoinType::Inner, nullptr);
        for (size_t i = 0; i < members.size(); ++i) {
            fusion->Columns[i].merge(right->Columns[i]);
            std::ranges::move(right->Rows[i], std::back_inserter(fusion->Rows[i]));
        }
        return fusion;
    }

    // Aggregates by the same keys: one aggregate over the fused input, where each
    // function sees the rows of its member only. A member has a group only if it
    // has a row there, which a count of its rows tells the plan above.
    std::optional<TFusion> FuseAggregates(const std::vector<TOperatorPtr>& members) {
        std::vector<TAggregatePtr> aggregates;
        for (const auto& member : members) {
            const auto& aggregate = aggregates.emplace_back(TMaybeOp<TAggregateOperator>(member).Cast());
            if (!aggregate->GroupingSets().empty() || aggregate->IsGlobal() != aggregates.front()->IsGlobal()
                || aggregate->GroupKeys().size() != aggregates.front()->GroupKeys().size())
            {
                return std::nullopt;
            }
        }
        auto below = FuseInputs(aggregates);
        if (!below) {
            return std::nullopt;
        }

        const auto& keys = aggregates.front()->GroupKeys();
        TFusion fusion{.Columns{members.size()}, .Rows{members.size()}};
        TFusedAggregate fused(Types_, keys);
        for (size_t k = 0; k < keys.size(); ++k) {
            auto value = below->Renamed(0, Ident({}, keys[k]));
            for (size_t i = 0; i < members.size(); ++i) {
                const auto& name = aggregates[i]->GroupKeys()[k];
                if (ExprKey(below->Renamed(i, Ident({}, name))) != ExprKey(value)) {
                    return std::nullopt;
                }
                fusion.Columns[i][name] = {.Name = keys[k]};
            }
            fused.AddKey(keys[k], std::move(value));
        }

        // The fused scan takes the columns of all members from its row groups, so the members
        // must read the same ones: more is work that no member did.
        for (const auto& rows : below->Rows) {
            if (!SameRowGroups(below->Plan, below->Rows.front(), rows)) {
                return std::nullopt;
            }
        }

        auto factored = FactorBranches(std::move(below->Rows));
        const auto& schema = *below->Plan->OutputColumns();
        const auto context = InputContext(Annotation_, below->Plan);
        std::unordered_set<std::string> own;
        for (const auto& conjunct : factored.Rest | std::views::join) {
            // A condition that is not shared goes into an OR. One that can fail is computed there
            // for the rows of other members, where nothing guards it.
            if (!NKernel::IsTotal(NKernel::ExpandKernelPredicate(Types_, conjunct, schema, context).first)) {
                return std::nullopt;
            }
            own.merge(FindUnboundVars(conjunct));
        }
        // A join condition is no key in the OR, and conditions on different tables let rows through
        // the join that no member asks for.
        if (TMaybeOp<TJoinOperator>(below->Plan) && !own.empty() && !SingleRelation(own)) {
            return std::nullopt;
        }

        const bool oneGroup = aggregates.front()->IsGlobal();
        for (size_t i = 0; i < members.size(); ++i) {
            const auto mask = factored.Rest[i].empty() ? std::string() : fused.AddMask(factored.Rest[i]);
            for (const auto& agg : aggregates[i]->Aggs()) {
                auto arg = agg.Arg ? below->Renamed(i, agg.Arg) : nullptr;
                fusion.Columns[i][agg.Name] = {.Name = fused.Add(agg.Func, agg.EmptyIsZero, mask, std::move(arg))};
            }
            if (!oneGroup && !mask.empty()) {
                fusion.Rows[i].push_back(NQumir::MakeIntrusive<TBinaryExpr>(
                    NQumir::TLocation{}, ">"_op, Ident({}, fused.Add("count", false, mask, nullptr)),
                    I64Literal(Types_, {}, 0)));
            }
        }

        // The rows of any member. The OR cannot fail and may guard a shared condition that can, so
        // it goes first.
        auto conjuncts = factored.Common;
        if (auto any = AnyRest(factored)) {
            conjuncts.insert(conjuncts.begin(), std::move(any));
        }
        auto input = below->Plan;
        if (auto filter = Combine(conjuncts, "&&"_op)) {
            input = NQumir::MakeIntrusive<TFilterOperator>(Types_, std::move(input), std::move(filter));
        }
        fusion.Plan = fused.Build(std::move(input), oneGroup);
        AnnotateTypes(Types_, fusion.Plan, Annotation_);
        return fusion;
    }

    // The inputs of `aggregates` without the projections of their keys and arguments, whose
    // expressions become the columns of the members.
    std::optional<TFusion> FuseInputs(const std::vector<TAggregatePtr>& aggregates) {
        std::vector<TOperatorPtr> inputs;
        for (const auto& aggregate : aggregates) {
            auto project = TMaybeOp<TProjectOperator>(aggregate->Input());
            inputs.push_back(project ? project.Cast()->Input() : aggregate->Input());
        }
        auto fusion = Fuse(inputs);
        for (size_t i = 0; fusion && i < aggregates.size(); ++i) {
            auto project = TMaybeOp<TProjectOperator>(aggregates[i]->Input());
            if (!project) {
                continue;
            }
            TRenames columns;
            for (const auto& projection : project.Cast()->Projections()) {
                if (!projection.ColumnAliases.empty()) {
                    return std::nullopt;
                }
                columns[projection.Name] = {.Expr = fusion->Renamed(i, projection.Expression)};
            }
            fusion->Columns[i] = std::move(columns);
        }
        return fusion;
    }

    // Whether the scans of every table of `plan` read the same row groups under `rows` as under `other`.
    bool SameRowGroups(
        const TOperatorPtr& plan, const std::vector<TExprPtr>& rows, const std::vector<TExprPtr>& other)
    {
        if (auto source = TMaybeOp<TSourceOperator>(plan)) {
            return RowGroups(*source.Cast(), rows) == RowGroups(*source.Cast(), other);
        }
        return std::ranges::all_of(plan->Inputs(), [&](const TOperatorPtr& input) {
            return SameRowGroups(input, rows, other);
        });
    }

    // The row groups that a scan of `source` reads under `rows`: those that the predicate
    // AttachRowGroupPredicates makes of the conjuncts over this table keeps.
    const std::vector<size_t>& RowGroups(const TSourceOperator& source, const std::vector<TExprPtr>& rows) {
        const auto& table = *source.GetTable();
        std::string key = table.Path();
        auto predicate = BuildPredicateSuperset(*source.OutputColumns(), {Combine(rows, "&&"_op)});
        if (predicate) {
            // Over the table's own names: members and groups give it other aliases.
            TRenames own;
            for (const auto& column : source.TableSchema().Columns) {
                own[source.OutputColumnName(column.Name)] = {.Name = std::string(column.Name)};
            }
            RemapIdents(predicate, own);
            key += ' ' + ExprKey(predicate);
        }
        auto [known, added] = RowGroups_.try_emplace(std::move(key));
        if (added) {
            for (const auto& group : table.PruneRowGroups(Types_, predicate, "", Annotation_)) {
                known->second.push_back(group.RowGroup);
            }
        }
        return known->second;
    }

    TTypeFactory& Types_;
    const NKernel::TAnnotationContext& Annotation_;
    std::unordered_map<std::string, std::vector<size_t>> RowGroups_; // table and predicate -> what they read
};

// The aggregate of a relation that is one row whatever its input: an aggregate
// of one group, or a projection of it.
TAggregatePtr OneRowAggregate(const TOperatorPtr& op) {
    auto maybeProject = TMaybeOp<TProjectOperator>(op);
    auto maybeAggregate = TMaybeOp<TAggregateOperator>(maybeProject ? maybeProject.Cast()->Input() : op);
    if (!maybeAggregate) {
        return nullptr;
    }
    auto aggregate = maybeAggregate.Cast();
    return aggregate->IsGlobal() && aggregate->GroupingSets().empty() ? aggregate : nullptr;
}

// A join that pairs every row of one input with every row of the other. A left
// join without a condition is one when its right input is exactly one row.
bool IsCrossJoin(const TOperatorPtr& op) {
    auto maybeJoin = TMaybeOp<TJoinOperator>(op);
    if (!maybeJoin) {
        return false;
    }
    auto join = maybeJoin.Cast();
    return join->Keys().empty() && !join->Filter()
        && (join->JoinType() == EJoinType::Inner
            || (join->JoinType() == EJoinType::Left && OneRowAggregate(join->Right())));
}

// The relations that a tree of cross joins multiplies.
void CollectCrossInputs(TOperatorPtr& slot, std::vector<TOperatorPtr*>& inputs) {
    if (!IsCrossJoin(slot)) {
        inputs.push_back(&slot);
        return;
    }
    for (auto& input : slot->MutableInputs()) {
        CollectCrossInputs(input, inputs);
    }
}

// The tree of cross joins without the inputs in `dropped`; null if nothing is left.
// One row times the rows of the other input is that input.
TOperatorPtr DropCrossInputs(TOperatorPtr op, const std::unordered_set<const IOperator*>& dropped) {
    if (dropped.contains(op.Get())) {
        return nullptr;
    }
    if (!IsCrossJoin(op)) {
        return op;
    }
    auto inputs = op->MutableInputs();
    auto left = DropCrossInputs(inputs[0], dropped);
    auto right = DropCrossInputs(inputs[1], dropped);
    if (!left || !right) {
        return left ? left : right;
    }
    inputs[0] = std::move(left);
    inputs[1] = std::move(right);
    return op;
}

// The fused aggregate under the output columns of every member.
TOperatorPtr FusedOutput(TTypeFactory& types, const std::vector<TOperatorPtr>& members, const TFusion& fusion) {
    std::vector<TProjectionSpec> columns;
    for (size_t i = 0; i < members.size(); ++i) {
        auto project = TMaybeOp<TProjectOperator>(members[i]);
        auto outputs = project ? project.Cast()->Projections() : PassThroughProjections(*members[i]->OutputColumns());
        for (auto& output : outputs) {
            output.Expression = fusion.Renamed(i, output.Expression);
            columns.push_back(std::move(output));
        }
    }
    return NQumir::MakeIntrusive<TProjectOperator>(types, fusion.Plan, std::move(columns));
}

bool FuseCrossInputs(TTypeFactory& types, const NKernel::TAnnotationContext& annotation, TOperatorPtr& root) {
    std::vector<TOperatorPtr*> inputs;
    CollectCrossInputs(root, inputs);
    TFuser fuser(types, annotation);

    // Aggregates that fuse with the first of their group, in the order of the firsts.
    std::vector<std::vector<TOperatorPtr*>> groups;
    for (auto* input : inputs) {
        auto aggregate = OneRowAggregate(*input);
        if (!aggregate) {
            continue;
        }
        // The first member stands for its group: reading the same row groups is transitive.
        auto group = std::ranges::find_if(groups, [&](const auto& members) {
            return fuser.Fuse({OneRowAggregate(*members.front()), aggregate}).has_value();
        });
        if (group == groups.end()) {
            group = groups.emplace(groups.end());
        }
        group->push_back(input);
    }

    // The fused row has the columns of every member, so it takes the place of
    // the first and the others leave the joins.
    std::unordered_set<const IOperator*> dropped;
    for (const auto& group : groups) {
        if (group.size() < 2) {
            continue;
        }
        std::vector<TOperatorPtr> members;
        std::vector<TOperatorPtr> aggregates;
        for (auto* input : group) {
            members.push_back(*input);
            aggregates.push_back(OneRowAggregate(*input));
        }
        if (auto fusion = fuser.Fuse(aggregates)) {
            *group.front() = FusedOutput(types, members, *fusion);
            for (const auto& member : members | std::views::drop(1)) {
                dropped.insert(member.Get());
            }
        }
    }
    if (dropped.empty()) {
        return false;
    }
    root = DropCrossInputs(root, dropped);
    return true;
}

} // namespace

bool FuseAggregates(TTypeFactory& types, TOperatorPtr& root, const NKernel::TAnnotationContext& annotation) {
    bool changed = false;
    // The inputs of a cross join first: an aggregate fuses with what its input was fused into.
    if (IsCrossJoin(root)) {
        std::vector<TOperatorPtr*> inputs;
        CollectCrossInputs(root, inputs);
        for (auto* input : inputs) {
            changed |= FuseAggregates(types, *input, annotation);
        }
        if (changed) {
            AnnotateTypes(types, root, annotation);
        }
        return FuseCrossInputs(types, annotation, root) || changed;
    }
    for (auto& input : root->MutableInputs()) {
        changed |= FuseAggregates(types, input, annotation);
    }
    return changed;
}

} // namespace NQdb
