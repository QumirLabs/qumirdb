#include <gtest/gtest.h>
#include "mock_source.h"
#include "test_types.h"
#include "sql_plan.h"

#include <qdb/plan/build.h>
#include <qdb/plan/ops/aggregate.h>
#include <qdb/plan/ops/cte_ref.h>
#include <qdb/plan/ops/cte_consumer.h>
#include <qdb/plan/ops/filter.h>
#include <qdb/plan/ops/source.h>
#include <qdb/plan/passes/column_pruning.h>
#include <qdb/plan/passes/cte_reuse.h>
#include <qdb/plan/passes/qualify_columns.h>
#include <qdb/plan/passes/typing.h>
#include <qdb/plan/pipeline.h>
#include <qdb/plan/plan_print.h>
#include <qdb/lang/sql/parser.h>

#include <qumir/parser/core/printer.h>

#include <chrono>
#include <expected>
#include <map>
#include <memory>
#include <set>
#include <sstream>
#include <string>
#include <string_view>

using namespace NQdb;

namespace {

void Annotate(const TOperatorPtr& plan) {
    AssignSourceAliases(TestTypes(), plan);
    QualifyColumns(TestTypes(), plan);
    AnnotateTypes(TestTypes(), plan, TestAnnotation());
}

// Builds and annotates main + every definition, then propagates demand (as the
// pipeline does up to the reuse decision).
TCteUsageMap Analyze(const TOperatorPtr& plan) {
    for (const auto& def : CollectCteDefinitions(plan)) {
        Annotate(def->Plan);
    }
    Annotate(plan);
    return PropagateCteDemands(TestTypes(), plan);
}

std::multiset<size_t> RefCounts(const TCteUsageMap& usage) {
    std::multiset<size_t> counts;
    for (const auto& [_, info] : usage) {
        counts.insert(info.StaticRefCount);
    }
    return counts;
}

void CollectConsumers(
    const TOperatorPtr& op, std::vector<NQumir::TIntrusivePtr<TCteConsumer>>& out) {
    if (!op) {
        return;
    }
    if (auto consumer = TMaybeOp<TCteConsumer>(op)) {
        out.push_back(consumer.Cast());
        return;
    }
    for (const auto& child : op->Inputs()) {
        CollectConsumers(child, out);
    }
}

std::vector<NQumir::TIntrusivePtr<TCteConsumer>> FindConsumers(const TOperatorPtr& op) {
    std::vector<NQumir::TIntrusivePtr<TCteConsumer>> out;
    CollectConsumers(op, out);
    return out;
}

TOperatorPtr FindSource(const TOperatorPtr& op) {
    if (!op) {
        return nullptr;
    }
    if (TMaybeOp<TSourceOperator>(op)) {
        return op;
    }
    for (const auto& child : op->Inputs()) {
        if (auto found = FindSource(child)) {
            return found;
        }
    }
    return nullptr;
}

NQumir::TIntrusivePtr<TFilterOperator> FindFilter(const TOperatorPtr& op) {
    if (!op) {
        return nullptr;
    }
    if (auto filter = TMaybeOp<TFilterOperator>(op)) {
        return filter.Cast();
    }
    for (const auto& child : op->Inputs()) {
        if (auto found = FindFilter(child)) {
            return found;
        }
    }
    return nullptr;
}

TOperatorPtr FindAggregate(const TOperatorPtr& op) {
    if (!op) {
        return nullptr;
    }
    if (TMaybeOp<TAggregateOperator>(op)) {
        return op;
    }
    for (const auto& child : op->Inputs()) {
        if (auto found = FindAggregate(child)) {
            return found;
        }
    }
    return nullptr;
}

std::vector<std::string> FieldNames(const TOperatorPtr& op) {
    std::vector<std::string> names;
    auto* schema = static_cast<const NQumir::NAst::TStructType*>(op->OutputColumns());
    if (schema) {
        for (const auto& [name, _] : schema->Fields) {
            names.push_back(name);
        }
    }
    return names;
}

size_t FilteredSources(const TOperatorPtr& op) {
    size_t count = TMaybeOp<TSourceOperator>(op) && !op->RuntimeFilterUses.empty() ? 1 : 0;
    for (const auto& child : op->Inputs()) {
        count += FilteredSources(child);
    }
    return count;
}

bool ContainsCteRef(const TOperatorPtr& op) {
    if (!op) {
        return false;
    }
    if (TMaybeOp<TCteRef>(op)) {
        return true;
    }
    for (const auto& child : op->Inputs()) {
        if (ContainsCteRef(child)) {
            return true;
        }
    }
    return false;
}

} // namespace

TEST(CteReuse, RefcountDecidesMode) {
    auto single = std::make_shared<TCteDefinition>();
    auto shared = std::make_shared<TCteDefinition>();

    TCteUsageMap usage;
    usage[single.get()].StaticRefCount = 1;
    usage[shared.get()].StaticRefCount = 3;

    auto decisions = ChooseCteReuse(nullptr, usage, false);
    EXPECT_EQ(decisions.at(single.get()).Mode, ECteReuseMode::Inline);
    EXPECT_EQ(decisions.at(shared.get()).Mode, ECteReuseMode::Materialize);
}

TEST(CteReuse, SingleReferenceInlines) {
    NQdb::TMockSource t({"a"});
    std::map<std::string, ITable*> tables = {{"t", &t}};

    auto usage = Analyze(BuildSqlPlan("WITH x AS (SELECT a FROM t) SELECT a FROM x", tables));
    EXPECT_EQ(RefCounts(usage), (std::multiset<size_t>{1}));
}

TEST(CteReuse, TwoReferencesMaterialize) {
    NQdb::TMockSource t({"a"});
    std::map<std::string, ITable*> tables = {{"t", &t}};

    auto usage = Analyze(BuildSqlPlan(
        "WITH x AS (SELECT a FROM t) SELECT p.a FROM x p JOIN x q ON p.a = q.a", tables));
    EXPECT_EQ(RefCounts(usage), (std::multiset<size_t>{2}));
}

// Multiplicity through inline/materialized parents is not modeled yet: b is
// referenced twice, a once (inside b), regardless of b's own reuse.
TEST(CteReuse, NestedRefcountsAreSyntactic) {
    NQdb::TMockSource t({"a"});
    std::map<std::string, ITable*> tables = {{"t", &t}};

    auto usage = Analyze(BuildSqlPlan(
        "WITH a AS (SELECT a FROM t), b AS (SELECT a FROM a) "
        "SELECT p.a FROM b p JOIN b q ON p.a = q.a", tables));
    EXPECT_EQ(RefCounts(usage), (std::multiset<size_t>{1, 2}));
}

TEST(CteReuse, ApplyRemovesEveryCteRef) {
    NQdb::TMockSource t({"a"});
    std::map<std::string, ITable*> tables = {{"t", &t}};

    auto plan = BuildSqlPlan(
        "WITH x AS (SELECT a FROM t) SELECT p.a FROM x p JOIN x q ON p.a = q.a", tables);
    auto usage = Analyze(plan);
    auto decisions = ChooseCteReuse(plan, usage, true);
    auto resolved = ApplyCteReuse(TestTypes(), std::move(plan), decisions);
    EXPECT_FALSE(ContainsCteRef(resolved));
}

// Relational-output pruning narrows the reference wrappers to the demanded column,
// so both references share one materialization whose spool (and source scan) drops
// the unused b, keeping only a.
TEST(CteReuse, MaterializeNarrowsSpoolAndSourceToDemand) {
    NQdb::TMockSource t({"a", "b"});
    std::map<std::string, ITable*> tables = {{"t", &t}};

    auto plan = BuildSqlPlan(
        "WITH x AS (SELECT a, b FROM t) SELECT p.a FROM x p JOIN x q ON p.a = q.a", tables);
    auto usage = Analyze(plan);
    auto decisions = ChooseCteReuse(plan, usage, true);
    auto resolved = ApplyCteReuse(TestTypes(), std::move(plan), decisions);

    auto consumers = FindConsumers(resolved);
    ASSERT_EQ(consumers.size(), 2u);
    EXPECT_EQ(
        consumers[0]->Materialization().get(), consumers[1]->Materialization().get());
    EXPECT_EQ(consumers[0]->OutputColumns(), consumers[1]->OutputColumns());

    EXPECT_EQ(FieldNames(consumers[0]), (std::vector<std::string>{"a"}));

    auto source = FindSource(consumers[0]->Materialization()->Plan);
    ASSERT_TRUE(source != nullptr);
    EXPECT_EQ(FieldNames(source), (std::vector<std::string>{"t.a"}));
}

// The definition's top is a UNION ALL, whose outputs relational pruning cannot
// narrow (branches stay aligned), so the boundary projection is what drops b.
TEST(CteReuse, BoundaryProjectionNarrowsUnionSpool) {
    NQdb::TMockSource t({"a", "b"});
    std::map<std::string, ITable*> tables = {{"t", &t}};

    auto plan = BuildSqlPlan(
        "WITH x AS (SELECT a, b FROM t UNION ALL SELECT a, b FROM t) "
        "SELECT p.a FROM x p JOIN x q ON p.a = q.a", tables);
    auto usage = Analyze(plan);
    auto decisions = ChooseCteReuse(plan, usage, true);
    auto resolved = ApplyCteReuse(TestTypes(), std::move(plan), decisions);

    auto consumers = FindConsumers(resolved);
    ASSERT_EQ(consumers.size(), 2u);
    EXPECT_EQ(FieldNames(consumers[0]), (std::vector<std::string>{"a"}));
}

// Partial reduction: the outer query needs the group key a and the count c but
// not the sum s, so only sum(b) is dropped from the aggregate.
TEST(CteReuse, AggregateOutputPruningDropsOnlyUnusedAggregate) {
    NQdb::TMockSource t({"a", "b"});
    std::map<std::string, ITable*> tables = {{"t", &t}};

    auto plan = BuildSqlPlan(
        "WITH x AS (SELECT a, count(*) AS c, sum(b) AS s FROM t GROUP BY a) "
        "SELECT p.a, p.c FROM x p JOIN x q ON p.a = q.a", tables);
    auto usage = Analyze(plan);
    auto decisions = ChooseCteReuse(plan, usage, true);
    auto resolved = ApplyCteReuse(TestTypes(), std::move(plan), decisions);

    auto consumers = FindConsumers(resolved);
    ASSERT_FALSE(consumers.empty());
    auto aggregate = FindAggregate(consumers[0]->Materialization()->Plan);
    ASSERT_TRUE(aggregate != nullptr);
    auto* agg = static_cast<TAggregateOperator*>(aggregate.Get());
    ASSERT_EQ(agg->Aggs().size(), 1u);
    EXPECT_EQ(agg->Aggs()[0].Func, "count");
    EXPECT_EQ(agg->GroupKeys().size(), 1u);
}

// An aggregate consumed only by HAVING must survive pruning: the definition's
// Filter adds count(*) to the demand even though the outer query selects only a.
TEST(CteReuse, AggregateOutputPruningKeepsHavingAggregate) {
    NQdb::TMockSource t({"a", "b"});
    std::map<std::string, ITable*> tables = {{"t", &t}};

    auto plan = BuildSqlPlan(
        "WITH x AS (SELECT a, count(*) AS c, sum(b) AS s FROM t "
        "GROUP BY a HAVING count(*) > 1) "
        "SELECT p.a FROM x p JOIN x q ON p.a = q.a", tables);
    auto usage = Analyze(plan);
    auto decisions = ChooseCteReuse(plan, usage, true);
    auto resolved = ApplyCteReuse(TestTypes(), std::move(plan), decisions);

    auto consumers = FindConsumers(resolved);
    ASSERT_FALSE(consumers.empty());
    auto aggregate = FindAggregate(consumers[0]->Materialization()->Plan);
    ASSERT_TRUE(aggregate != nullptr);
    auto* agg = static_cast<TAggregateOperator*>(aggregate.Get());
    ASSERT_EQ(agg->Aggs().size(), 1u);
    EXPECT_EQ(agg->Aggs()[0].Func, "count");
    EXPECT_EQ(agg->GroupKeys().size(), 1u);
}

// With real statistics the reuse decision is cost-based: a cheap definition is
// re-executed (inline), an expensive one is materialized once and streamed.
TEST(CteReuse, CostBasedReuseDecision) {
    NQdb::TMockSource t({"a"});
    std::map<std::string, ITable*> tables = {{"t", &t}};

    auto plan = BuildSqlPlan(
        "WITH x AS (SELECT a FROM t) SELECT p.a FROM x p JOIN x q ON p.a = q.a", tables);
    auto usage = Analyze(plan);
    auto defs = CollectCteDefinitions(plan);
    ASSERT_EQ(defs.size(), 1u);

    auto setCost = [&](double cost) {
        defs[0]->Plan->Stats_ = std::make_shared<TStats>();
        defs[0]->Plan->Stats_->RowCount = 1000; // one i64 column -> ~8000 output bytes
        defs[0]->Plan->Stats_->Cost = cost;
    };

    setCost(100.0);
    EXPECT_EQ(
        ChooseCteReuse(plan, usage, true).at(defs[0].get()).Mode, ECteReuseMode::Inline);

    setCost(10'000'000.0);
    EXPECT_EQ(
        ChooseCteReuse(plan, usage, true).at(defs[0].get()).Mode, ECteReuseMode::Materialize);
}

// The union keeps the definition's four-column output (branch pruning can't
// narrow it), but only a is demanded, so the spool is one column. The cost is
// tuned between the one-column and four-column materialize thresholds, so the
// decision is Materialize only if the spool is costed over RequiredOutputs.
TEST(CteReuse, CostBasedUsesNarrowedSpoolBytes) {
    NQdb::TMockSource t({"a", "b", "c", "d"});
    std::map<std::string, ITable*> tables = {{"t", &t}};

    auto plan = BuildSqlPlan(
        "WITH x AS (SELECT a, b, c, d FROM t UNION ALL SELECT a, b, c, d FROM t) "
        "SELECT p.a FROM x p JOIN x q ON p.a = q.a", tables);
    auto usage = Analyze(plan);
    auto defs = CollectCteDefinitions(plan);
    ASSERT_EQ(defs.size(), 1u);
    ASSERT_EQ(FieldNames(defs[0]->Plan).size(), 4u);

    defs[0]->Plan->Stats_ = std::make_shared<TStats>();
    defs[0]->Plan->Stats_->RowCount = 1000;
    // One-column threshold ~ 3*8*1000 = 24000; four-column ~ 3*32*1000 = 96000.
    defs[0]->Plan->Stats_->Cost = 50'000.0;

    EXPECT_EQ(
        ChooseCteReuse(plan, usage, true).at(defs[0].get()).Mode, ECteReuseMode::Materialize);
}

// The self-join is costly to run twice, but the selective dimension's runtime
// filter reaches each inlined copy at its source; a spool would get none.
TEST(CteReuse, RuntimeFilterOnReferencesFavorsInline) {
    auto integer = TestTypes().MakeInteger();
    NQdb::TNdvMockSource t({"o", "w"}, {integer, integer}, 1'000'000, {100'000, 10});
    NQdb::TNdvMockSource d({"k", "f"}, {integer, integer}, 1'000, {1'000, 100});
    std::map<std::string, ITable*> tables = {{"t", &t}, {"d", &d}};
    const std::string sql =
        "WITH x AS (SELECT p.o FROM t p JOIN t q ON p.o = q.o WHERE p.w <> q.w) "
        "SELECT d.k FROM d WHERE d.f = 1 "
        "AND d.k IN (SELECT o FROM x) AND d.k IN (SELECT o FROM x)";

    for (const bool runtimeFilters : {false, true}) {
        auto plan = BuildSqlPlan(sql, tables);
        ApplyPlanPasses(TestTypes(), plan, {
            .EnableRuntimeFilters = runtimeFilters,
            .Annotation = TestAnnotation(),
        });
        std::ostringstream text;
        PrintPlanTreeWithCtes(text, plan);
        EXPECT_EQ(FindConsumers(plan).empty(), runtimeFilters) << text.str();
        EXPECT_EQ(FilteredSources(plan), runtimeFilters ? 2u : 0u) << text.str();
    }
}

// The join with g keeps half of t, so the filter on o is worth testing at the scan
// of t: each copy then joins few rows.
TEST(CteReuse, RuntimeFilterBelowWeakJoinFavorsInline) {
    auto integer = TestTypes().MakeInteger();
    NQdb::TNdvMockSource t({"o", "w"}, {integer, integer}, 999'999, {100'000, 1'000});
    NQdb::TNdvMockSource g({"w", "f"}, {integer, integer}, 1'000, {1'000, 2});
    NQdb::TNdvMockSource d({"k", "f"}, {integer, integer}, 1'000, {1'000, 100});
    std::map<std::string, ITable*> tables = {{"t", &t}, {"g", &g}, {"d", &d}};
    auto plan = BuildSqlPlan("WITH x AS (SELECT t.o FROM t JOIN g ON t.w = g.w WHERE g.f <> 0) "
        "SELECT d.k FROM d WHERE d.f = 1 "
        "AND d.k IN (SELECT o FROM x) AND d.k IN (SELECT o FROM x)", tables);
    ApplyPlanPasses(TestTypes(), plan, {
        .EnableRuntimeFilters = true,
        .Annotation = TestAnnotation(),
    });
    std::ostringstream text;
    PrintPlanTreeWithCtes(text, plan);
    EXPECT_TRUE(FindConsumers(plan).empty()) << text.str();
    EXPECT_EQ(FilteredSources(plan), 2u) << text.str(); // t in each copy
}

// The filter saves a copy little: the join's own filter already drops 99% of t.
// Each copy still scans all of t.
TEST(CteReuse, RuntimeFilterSparingNoFactWorkKeepsSpool) {
    auto integer = TestTypes().MakeInteger();
    NQdb::TNdvMockSource t({"o", "w"}, {integer, integer}, 999'999, {100'000, 1'000});
    NQdb::TNdvMockSource g({"w", "f"}, {integer, integer}, 1'000, {1'000, 100});
    NQdb::TNdvMockSource d({"k", "f"}, {integer, integer}, 1'000, {1'000, 100});
    std::map<std::string, ITable*> tables = {{"t", &t}, {"g", &g}, {"d", &d}};

    for (const std::string definition : {
            "SELECT t.o FROM t JOIN g ON t.w = g.w WHERE g.f = 1",
            "SELECT x1.o FROM (SELECT t.o, t.w FROM t LEFT JOIN g l ON t.o = l.w) x1 "
            "JOIN g ON x1.w = g.w WHERE g.f = 1"}) {
        auto plan = BuildSqlPlan("WITH x AS (" + definition + ") "
            "SELECT d.k FROM d WHERE d.f = 1 "
            "AND d.k IN (SELECT o FROM x) AND d.k IN (SELECT o FROM x)", tables);
        ApplyPlanPasses(TestTypes(), plan, {
            .EnableRuntimeFilters = true,
            .Annotation = TestAnnotation(),
        });
        std::ostringstream text;
        PrintPlanTreeWithCtes(text, plan);
        EXPECT_EQ(FindConsumers(plan).size(), 2u) << definition << "\n" << text.str();
    }
}

// The copy's join publishes the filter that reaches g into t, so the copies
// read t's matching rows only up from the scan.
TEST(CteReuse, RuntimeFilterChainedIntoFactFavorsInline) {
    auto integer = TestTypes().MakeInteger();
    NQdb::TNdvMockSource t({"o", "w"}, {integer, integer}, 1'000'000, {100'000, 1'000});
    NQdb::TNdvMockSource g({"w", "f"}, {integer, integer}, 1'000, {1'000, 2});
    NQdb::TNdvMockSource d({"k", "f"}, {integer, integer}, 1'000, {1'000, 100});
    std::map<std::string, ITable*> tables = {{"t", &t}, {"g", &g}, {"d", &d}};
    auto plan = BuildSqlPlan("WITH x AS ("
        "SELECT g.w AS o, count(*) AS n FROM t JOIN g ON t.w = g.w GROUP BY g.w) "
        "SELECT d.k FROM d WHERE d.f = 1 "
        "AND d.k IN (SELECT o FROM x) AND d.k IN (SELECT o FROM x)", tables);
    ApplyPlanPasses(TestTypes(), plan, {
        .EnableRuntimeFilters = true,
        .Annotation = TestAnnotation(),
    });
    std::ostringstream text;
    PrintPlanTreeWithCtes(text, plan);
    EXPECT_TRUE(FindConsumers(plan).empty()) << text.str();
    EXPECT_EQ(FilteredSources(plan), 4u) << text.str(); // g and t in each copy
}

// The preaggregate of the first branch makes the pipeline estimate the plan
// again. The join with the consumer in the second branch keeps its estimate, and
// with it the runtime filter.
TEST(CteReuse, EagerAggregationKeepsEstimatesAboveConsumers) {
    auto integer = TestTypes().MakeInteger();
    NQdb::TNdvMockSource t({"k1", "k2", "c", "x"}, {integer, integer, integer, integer},
        100'000'000, {200, 200, 1'000'000, 100'000});
    NQdb::TNdvMockSource d({"k"}, {integer}, 200, {200});
    std::map<std::string, ITable*> tables = {{"t", &t}, {"d", &d}};
    auto plan = BuildSqlPlan("WITH v AS (SELECT c, sum(x) AS s FROM t GROUP BY c) "
        "SELECT t.k1 AS k, sum(t.x) AS s FROM t JOIN d ON t.k1 = d.k GROUP BY t.k1 "
        "UNION ALL "
        "SELECT t.k2, sum(t.x) FROM t JOIN v ON t.c = v.c WHERE v.s > 5 GROUP BY t.k2 "
        "UNION ALL "
        "SELECT count(*), sum(s) FROM v", tables);
    ApplyPlanPasses(TestTypes(), plan, {
        .EnableRuntimeFilters = true,
        .Annotation = TestAnnotation(),
    });
    std::ostringstream out;
    PrintPlanTreeWithCtes(out, plan);
    const std::string text = out.str();
    EXPECT_EQ(FindConsumers(plan).size(), 2u) << text;
    EXPECT_NE(text.find("$preagg"), std::string::npos) << text;
    const size_t join = text.find("join inner [v.c = ");
    ASSERT_NE(join, std::string::npos) << text;
    const std::string line = text.substr(join, text.find('\n', join) - join);
    EXPECT_NE(line.find("emit-filter"), std::string::npos) << text;
    EXPECT_NE(line.find("rows"), std::string::npos) << text;
}

// The filter reaches each copy's scan of t, but the copy still reads all of t
// while the aggregate above it is what the filter saves (TPC-DS n4 of the #904
// review: 1.38x master at SF10 when inlined). A spool reads t once. The same
// holds when t is read through a definition that is inlined into each copy.
TEST(CteReuse, RuntimeFilterBelowWideAggregateKeepsSpool) {
    auto integer = TestTypes().MakeInteger();
    NQdb::TNdvMockSource t({"k", "a", "b", "c", "e", "g", "h", "m"},
        std::vector<NQumir::NAst::TTypePtr>(8, integer), 1'000'000,
        {100'000, 1'000, 1'000, 1'000, 1'000, 1'000, 1'000, 1'000});
    NQdb::TNdvMockSource d({"k", "f"}, {integer, integer}, 1'000, {1'000, 100});
    std::map<std::string, ITable*> tables = {{"t", &t}, {"d", &d}};
    const std::string aggregate = "SELECT k, count(*) AS n, sum(a) AS sa, sum(b) AS sb, "
        "sum(c) AS sc, sum(e) AS se, max(g) AS mg, min(h) AS mh FROM ";
    for (const std::string definitions : {
            "x AS (" + aggregate + "t GROUP BY k)",
            "s AS (SELECT * FROM t), x AS (" + aggregate + "s GROUP BY k)"}) {
        auto plan = BuildSqlPlan("WITH " + definitions + " SELECT d.k FROM d WHERE d.f = 1 "
            "AND d.k IN (SELECT k FROM x) AND d.k IN (SELECT k FROM x)", tables);
        ApplyPlanPasses(TestTypes(), plan, {
            .EnableRuntimeFilters = true,
            .Annotation = TestAnnotation(),
        });
        std::ostringstream text;
        PrintPlanTreeWithCtes(text, plan);
        EXPECT_EQ(FindConsumers(plan).size(), 2u) << definitions << "\n" << text.str();
    }
}

// n3 of the #904 review: a three-aggregate GROUP BY over a narrow scan. The
// copy keeps 0.71 of the definition with scans weighted 3 and 0.62 with 2,
// where inlining wins; this pins the weight at 3 or more.
TEST(CteReuse, RuntimeFilterBelowNarrowAggregateKeepsSpool) {
    auto integer = TestTypes().MakeInteger();
    NQdb::TNdvMockSource t({"k", "a", "g"}, std::vector<NQumir::NAst::TTypePtr>(3, integer),
        1'000'000, {250'000, 1'000, 1'000});
    NQdb::TNdvMockSource d({"k", "f"}, {integer, integer}, 1'000, {1'000, 100});
    std::map<std::string, ITable*> tables = {{"t", &t}, {"d", &d}};
    auto plan = BuildSqlPlan("WITH x AS (SELECT k, count(*) AS n, sum(a) AS sa, max(g) AS mg "
        "FROM t GROUP BY k) SELECT d.k FROM d WHERE d.f = 1 "
        "AND d.k IN (SELECT k FROM x) AND d.k IN (SELECT k FROM x)", tables);
    ApplyPlanPasses(TestTypes(), plan, {
        .EnableRuntimeFilters = true,
        .Annotation = TestAnnotation(),
    });
    std::ostringstream text;
    PrintPlanTreeWithCtes(text, plan);
    EXPECT_EQ(FindConsumers(plan).size(), 2u) << text.str();
}

// Each definition reads the previous one twice. The reuse decision looks into a
// reference but not into the references inside it, so planning stays linear.
TEST(CteReuse, DefinitionChainPlansInLinearTime) {
    auto integer = TestTypes().MakeInteger();
    NQdb::TNdvMockSource t({"o", "w"}, {integer, integer}, 1'000'000, {100'000, 1'000});
    NQdb::TNdvMockSource d({"k", "f"}, {integer, integer}, 1'000, {1'000, 100});
    std::map<std::string, ITable*> tables = {{"t", &t}, {"d", &d}};
    constexpr int Depth = 20;
    std::string sql = "WITH x1 AS (SELECT o AS k FROM t WHERE w = 7)";
    for (int i = 2; i <= Depth; ++i) {
        const auto prev = "x" + std::to_string(i - 1);
        sql += ", x" + std::to_string(i) + " AS (SELECT k FROM " + prev
            + " UNION ALL SELECT k FROM " + prev + ")";
    }
    sql += " SELECT count(*) FROM x" + std::to_string(Depth) + " x, d WHERE x.k = d.k AND d.f = 1";

    const auto start = std::chrono::steady_clock::now();
    auto plan = BuildSqlPlan(sql, tables);
    ApplyPlanPasses(TestTypes(), plan, {
        .EnableRuntimeFilters = true,
        .Annotation = TestAnnotation(),
    });
    // Walking the chain once per path takes minutes.
    EXPECT_LT(std::chrono::steady_clock::now() - start, std::chrono::seconds(10));
}

// Every reference filters b, so their disjunction (deduped to b = 1) is pushed
// into the shared definition and lands on the source, shrinking the producer.
TEST(CteReuse, ConsumerPredicatePushedToDefinitionSource) {
    NQdb::TMockSource t({"a", "b"});
    std::map<std::string, ITable*> tables = {{"t", &t}};

    auto plan = BuildSqlPlan(
        "WITH x AS (SELECT a, b FROM t) "
        "SELECT p.a FROM x p JOIN x q ON p.a = q.a WHERE p.b = 1 AND q.b = 1", tables);
    ApplyPlanPasses(TestTypes(), plan, {.Annotation = TestAnnotation()});

    auto consumers = FindConsumers(plan);
    ASSERT_EQ(consumers.size(), 2u);
    auto filter = FindFilter(consumers[0]->Materialization()->Plan);
    ASSERT_TRUE(filter != nullptr);
    EXPECT_TRUE(TMaybeOp<TSourceOperator>(filter->Input()));
}

TEST(CteReuse, MultiColumnConsumerPredicatesUseSharedSupersetBuilder) {
    NQdb::TMockSource t({"a", "b"});
    std::map<std::string, ITable*> tables = {{"t", &t}};

    auto plan = BuildSqlPlan(
        "WITH x AS (SELECT a, b FROM t) "
        "SELECT p.a FROM x p JOIN x q ON p.a = q.a "
        "WHERE p.a + p.b < 10 AND q.a + q.b < 20",
        tables);
    ApplyPlanPasses(TestTypes(), plan, {.Annotation = TestAnnotation()});

    auto consumers = FindConsumers(plan);
    ASSERT_EQ(consumers.size(), 2u);
    auto filter = FindFilter(consumers[0]->Materialization()->Plan);
    ASSERT_TRUE(filter != nullptr);
    const auto predicate = NQumir::NAst::NCore::PrintAst(
        filter->Predicate());
    EXPECT_NE(predicate.find("||"), std::string::npos);
    EXPECT_NE(predicate.find("+"), std::string::npos);
}

// One reference is unconstrained (q has no predicate), so it needs every row;
// nothing is safely shareable and the definition source stays unfiltered.
TEST(CteReuse, AsymmetricPredicateNotPushed) {
    NQdb::TMockSource t({"a", "b"});
    std::map<std::string, ITable*> tables = {{"t", &t}};

    auto plan = BuildSqlPlan(
        "WITH x AS (SELECT a, b FROM t) "
        "SELECT p.a FROM x p JOIN x q ON p.a = q.a WHERE p.b = 1", tables);
    ApplyPlanPasses(TestTypes(), plan, {.Annotation = TestAnnotation()});

    auto consumers = FindConsumers(plan);
    ASSERT_EQ(consumers.size(), 2u);
    EXPECT_TRUE(FindFilter(consumers[0]->Materialization()->Plan) == nullptr);
}

int main(int argc, char** argv) {
    ::testing::InitGoogleTest(&argc, argv);
    return RUN_ALL_TESTS();
}
