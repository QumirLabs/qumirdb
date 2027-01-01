#include <qdb/plan/pipeline.h>

#include <qdb/plan/passes/column_pruning.h>
#include <qdb/plan/passes/const_eval.h>
#include <qdb/plan/passes/eager_aggregation.h>
#include <qdb/plan/passes/equijoin.h>
#include <qdb/plan/passes/estimate_stats.h>
#include <qdb/plan/passes/flatten_joins.h>
#include <qdb/plan/passes/fuse_aggregates.h>
#include <qdb/plan/passes/join_order.h>
#include <qdb/plan/passes/late_materialization.h>
#include <qdb/plan/passes/qualify_columns.h>
#include <qdb/plan/passes/cte_reuse.h>
#include <qdb/plan/passes/top_sort.h>
#include <qdb/plan/passes/push_limit.h>
#include <qdb/plan/passes/window_top_k.h>
#include <qdb/plan/ops/cte_consumer.h>
#include <qdb/plan/passes/row_group_predicate.h>
#include <qdb/plan/passes/runtime_filters.h>
#include <qdb/plan/passes/self_equality.h>
#include <qdb/plan/passes/simplify_outer_joins.h>
#include <qdb/plan/passes/typing.h>
#include <qdb/plan/plan_print.h>

#include <iostream>
#include <stdexcept>

namespace NQdb {

namespace {

void OptimizeOne(
    NQumir::NAst::TTypeFactory& types,
    TOperatorPtr& plan,
    TPlanPassOptions& options,
    TConstEvaluator& evaluator)
{
    std::ostream* const dump = options.DumpPasses;
    auto stage = [&](const char* name) {
        if (dump) {
            *dump << "\n===== after " << name << " =====\n";
            PrintPlanTree(*dump, plan);
        }
    };
    if (dump) { *dump << "\n===== initial =====\n"; PrintPlanTree(*dump, plan); }

    BindLateMaterializationSources(types, plan);
    AssignSourceAliases(types, plan); stage("AssignSourceAliases");
    QualifyColumns(types, plan); stage("QualifyColumns");
    AnnotateTypes(types, plan, options.Annotation);
    CoerceStringLiterals(types, plan, options.Annotation, evaluator); stage("CoerceStringLiterals");
    if (AlignSetOpBranches(types, plan, /*nullable=*/false)) {
        stage("AlignSetOpBranches");
        AnnotateTypes(types, plan, options.Annotation); // re-annotate: branches took the columns of their unions
    }
    // Before inner-join flattening, so that a join narrowed to INNER joins its
    // inner region, where join ordering, pushdown and runtime filters apply.
    if (SimplifyOuterJoins(types, plan)) {
        stage("SimplifyOuterJoins");
        AnnotateTypes(types, plan, options.Annotation); // re-annotate: narrowed joins null-extend fewer columns
    }
    if (options.EnableCbo) {
        plan = FlattenInnerJoins(types, plan); stage("FlattenInnerJoins");
        AnnotateTypes(types, plan, options.Annotation); // re-annotate: inner-join regions were reassociated
    }
    // Before pushdown and the first EstimateStats: a self-equality left by
    // decorrelation would otherwise be costed as a selective predicate.
    plan = SimplifySelfEquality(plan); stage("SimplifySelfEquality");
    // Before pushdown and join ordering: the filter of a query block still is one
    // node over its joins, so blocks that differ in filters alone are equal trees.
    if (FuseAggregates(types, plan, options.Annotation)) {
        stage("FuseAggregates");
        AnnotateTypes(types, plan, options.Annotation); // re-annotate: fused aggregates replaced cross join inputs
    }
    plan = PushDownPredicates(plan, evaluator); stage("PushDownPredicates");
    AnnotateTypes(types, plan, options.Annotation); // re-annotate: pushdown moved filters onto leaves
    if (options.EnableCbo) {
        // Join widths must describe demanded scan/filter outputs. Unused source
        // payload would otherwise bias the choice before final column pruning.
        ApplyColumnPruning(types, plan); stage("PruneBeforeJoinOrder");
    }
    EstimateStats(plan, evaluator); // leaf cardinalities for cost-based ReorderJoins
    plan = ReorderJoins(
        types, plan,
        evaluator,
        options.EnableCbo,
        options.Diagnostics ? &options.Diagnostics->JoinReorder : nullptr);
    stage("ReorderJoins");
    AnnotateTypes(types, plan, options.Annotation); // re-annotate: reordering rebuilt the join tree
    plan = ExtractEquiJoins(plan, evaluator); stage("ExtractEquiJoins");
    AnnotateTypes(types, plan, options.Annotation); // re-annotate: equi-join extraction adds/removes nodes
    CoerceJoinKeys(types, plan); stage("CoerceJoinKeys");
    AnnotateTypes(types, plan, options.Annotation); // re-annotate: key casts add projections below joins
    plan = PushDownSemiJoins(types, plan, evaluator); stage("PushDownSemiJoins");
    AnnotateTypes(types, plan, options.Annotation); // re-annotate: semi pushdown restructured joins
    plan = PushDownLimits(types, plan);
    AnnotateTypes(types, plan, options.Annotation); // re-annotate: limit moved below strip projections
    plan = ApplyTopSort(types, plan);
    AnnotateTypes(types, plan, options.Annotation); // re-annotate: top-sort replaces limit(sort(...))
    ApplyWindowTopK(plan, evaluator); stage("ApplyWindowTopK");
    if (AlignSetOpBranches(types, plan, /*nullable=*/true)) {
        stage("AlignSetOpBranches");
        AnnotateTypes(types, plan, options.Annotation); // re-annotate: branch columns became nullable
    }
    ApplyColumnPruning(types, plan); stage("ApplyColumnPruning");

    // Pruning removes dead null-extended projections before the anti-join rule
    // checks demand. The narrower join schema needs typing/pruning again.
    if (RewriteOuterJoinAsAnti(types, plan)) {
        stage("RewriteOuterJoinAsAnti");
        AnnotateTypes(types, plan, options.Annotation);
        plan = PushDownSemiJoins(types, plan, evaluator);
        AnnotateTypes(types, plan, options.Annotation);
        ApplyColumnPruning(types, plan);
    }

    EstimateStats(plan, evaluator);
}

template <class TFn>
void ForEachPlan(TOperatorPtr& main, TFn&& fn, bool includeMain = true) {
    for (const auto& def : CollectCteDefinitions(main)) {
        fn(def->Plan, def.get());
    }
    if (includeMain) {
        fn(main, nullptr);
    }
}

} // namespace

void ApplyPlanPasses(NQumir::NAst::TTypeFactory& types, TOperatorPtr& plan, TPlanPassOptions options) {
    TConstEvaluator evaluator(types, options.Annotation); // one per query: see TConstEvaluator
    ForEachPlan(plan, [&](TOperatorPtr& current, TCteDefinition* def) {
        OptimizeOne(types, current, options, evaluator);
        if (def) {
            def->OutputType = current->OutputColumns();
        }
    });
    PushConsumerPredicatesIntoDefinitions(types, plan, options.Annotation, evaluator);
    auto usage = PropagateCteDemands(types, plan);

    // CTE output demand is only known after PropagateCteDemands. Apply the
    // width-sensitive rewrite now so it costs and fetches the pruned schema.
    TLateMaterializationDiagnostics lateDiagnostics;
    int lateDiagnosticsRank = -1;
    ForEachPlan(plan, [&](TOperatorPtr& current, TCteDefinition* def) {
        TLateMaterializationDiagnostics local;
        current = ApplyLateMaterialization(
            types, current, options.LateMaterialization, &local);
        AnnotateTypes(types, current, options.Annotation);

        // Re-annotation restores schema-preserving operators (notably filters)
        // to their full input schema. Re-apply the already-computed demand so
        // predicate-only columns stay out of the output and a newly-added row
        // locator reaches the physical source restriction.
        const TColumnSet* rootDemand = nullptr;
        if (def) {
            auto it = usage.find(def);
            if (it == usage.end()) {
                throw std::logic_error(
                    "cte demand: optimized definition has no usage record");
            }
            rootDemand = &it->second.RequiredOutputs;
        }
        ApplyColumnPruning(types, current, rootDemand, nullptr);
        if (def) {
            def->OutputType = current->OutputColumns();
        }
        EstimateStats(current, evaluator);

        const int rank = local.Applied ? 3
            : local.Considered ? 2
            : !local.Reason.empty() ? 1
            : 0;
        if (rank > lateDiagnosticsRank) {
            lateDiagnostics = std::move(local);
            lateDiagnosticsRank = rank;
        }
    });
    if (options.Diagnostics) {
        options.Diagnostics->LateMaterialization = std::move(lateDiagnostics);
    }
    auto stage = [&](const char* name) {
        if (options.DumpPasses) {
            *options.DumpPasses << "\n===== after " << name << " =====\n";
            PrintPlanTreeWithCtes(*options.DumpPasses, plan);
        }
    };
    auto decisions = ChooseCteReuse(plan, usage, options.EnableRuntimeFilters);
    plan = ApplyCteReuse(types, std::move(plan), decisions);
    stage("ApplyCteReuse");
    // After the reuse decision, which weighs the filters that reach the scans of
    // a copy: a preaggregate would hide the join they save from it.
    auto aggregateEagerly = [&](TOperatorPtr& current) {
        EstimateStats(current, evaluator); // the reuse decision replaced the CTE references
        if (ApplyEagerAggregation(types, current, options.Annotation)) {
            AnnotateTypes(types, current, options.Annotation);
            ApplyColumnPruning(types, current);
            EstimateStats(current, evaluator);
        }
    };
    for (const auto& materialization : CollectMaterializations(plan)) {
        aggregateEagerly(materialization.Materialization->Plan);
    }
    ForEachPlan(plan, [&](TOperatorPtr& current, TCteDefinition*) {
        aggregateEagerly(current);
    });
    stage("ApplyEagerAggregation");
    ForEachPlan(plan, [](TOperatorPtr& current, TCteDefinition*) {
        AttachRowGroupPredicates(current);
    });
    stage("AttachRowGroupPredicates");
    if (options.EnableRuntimeFilters) {
        // Run after restructuring, with one id counter across the query.
        // Shared materialization plans are visited separately.
        uint32_t nextFilterId = 1;
        for (const auto& materialization : CollectMaterializations(plan)) {
            AttachRuntimeFilters(materialization.Materialization->Plan,
                nextFilterId, options.ForceRuntimeFilters);
        }
        ForEachPlan(plan, [&](TOperatorPtr& current, TCteDefinition*) {
            AttachRuntimeFilters(current, nextFilterId, options.ForceRuntimeFilters);
        });
        stage("AttachRuntimeFilters");
    }
    // Last: CTE reuse and runtime filter placement are costed with these projections in place.
    for (const auto& materialization : CollectMaterializations(plan)) {
        DropIdentityProjections(materialization.Materialization->Plan);
    }
    DropIdentityProjections(plan);
    stage("DropIdentityProjections");
}

} // namespace NQdb
