#include <qdb/plan/passes/cte_reuse.h>

#include <qdb/plan/clone_operator.h>
#include <qdb/plan/ops/cte_consumer.h>
#include <qdb/plan/passes/equijoin.h>
#include <qdb/plan/passes/estimate_stats.h>
#include <qdb/plan/passes/predicate_requirements.h>
#include <qdb/plan/passes/runtime_filters.h>
#include <qdb/plan/passes/typing.h>
#include <qdb/plan/ops/filter.h>
#include <qdb/plan/ops/join.h>
#include <qdb/plan/ops/limit.h>
#include <qdb/plan/ops/project.h>
#include <qdb/plan/ops/sort.h>
#include <qdb/plan/ops/source.h>
#include <qdb/plan/ops/window.h>

#include <algorithm>
#include <cassert>
#include <optional>
#include <stdexcept>
#include <unordered_map>
#include <utility>
#include <vector>

namespace NQdb {

using namespace NQumir::NAst;

namespace {

using TMemo = std::unordered_map<TCteDefinition*, TOperatorPtr>;
using TMaterializedMap = std::unordered_map<TCteDefinition*, TCteMaterializationPtr>;

struct TResolveState {
    const TCteReuseDecisions& Decisions;
    TMemo Inlined;
    TMaterializedMap Materialized;
};

TOperatorPtr Resolve(NQumir::NAst::TTypeFactory& types, const TOperatorPtr& op, TResolveState& state);

TOperatorPtr ResolveInline(NQumir::NAst::TTypeFactory& types, const TCteDefinitionPtr& def, TResolveState& state) {
    auto it = state.Inlined.find(def.get());
    if (it == state.Inlined.end()) {
        // Resolve a clone so the canonical definition (its nested TCteRefs) stays
        // intact for the reuse phase.
        it = state.Inlined.emplace(
            def.get(), Resolve(types, CloneOperator(types, def->Plan), state)).first;
    }
    return CloneOperator(types, it->second);
}

// Narrows the spool to the union of columns demanded by all consumers, in the
// producer's own field order.
TOperatorPtr WrapBoundaryProjection(
    NQumir::NAst::TTypeFactory& types,
    TOperatorPtr plan, const std::unordered_set<std::string>& required) {
    auto&& schema = plan->OutputColumns();
    if (!schema) {
        throw std::logic_error(
            "cte boundary projection: producer output is not a struct");
    }
    if (required.empty()) {
        // Rowsets need >=1 physical column; keep the full schema until a
        // row-count carrier exists.
        return plan;
    }

    std::vector<TProjectionSpec> specs;
    std::vector<std::pair<std::string, TTypePtr>> fields;
    for (const auto& [name, type] : schema->Fields) {
        if (!required.contains(name)) {
            continue;
        }
        specs.push_back(TProjectionSpec{
            .Name = name,
            .Expression = NQumir::MakeIntrusive<TIdentExpr>(NQumir::TLocation{}, name),
        });
        fields.emplace_back(name, type);
    }
    // Every demanded column must exist in the producer schema; a mismatch means
    // demand analysis and the producer plan have diverged.
    if (specs.size() != required.size()) {
        throw std::logic_error(
            "cte boundary projection: demanded column missing from producer schema");
    }
    if (specs.size() == schema->Fields.size()) {
        return plan;
    }

    auto project = NQumir::MakeIntrusive<TProjectOperator>(types, std::move(plan), std::move(specs));
    project->Type = types.MakeFunction(
        std::vector<TTypePtr>{project->Input()->OutputColumns()},
        types.MakeStruct(std::move(fields)));
    return project;
}

TOperatorPtr ResolveMaterialized(NQumir::NAst::TTypeFactory& types, const TCteDefinitionPtr& def, TResolveState& state) {
    auto it = state.Materialized.find(def.get());
    TCteMaterializationPtr mat;
    if (it != state.Materialized.end()) {
        mat = it->second;
    } else {
        mat = std::make_shared<TCteMaterialization>();
        state.Materialized.emplace(def.get(), mat);
        mat->Plan = WrapBoundaryProjection(
            types, Resolve(types, CloneOperator(types, def->Plan), state),
            state.Decisions.at(def.get()).RequiredOutputs);
    }
    return NQumir::MakeIntrusive<TCteConsumer>(types, def, mat);
}

TOperatorPtr Resolve(NQumir::NAst::TTypeFactory& types, const TOperatorPtr& op, TResolveState& state) {
    if (!op) {
        return op;
    }
    if (auto maybeRef = TMaybeOp<TCteRef>(op)) {
        auto def = maybeRef.Cast()->Def();
        switch (state.Decisions.at(def.get()).Mode) {
            case ECteReuseMode::Inline:
                return ResolveInline(types, def, state);
            case ECteReuseMode::Materialize:
                return ResolveMaterialized(types, def, state);
        }
        std::unreachable();
    }
    for (auto& input : op->MutableInputs()) {
        input = Resolve(types, input, state);
    }
    return op;
}

} // namespace

namespace {

// Spool traffic cost per byte, in the abstract byte-work units EstimateStats
// uses for Cost. Rough placeholders - they still need calibration against the
// real memory-vs-scan cost ratio.
constexpr double SpoolWriteCostPerByte = 1.0;
constexpr double SpoolReadCostPerByte = 1.0;

// Bytes actually spooled: the boundary projection narrows the producer to the
// demanded columns (or the full schema when demand is empty), so cost the spool
// over RequiredOutputs, not the definition's full output.
double OutputBytes(const TCteDefinition& def, const std::unordered_set<std::string>& required) {
    const TStatsPtr stats = def.Plan ? def.Plan->Stats_ : nullptr;
    const double rows = stats ? static_cast<double>(stats->RowCount) : 0.0;
    const bool keepFullSchema = required.empty();
    double width = 0.0;
    auto&& schema = def.Plan->OutputColumns();
    assert(schema); // a null schema would silently zero the spool cost
    if (schema) {
        for (const auto& [name, type] : schema->Fields) {
            if (keepFullSchema || required.contains(name)) {
                width += EstimateTypeWidth(type);
            }
        }
    }
    return rows * width;
}

struct TFilteredCost {
    double Cost = 0.0;
    double Pass = 1.0; // the share of the operator's output rows left
};

// These costs count bytes. A scan decompresses, decodes and tests a byte that an aggregate
// whose groups fit the cache only adds to a state: up to a few times the work. With more
// groups the aggregate costs more than the scan, and the weight errs towards the spool.
constexpr double ScanWeight = 3.0;

struct TScanCosts {
    const TCteUsageMap& Usage;
    std::unordered_map<const TCteDefinition*, double> Definitions;
};

// The cost of the scans below `op`, those of a definition read once included:
// it is inlined into every copy, while a shared one may be a spool. Each
// definition is walked once.
double ScanCost(const TOperatorPtr& op, TScanCosts& scans) {
    if (auto ref = TMaybeOp<TCteRef>(op)) {
        auto* def = ref.Cast()->Def().get();
        auto it = scans.Definitions.find(def);
        if (it == scans.Definitions.end()) {
            const bool inlined = scans.Usage.at(def).StaticRefCount < 2;
            it = scans.Definitions.emplace(def,
                inlined && def->Plan ? ScanCost(def->Plan, scans) : 0.0).first;
        }
        return it->second;
    }
    if (TMaybeOp<TSourceOperator>(op)) {
        return op->Stats_->Cost;
    }
    double cost = 0.0;
    for (const auto& input : op->Inputs()) {
        cost += ScanCost(input, scans);
    }
    return cost;
}

double WeightedCost(const TOperatorPtr& op, TScanCosts& scans) {
    return op->Stats_->Cost + (ScanWeight - 1.0) * ScanCost(op, scans);
}

// The cost of `op`, scans weighted, when a runtime filter keeps `pass` of the
// rows that leave `targets`: an operator above a target does its own work for
// the rows left. Nullopt when no target is below `op`.
std::optional<TFilteredCost> FilteredCost(const TOperatorPtr& op,
    const std::vector<TOperatorPtr>& targets, double pass, TScanCosts& scans)
{
    if (std::ranges::find(targets, op) != targets.end()) {
        return TFilteredCost{.Cost = WeightedCost(op, scans), .Pass = pass};
    }
    double inputs = 0.0;
    double filteredInputs = 0.0;
    double inputRows = 0.0;
    double filteredRows = 0.0;
    std::vector<TFilteredCost> filtered;
    std::vector<double> rows;
    bool reached = false;
    for (const auto& input : op->Inputs()) {
        rows.push_back(static_cast<double>(input->Stats_->RowCount));
        auto cost = FilteredCost(input, targets, pass, scans);
        reached |= cost.has_value();
        filtered.push_back(cost ? *cost : TFilteredCost{.Cost = WeightedCost(input, scans)});
        inputs += input->Stats_->Cost;
        filteredInputs += filtered.back().Cost;
        inputRows += rows.back();
        filteredRows += filtered.back().Pass * rows.back();
    }
    if (!reached) {
        return std::nullopt;
    }
    if (auto join = TMaybeOp<TJoinOperator>(op)) {
        const double out = std::min(filtered[0].Pass, filtered[1].Pass);
        // Rows that the join's own filter drops at the scan are not saved by this one.
        for (size_t i = 0; i < 2; ++i) {
            const auto& input = op->Inputs()[i];
            const double own = OwnFilterPassFraction(*join.Cast(), input);
            const double scan = ScanWeight * ScanCost(input, scans);
            filtered[i].Cost = scan + own * (filtered[i].Cost - scan);
            rows[i] *= own * filtered[i].Pass;
        }
        return TFilteredCost{
            .Cost = EstimateJoinCost(filtered[0].Cost, filtered[1].Cost, rows[0], rows[1],
                out * static_cast<double>(op->Stats_->RowCount),
                EstimateTypeWidth(op->OutputColumns()),
                JoinKeyWidth(join.Cast()->Left(), join.Cast()->Right(), join.Cast()->Keys())),
            .Pass = out};
    }
    const double share = inputRows > 0.0 ? filteredRows / inputRows : 1.0;
    return TFilteredCost{
        .Cost = filteredInputs + share * std::max(0.0, op->Stats_->Cost - inputs),
        .Pass = share};
}

// A spool must be complete before a consumer's filter applies, so only an
// inlined copy gets the filters of its consumers. The copy keeps the share of
// the definition's weighted cost that its filters leave.
double InlinedCopyCost(const TCteDefinition& def,
    const std::vector<TRuntimeFilterReach>& filters, TScanCosts& scans)
{
    double share = 1.0;
    for (const auto& filter : filters) {
        const auto full = FilteredCost(def.Plan, filter.Targets, /*pass=*/1.0, scans);
        const auto filtered = FilteredCost(def.Plan, filter.Targets, filter.PassFraction, scans);
        if (filtered && full->Cost > 0.0) {
            share = std::min(share, filtered->Cost / full->Cost);
        }
    }
    return share * def.Plan->Stats_->Cost;
}

// Which rows a limit or a skip keeps, or a sort puts first among ties, depends on the order
// its input arrives in, so another run of the operator may give other rows.
bool DependsOnInputOrder(const TOperatorPtr& op) {
    return TMaybeOp<TLimitOperator>(op) || TMaybeOp<TTopSortOperator>(op) || TMaybeOp<TWindowOperator>(op)
        || TMaybeOp<TSkipOperator>(op) || std::ranges::any_of(op->Inputs(), DependsOnInputOrder);
}

// All references to a definition must read the same rows, whatever a second run
// costs. The definitions that its plan reads may be inlined into every copy.
bool MustRunOnce(const TCteDefinition& def) {
    return DependsOnInputOrder(def.Plan)
        || std::ranges::any_of(CollectCteDefinitions(def.Plan),
            [](const auto& nested) { return DependsOnInputOrder(nested->Plan); });
}

// Inline re-executes the definition per reference; materialize runs it once and
// pays spool traffic (one write + one read per consumer). Pick whichever is
// cheaper when both give the same rows. Without a cost estimate keep the safe
// reuse rule (materialize).
//
// StaticRefCount is the *syntactic* reference count, and decisions are made
// independently on pre-reuse costs. Not modeled yet: nested inline multiplicity
// (inlining a parent multiplies how often its dependencies run) and the reverse
// (materializing a dependency lowers a parent's real cost). A later pass can
// compute effective multiplicity and recompute decisions dependency-aware.
ECteReuseMode ChooseMode(const TCteDefinition& def, const TCteUsageInfo& usage,
    const std::vector<double>& copyCosts)
{
    if (usage.StaticRefCount < 2) {
        return ECteReuseMode::Inline;
    }
    const TStatsPtr stats = def.Plan ? def.Plan->Stats_ : nullptr;
    if (!stats || MustRunOnce(def)) {
        return ECteReuseMode::Materialize;
    }
    const double n = static_cast<double>(usage.StaticRefCount);
    const double bytes = OutputBytes(def, usage.RequiredOutputs);
    double inlineCost = 0.0;
    for (size_t i = 0; i < usage.StaticRefCount; ++i) {
        inlineCost += i < copyCosts.size() ? copyCosts[i] : stats->Cost;
    }
    const double materializeCost = stats->Cost
        + bytes * (SpoolWriteCostPerByte + n * SpoolReadCostPerByte);
    return materializeCost < inlineCost
        ? ECteReuseMode::Materialize
        : ECteReuseMode::Inline;
}

} // namespace

namespace {

// The plan slots that hold the references to `def`: each holds the filter
// directly above a reference or, when there is none, the reference itself.
void CollectReferenceSlots(
    TOperatorPtr& op, const TCteDefinition& def, std::vector<TOperatorPtr*>& out)
{
    if (!op) {
        return;
    }
    if (auto maybeFilter = TMaybeOp<TFilterOperator>(op)) {
        auto maybeRef = TMaybeOp<TCteRef>(maybeFilter.Cast()->Input());
        if (maybeRef && maybeRef.Cast()->Def().get() == &def) {
            out.push_back(&op);
            return;
        }
    }
    if (auto maybeRef = TMaybeOp<TCteRef>(op)) {
        if (maybeRef.Cast()->Def().get() == &def) {
            out.push_back(&op);
        }
        return;
    }
    for (auto& input : op->MutableInputs()) {
        CollectReferenceSlots(input, def, out);
    }
}

// The predicate the definition can apply for its consumers. The only consumer
// owns the definition's rows, so its filter moves into the definition whole.
// Several consumers share the rows: the definition gets the superset of their
// filters, and each consumer keeps its own. A reference without a filter needs
// every row, so nothing is pushed then.
TExprPtr TakePushablePredicate(
    const TCteDefinition& def, const std::vector<TOperatorPtr*>& slots)
{
    if (slots.size() == 1) {
        auto maybeFilter = TMaybeOp<TFilterOperator>(*slots.front());
        if (!maybeFilter) {
            return nullptr;
        }
        auto filter = maybeFilter.Cast();
        *slots.front() = filter->Input();
        return filter->Predicate();
    }
    auto* schema = static_cast<const TStructType*>(def.OutputType);
    if (!schema) {
        return nullptr;
    }
    std::vector<TExprPtr> predicates;
    for (auto* slot : slots) {
        auto maybeFilter = TMaybeOp<TFilterOperator>(*slot);
        predicates.push_back(maybeFilter ? maybeFilter.Cast()->Predicate() : nullptr);
    }
    return BuildPredicateSuperset(*schema, predicates);
}

} // namespace

void PushConsumerPredicatesIntoDefinitions(
    NQumir::NAst::TTypeFactory& types,
    TOperatorPtr& main,
    const NKernel::TAnnotationContext& context,
    TConstEvaluator& evaluator)
{
    auto defs = CollectCteDefinitions(main); // dependency-first
    // Consumers first: a predicate pushed into a definition can reach the
    // references in its plan and go on into the definitions they read.
    for (auto it = defs.rbegin(); it != defs.rend(); ++it) {
        auto& def = **it;
        std::vector<TOperatorPtr*> slots;
        CollectReferenceSlots(main, def, slots);
        for (const auto& other : defs) {
            CollectReferenceSlots(other->Plan, def, slots);
        }
        auto pushable = TakePushablePredicate(def, slots);
        if (!pushable) {
            continue;
        }
        def.Plan = PushDownPredicates(
            NQumir::MakeIntrusive<TFilterOperator>(types, def.Plan, std::move(pushable)), evaluator);
        AnnotateTypes(types, def.Plan, context);
        EstimateStats(def.Plan, evaluator);
    }
}

TCteReuseDecisions ChooseCteReuse(
    const TOperatorPtr& main, const TCteUsageMap& usage, bool runtimeFilters)
{
    std::unordered_map<TCteDefinition*, std::vector<double>> copyCosts;
    TScanCosts scans{.Usage = usage};
    if (runtimeFilters) {
        auto filters = InlinedReferenceRuntimeFilters(main);
        for (const auto& def : CollectCteDefinitions(main)) {
            filters.merge(InlinedReferenceRuntimeFilters(def->Plan));
        }
        for (const auto& [ref, reaches] : filters) {
            const auto& def = ref->Def();
            if (def->Plan && def->Plan->Stats_) {
                copyCosts[def.get()].push_back(InlinedCopyCost(*def, reaches, scans));
            }
        }
    }
    TCteReuseDecisions decisions;
    for (const auto& [def, info] : usage) {
        if (info.StaticRefCount == 0) {
            throw std::logic_error("cte reuse: definition recorded with no references");
        }
        decisions.emplace(def, TCteReuseDecision{
            .Mode = ChooseMode(*def, info, copyCosts[def]),
            .RequiredOutputs = info.RequiredOutputs,
        });
    }
    return decisions;
}

TOperatorPtr ApplyCteReuse(NQumir::NAst::TTypeFactory& types, TOperatorPtr plan, const TCteReuseDecisions& decisions) {
    TResolveState state{.Decisions = decisions};
    auto resolved = Resolve(types, std::move(plan), state);
    AssignMaterializationRefCounts(resolved);
    return resolved;
}

} // namespace NQdb
