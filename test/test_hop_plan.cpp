#include <gtest/gtest.h>
#include "mock_source.h"
#include "sql_plan.h"

#include <qdb/plan/ops/aggregate.h>
#include <qdb/plan/ops/filter.h>
#include <qdb/plan/ops/hop.h>
#include <qdb/plan/ops/join.h>
#include <qdb/plan/ops/source.h>
#include <qdb/plan/passes/unbound_vars.h>
#include <qdb/plan/pipeline.h>

#include <map>
#include <string>
#include <utility>
#include <vector>

using namespace NQdb;
using namespace NQumir::NAst::NLiterals;

namespace {

template <class T>
const T* Find(const IOperator* op) {
    if (auto* found = dynamic_cast<const T*>(op)) {
        return found;
    }
    for (const auto& child : op->Inputs()) {
        if (auto* found = Find<T>(child.Get())) {
            return found;
        }
    }
    return nullptr;
}

void CollectAggregates(const IOperator* op, std::vector<const TAggregateOperator*>& out) {
    if (auto* aggregate = dynamic_cast<const TAggregateOperator*>(op)) {
        out.push_back(aggregate);
    }
    for (const auto& child : op->Inputs()) {
        CollectAggregates(child.Get(), out);
    }
}

// The plan of `sql` after the optimizer.
TOperatorPtr OptimizedPlan(const std::string& sql, std::map<std::string, ITable*>& tables) {
    auto plan = TryBuildSqlPlan(sql, tables);
    EXPECT_TRUE(plan.has_value()) << sql << ": " << (plan ? "" : plan.error().ToString());
    if (!plan) {
        return nullptr;
    }
    ApplyPlanPasses(TestTypes(), *plan, {.Annotation = TestAnnotation()});
    return *plan;
}

std::vector<std::string> ColumnNames(const IOperator& op) {
    std::vector<std::string> names;
    for (const auto& [name, _] : op.OutputColumns()->Fields) {
        names.push_back(BareColumnName(name));
    }
    return names;
}

std::string BuildError(const std::string& sql, std::map<std::string, ITable*>& tables) {
    auto plan = TryBuildSqlPlan(sql, tables);
    return plan ? "" : plan.error().ToString();
}

} // namespace

TEST(HopPlan, Structure) {
    NQdb::TMockSource t({"ts", "x"});
    std::map<std::string, ITable*> tables = {{"t", &t}};

    auto plan = TryBuildSqlPlan("SELECT x FROM HOP(t, ts, 5, 10, 2) AS h", tables);
    ASSERT_TRUE(plan.has_value()) << (plan ? "" : plan.error().ToString());

    auto* hop = Find<THopOperator>(plan->Get());
    ASSERT_NE(hop, nullptr);
    EXPECT_EQ(hop->Slide(), 5u);
    EXPECT_EQ(hop->Size(), 10u);
    EXPECT_EQ(hop->Offset(), std::optional<uint64_t>(2));
    ASSERT_EQ(hop->OutputColumns()->Fields.size(), 4u);
    EXPECT_EQ(hop->OutputColumns()->Fields[2].first, THopOperator::WindowStartColumn);
    EXPECT_EQ(hop->OutputColumns()->Fields[3].first, THopOperator::WindowEndColumn);
}

TEST(HopPlan, OverSubquery) {
    NQdb::TMockSource t({"ts", "x"});
    std::map<std::string, ITable*> tables = {{"t", &t}};

    auto plan = TryBuildSqlPlan("SELECT x FROM HOP((SELECT ts, x FROM t), ts, 5, 10)", tables);
    ASSERT_TRUE(plan.has_value()) << (plan ? "" : plan.error().ToString());
    EXPECT_NE(Find<THopOperator>(plan->Get()), nullptr);
}

TEST(HopPlan, TableNamedHop) {
    NQdb::TMockSource hop({"x"});
    std::map<std::string, ITable*> tables = {{"hop", &hop}};

    auto plan = TryBuildSqlPlan("SELECT x FROM hop", tables);
    ASSERT_TRUE(plan.has_value()) << (plan ? "" : plan.error().ToString());
    EXPECT_EQ(Find<THopOperator>(plan->Get()), nullptr);
}

TEST(HopPlan, Errors) {
    NQdb::TMockSource t({"ts", "x"});
    std::map<std::string, ITable*> tables = {{"t", &t}};

    EXPECT_NE(BuildError("SELECT x FROM HOP(t, nope, 5, 10)", tables).find("not found"), std::string::npos);
    EXPECT_NE(BuildError("SELECT x FROM HOP(t, ts, 0, 10)", tables).find("slide must be positive"), std::string::npos);
    EXPECT_NE(BuildError("SELECT x FROM HOP(t, ts, 10, 5)", tables).find("not be less than the slide"), std::string::npos);
    EXPECT_NE(BuildError("SELECT x FROM HOP(t, ts, 5, 10, 5)", tables).find("offset must be less"), std::string::npos);
    EXPECT_NE(BuildError("SELECT x FROM HOP(t, ts, 1, 5000)", tables).find("more than"), std::string::npos);
}

TEST(HopPlan, HopOnBothSidesOfJoinIsRejected) {
    NQdb::TMockSource t({"ts", "x"});
    NQdb::TMockSource u({"ts", "y"});
    std::map<std::string, ITable*> tables = {{"t", &t}, {"u", &u}};

    EXPECT_NE(BuildError(
        "SELECT a.x FROM HOP(t, ts, 5, 10) a JOIN HOP(u, ts, 5, 10) b ON a.x = b.y", tables)
        .find("both sides"), std::string::npos);

    auto plan = TryBuildSqlPlan(
        "SELECT a.x FROM HOP(t, ts, 5, 10) a JOIN u ON a.x = u.y", tables);
    EXPECT_TRUE(plan.has_value()) << (plan ? "" : plan.error().ToString());
}

TEST(HopPlan, PredicateOnInputColumnsGoesBelowHop) {
    NQdb::TMockSource t({"ts", "x"});
    std::map<std::string, ITable*> tables = {{"t", &t}};

    auto plan = TryBuildSqlPlan("SELECT x FROM HOP(t, ts, 5, 10) WHERE x > 1", tables);
    ASSERT_TRUE(plan.has_value()) << (plan ? "" : plan.error().ToString());
    // SQL cannot name the window columns, so a predicate on one is added by hand.
    auto* filter = const_cast<TFilterOperator*>(Find<TFilterOperator>(plan->Get()));
    ASSERT_NE(filter, nullptr);
    const std::string windowStart(THopOperator::WindowStartColumn);
    filter->MutablePredicate() = NQumir::MakeIntrusive<NQumir::NAst::TBinaryExpr>(
        NQumir::TLocation{}, "&&"_op, filter->Predicate(),
        NQumir::MakeIntrusive<NQumir::NAst::TBinaryExpr>(
            NQumir::TLocation{}, ">"_op,
            NQumir::MakeIntrusive<NQumir::NAst::TIdentExpr>(NQumir::TLocation{}, windowStart),
            NQumir::MakeIntrusive<NQumir::NAst::TNumberExpr>(NQumir::TLocation{}, int64_t{3}, TestTypes())));
    ApplyPlanPasses(TestTypes(), *plan, {.Annotation = TestAnnotation()});

    auto* above = Find<TFilterOperator>(plan->Get());
    ASSERT_NE(above, nullptr);
    ASSERT_NE(dynamic_cast<const THopOperator*>(above->Input().Get()), nullptr);
    EXPECT_EQ(FindUnboundVars(above->Predicate()), std::unordered_set<std::string>{windowStart});
    auto* below = dynamic_cast<const TFilterOperator*>(Find<THopOperator>(plan->Get())->Input().Get());
    ASSERT_NE(below, nullptr);
    EXPECT_EQ(below->ComputeReferencedColumns(), std::unordered_set<std::string>{"t.x"});
}

TEST(HopPlan, PruningKeepsTheTimeColumn) {
    NQdb::TMockSource t({"ts", "x", "y"});
    std::map<std::string, ITable*> tables = {{"t", &t}};

    auto plan = OptimizedPlan("SELECT y FROM HOP(t, ts, 5, 10)", tables);
    ASSERT_NE(plan, nullptr);
    EXPECT_EQ(ColumnNames(*Find<TSourceOperator>(plan.Get())), (std::vector<std::string>{"ts", "y"}));
}

TEST(HopPlan, RowEstimate) {
    NQdb::TNdvMockSource t({"ts", "x"}, {}, 1000, {500, 10});
    std::map<std::string, ITable*> tables = {{"t", &t}};

    // A row lies in size / slide = 2.5 windows on average.
    auto plan = OptimizedPlan("SELECT x FROM HOP(t, ts, 4, 10)", tables);
    ASSERT_NE(plan, nullptr);
    auto* hop = Find<THopOperator>(plan.Get());
    ASSERT_NE(hop->Stats_, nullptr);
    EXPECT_EQ(hop->Stats_->RowCount, 2500u);
}

TEST(HopPlan, AggregateGroupsByWindowStart) {
    NQdb::TMockSource t({"ts", "x"});
    std::map<std::string, ITable*> tables = {{"t", &t}};

    auto plan = OptimizedPlan("SELECT x, count(*) AS c FROM HOP(t, ts, 5, 10) GROUP BY x", tables);
    ASSERT_NE(plan, nullptr);
    auto* aggregate = Find<TAggregateOperator>(plan.Get());
    ASSERT_NE(aggregate, nullptr);
    EXPECT_EQ(aggregate->GroupKeys(), (std::vector<std::string>{std::string(THopOperator::WindowStartColumn), "t.x"}));
    // The query output is unchanged: the window columns have no SQL name.
    EXPECT_EQ(ColumnNames(*plan), (std::vector<std::string>{"x", "c"}));
}

TEST(HopPlan, AggregateWithoutGroupByGivesRowPerWindow) {
    NQdb::TMockSource t({"ts", "x"});
    std::map<std::string, ITable*> tables = {{"t", &t}};

    // Through a derived table, a CTE and the two aggregates of COUNT(DISTINCT).
    for (const std::string sql : {
        "SELECT count(*) FROM HOP(t, ts, 5, 10)",
        "SELECT count(*) FROM (SELECT x FROM HOP(t, ts, 5, 10)) s",
        "WITH w AS (SELECT x FROM HOP(t, ts, 5, 10)) SELECT count(*) FROM w",
        "SELECT count(DISTINCT x) FROM HOP(t, ts, 5, 10)",
    }) {
        auto plan = OptimizedPlan(sql, tables);
        ASSERT_NE(plan, nullptr);
        std::vector<const TAggregateOperator*> aggregates;
        CollectAggregates(plan.Get(), aggregates);
        ASSERT_FALSE(aggregates.empty()) << sql;
        for (const auto* aggregate : aggregates) {
            EXPECT_FALSE(aggregate->IsGlobal()) << sql;
            ASSERT_FALSE(aggregate->GroupKeys().empty()) << sql;
            EXPECT_EQ(aggregate->GroupKeys().front(), THopOperator::WindowStartColumn) << sql;
        }
    }
}

TEST(HopPlan, JoinWithHopOnOneSide) {
    NQdb::TMockSource t({"ts", "x"});
    NQdb::TMockSource u({"x", "y"});
    std::map<std::string, ITable*> tables = {{"t", &t}, {"u", &u}};

    for (const std::string sql : {
        "SELECT u.y, count(*) FROM HOP(t, ts, 5, 10) h JOIN u ON h.x = u.x GROUP BY u.y",
        "SELECT u.y, count(*) FROM u JOIN HOP(t, ts, 5, 10) h ON h.x = u.x GROUP BY u.y",
        "SELECT u.y, count(*) FROM HOP(t, ts, 5, 10) h LEFT JOIN u ON h.x = u.x GROUP BY u.y",
        "SELECT u.y, count(*) FROM u RIGHT JOIN HOP(t, ts, 5, 10) h ON h.x = u.x GROUP BY u.y",
    }) {
        auto plan = OptimizedPlan(sql, tables);
        ASSERT_NE(plan, nullptr);
        auto* join = Find<TJoinOperator>(plan.Get());
        ASSERT_NE(join, nullptr);
        EXPECT_EQ(join->Keys().size(), 1u) << sql;
        auto* aggregate = Find<TAggregateOperator>(plan.Get());
        ASSERT_NE(aggregate, nullptr);
        EXPECT_EQ(aggregate->GroupKeys().front(), THopOperator::WindowStartColumn) << sql;
    }
}

TEST(HopPlan, RuntimeFilterReachesTheScanBelowHop) {
    NQdb::TNdvMockSource f({"ts", "k"}, {}, 1000000, {1000000, 1000});
    NQdb::TNdvMockSource d({"k", "v"}, {}, 1000, {1000, 10});
    std::map<std::string, ITable*> tables = {{"f", &f}, {"d", &d}};

    auto plan = TryBuildSqlPlan("SELECT d.v FROM HOP(f, ts, 5, 10) h JOIN d ON h.k = d.k WHERE d.v = 1", tables);
    ASSERT_TRUE(plan.has_value()) << (plan ? "" : plan.error().ToString());
    ApplyPlanPasses(TestTypes(), *plan, {.EnableCbo = false, .ForceRuntimeFilters = true, .Annotation = TestAnnotation()});
    auto* hop = Find<THopOperator>(plan->Get());
    ASSERT_NE(hop, nullptr);
    EXPECT_TRUE(hop->RuntimeFilterUses.empty());
    auto* scan = Find<TSourceOperator>(hop);
    ASSERT_NE(scan, nullptr);
    ASSERT_EQ(scan->RuntimeFilterUses.size(), 1u);
    EXPECT_EQ(scan->RuntimeFilterUses.front().ProbeKeys, std::vector<std::string>{"f.k"});
}

TEST(HopPlan, RefusedOverHop) {
    NQdb::TMockSource t({"ts", "x"});
    NQdb::TMockSource u({"ts", "y"});
    std::map<std::string, ITable*> tables = {{"t", &t}, {"u", &u}};

    const std::vector<std::pair<std::string, std::string>> cases = {
        {"SELECT x FROM HOP(t, ts, 5, 10) ORDER BY x", "ORDER BY over HOP"},
        {"SELECT x, count(*) AS c FROM HOP(t, ts, 5, 10) GROUP BY x ORDER BY c", "ORDER BY over HOP"},
        {"SELECT x FROM HOP(t, ts, 5, 10) LIMIT 3", "LIMIT over HOP"},
        {"SELECT DISTINCT x FROM HOP(t, ts, 5, 10)", "SELECT DISTINCT over HOP"},
        {"SELECT x, rank() OVER (ORDER BY ts) FROM HOP(t, ts, 5, 10)", "a window function over HOP"},
        {"SELECT x FROM HOP(t, ts, 5, 10) UNION ALL SELECT x FROM t", "UNION, INTERSECT or EXCEPT over HOP"},
        {"SELECT x FROM HOP(t, ts, 5, 10) INTERSECT SELECT x FROM t", "UNION, INTERSECT or EXCEPT over HOP"},
        {"SELECT x FROM t EXCEPT SELECT y FROM HOP(u, ts, 5, 10)", "UNION, INTERSECT or EXCEPT over HOP"},
        {"SELECT x FROM t WHERE x IN (SELECT y FROM HOP(u, ts, 5, 10))", "a subquery over HOP"},
        {"SELECT x FROM t WHERE EXISTS (SELECT 1 FROM HOP(u, ts, 5, 10) h WHERE h.y = t.x)", "a subquery over HOP"},
        {"SELECT x, (SELECT count(*) FROM HOP(u, ts, 5, 10)) FROM t", "a subquery over HOP"},
        {"SELECT x FROM t WHERE x > (SELECT max(y) FROM HOP(u, ts, 5, 10) h WHERE h.y = t.x)", "a subquery over HOP"},
        {"WITH w AS (SELECT y FROM HOP(u, ts, 5, 10)) SELECT x FROM t WHERE x IN (SELECT y FROM w)",
            "a subquery over HOP"},
        {"SELECT max(c) FROM (SELECT x, count(*) AS c FROM HOP(t, ts, 5, 10) GROUP BY x) s",
            "an aggregate over an aggregate over HOP"},
        {"SELECT x, count(*) FROM HOP(t, ts, 5, 10) GROUP BY ROLLUP(x)", "GROUPING SETS, ROLLUP or CUBE over HOP"},
        {"SELECT x FROM HOP((SELECT ts, x FROM HOP(t, ts, 5, 10)), ts, 5, 10)", "HOP over HOP"},
        {"WITH w AS (SELECT ts, x FROM HOP(t, ts, 5, 10)) SELECT a.x FROM w a JOIN w b ON a.x = b.x", "both sides"},
        {"SELECT count(*) FROM HOP(t, ts, 5, 10) a, HOP(u, ts, 5, 10) b WHERE a.x = b.y", "both sides"},
        {"WITH w AS (SELECT ts, x FROM HOP(t, ts, 5, 10)) SELECT count(*) FROM w a, w b WHERE a.x = b.x", "both sides"},
        {"WITH s AS (SELECT x, count(*) AS c FROM HOP(t, ts, 5, 10) GROUP BY x) "
            "SELECT s.c FROM s, HOP(u, ts, 5, 10) h WHERE s.x = h.y", "both sides"},
        {"SELECT count(*) FROM u LEFT JOIN HOP(t, ts, 5, 10) h ON h.x = u.y", "null-supplying side"},
        {"SELECT count(*) FROM HOP(t, ts, 5, 10) h RIGHT JOIN u ON h.x = u.y", "null-supplying side"},
        {"SELECT count(*) FROM HOP(t, ts, 5, 10) h FULL JOIN u ON h.x = u.y", "null-supplying side"},
        {"SELECT count(*) FROM u FULL JOIN HOP(t, ts, 5, 10) h ON h.x = u.y", "null-supplying side"},
    };
    for (const auto& [sql, error] : cases) {
        EXPECT_NE(BuildError(sql, tables).find(error), std::string::npos) << sql << ": " << BuildError(sql, tables);
    }
}

int main(int argc, char** argv) {
    ::testing::InitGoogleTest(&argc, argv);
    return RUN_ALL_TESTS();
}
