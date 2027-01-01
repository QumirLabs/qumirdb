#include <gtest/gtest.h>
#include "mock_source.h"
#include "sql_plan.h"

#include <qdb/exec/planner_helpers.h>
#include <qdb/io/synthetic/table.h>
#include <qdb/plan/ops/aggregate.h>
#include <qdb/plan/ops/filter.h>
#include <qdb/plan/ops/hop.h>
#include <qdb/plan/ops/join.h>
#include <qdb/plan/ops/source.h>
#include <qdb/plan/passes/hop_windows.h>
#include <qdb/plan/passes/unbound_vars.h>
#include <qdb/plan/pipeline.h>
#include <qdb/plan/plan_print.h>
#include <qdb/scheduler/lowering/plan_lowerer.h>
#include <qdb/scheduler/settings/settings.h>
#include <qdb/lang/sexp/parser.h>

#include <qumir/parser/core/lexer.h>
#include <qumir/parser/core/parser.h>

#include <algorithm>
#include <map>
#include <optional>
#include <sstream>
#include <string>
#include <tuple>
#include <utility>
#include <variant>
#include <vector>

using namespace NQdb;

namespace {

template <class T>
TMaybeOp<T> Find(const TOperatorPtr& op) {
    if (auto maybeFound = TMaybeOp<T>(op)) {
        return maybeFound;
    }
    for (const auto& child : op->Inputs()) {
        if (auto maybeFound = Find<T>(child)) {
            return maybeFound;
        }
    }
    return TMaybeOp<T>(nullptr);
}

template <class T>
void Collect(const TOperatorPtr& op, std::vector<TMaybeOp<T>>& out) {
    if (auto maybeFound = TMaybeOp<T>(op)) {
        out.push_back(maybeFound);
    }
    for (const auto& child : op->Inputs()) {
        Collect<T>(child, out);
    }
}

bool Reads(const TOperatorPtr& op, const ITable& table) {
    if (auto source = TMaybeOp<TSourceOperator>(op); source && source.Cast()->GetTable().get() == &table) {
        return true;
    }
    return std::ranges::any_of(op->Inputs(), [&](const TOperatorPtr& child) {
        return Reads(child, table);
    });
}

// The plan of `sql` after the optimizer.
TOperatorPtr OptimizedPlan(
    const std::string& sql, std::map<std::string, ITable*>& tables, TPlanPassOptions options = {})
{
    auto plan = TryBuildSqlPlan(sql, tables);
    EXPECT_TRUE(plan.has_value()) << sql << ": " << (plan ? "" : plan.error().ToString());
    if (!plan) {
        return nullptr;
    }
    options.Annotation = TestAnnotation();
    ApplyPlanPasses(TestTypes(), *plan, options);
    return *plan;
}

std::vector<std::string> ColumnNames(const IOperator& op) {
    std::vector<std::string> names;
    for (const auto& [name, _] : op.OutputColumns()->Fields) {
        names.push_back(BareColumnName(name));
    }
    return names;
}

NScheduler::TLoweredPlan Lowered(const TOperatorPtr& plan, NScheduler::EJoinTableKind table) {
    NScheduler::TSettings settings;
    settings.Join.Table = table;
    return NScheduler::LowerPlanToGraph(plan, SharedTestTypes(), settings, nullptr, TestAnnotation());
}

// The records of the tasks of `plan`, lowered on `table`, that run the kernel `name`.
std::vector<NScheduler::TKernelNode> KernelNodes(
    const TOperatorPtr& plan, NScheduler::EJoinTableKind table, std::string_view name)
{
    const auto lowered = Lowered(plan, table);
    std::vector<NScheduler::TKernelNode> nodes;
    for (const auto& spec : lowered.NodeSpecs) {
        const auto* node = spec ? std::get_if<NScheduler::TKernelNode>(&spec->Body) : nullptr;
        if (node && lowered.Kernels[node->Kernel.Index].Name == name) {
            nodes.push_back(*node);
        }
    }
    return nodes;
}

// The aggregates that end the pipelines of `plan`.
std::vector<TPipelineSink> PipelineSinks(const TOperatorPtr& plan) {
    std::vector<TPipelineSink> sinks;
    for (const auto& stage : Lowered(plan, NScheduler::EJoinTableKind::Row).ExecStages) {
        if (stage.Pipeline && stage.Pipeline->Sink) {
            sinks.push_back(*stage.Pipeline->Sink);
        }
    }
    return sinks;
}

// The records of the `T` tasks of `plan` lowered on `table`.
template <class T>
std::vector<T> LoweredNodes(const TOperatorPtr& plan, NScheduler::EJoinTableKind table) {
    const auto lowered = Lowered(plan, table);
    std::vector<T> nodes;
    for (const auto& spec : lowered.NodeSpecs) {
        if (const auto* node = spec ? std::get_if<T>(&spec->Body) : nullptr) {
            nodes.push_back(*node);
        }
    }
    return nodes;
}

std::string LoweringError(const TOperatorPtr& plan) {
    try {
        NScheduler::LowerPlanToGraph(plan, SharedTestTypes(), {}, nullptr, TestAnnotation());
    } catch (const NQumir::TError& error) {
        return error.ToString();
    }
    return "";
}

} // namespace

TEST(HopPlan, Structure) {
    NQdb::TMockSource t({"ts", "x"});
    std::map<std::string, ITable*> tables = {{"t", &t}};

    auto plan = TryBuildSqlPlan("SELECT x FROM HOP(t, ts, 5, 10, 2) AS h", tables);
    ASSERT_TRUE(plan.has_value()) << (plan ? "" : plan.error().ToString());

    auto maybeHop = Find<THopOperator>(*plan);
    ASSERT_TRUE(maybeHop);
    auto hop = maybeHop.Cast();
    EXPECT_EQ(hop->Slide(), 5u);
    EXPECT_EQ(hop->Size(), 10u);
    EXPECT_EQ(hop->Offset(), std::optional<uint64_t>(2));
    ASSERT_EQ(hop->OutputColumns()->Fields.size(), 3u);
    EXPECT_EQ(hop->OutputColumns()->Fields[2].first, THopOperator::WindowStartColumn);
}

TEST(HopPlan, OverSubquery) {
    NQdb::TMockSource t({"ts", "x"});
    std::map<std::string, ITable*> tables = {{"t", &t}};

    auto plan = TryBuildSqlPlan("SELECT x FROM HOP((SELECT ts, x FROM t), ts, 5, 10)", tables);
    ASSERT_TRUE(plan.has_value()) << (plan ? "" : plan.error().ToString());
    EXPECT_TRUE(Find<THopOperator>(*plan));
}

TEST(HopPlan, TableNamedHop) {
    NQdb::TMockSource hop({"x"});
    std::map<std::string, ITable*> tables = {{"hop", &hop}};

    auto plan = TryBuildSqlPlan("SELECT x FROM hop", tables);
    ASSERT_TRUE(plan.has_value()) << (plan ? "" : plan.error().ToString());
    EXPECT_FALSE(Find<THopOperator>(*plan));
}

TEST(HopPlan, PredicateOnInputColumnsGoesBelowHop) {
    NQdb::TMockSource t({"ts", "x"});
    std::map<std::string, ITable*> tables = {{"t", &t}};

    auto plan = OptimizedPlan("SELECT x FROM HOP(t, ts, 5, 10) WHERE x > 1 AND window_start > 3", tables);
    ASSERT_NE(plan, nullptr);

    const std::string windowStart(THopOperator::WindowStartColumn);
    auto maybeAbove = Find<TFilterOperator>(plan);
    ASSERT_TRUE(maybeAbove);
    auto above = maybeAbove.Cast();
    EXPECT_EQ(FindUnboundVars(above->Predicate()), std::unordered_set<std::string>{windowStart});
    auto maybeHop = TMaybeOp<THopOperator>(above->Input());
    ASSERT_TRUE(maybeHop);
    auto maybeBelow = TMaybeOp<TFilterOperator>(maybeHop.Cast()->Input());
    ASSERT_TRUE(maybeBelow);
    EXPECT_EQ(maybeBelow.Cast()->ComputeReferencedColumns(), std::unordered_set<std::string>{"t.x"});
}

TEST(HopPlan, PruningKeepsTheTimeColumn) {
    NQdb::TMockSource t({"ts", "x", "y"});
    std::map<std::string, ITable*> tables = {{"t", &t}};

    auto plan = OptimizedPlan("SELECT y FROM HOP(t, ts, 5, 10)", tables);
    ASSERT_NE(plan, nullptr);
    auto maybeSource = Find<TSourceOperator>(plan);
    ASSERT_TRUE(maybeSource);
    EXPECT_EQ(ColumnNames(*maybeSource.Cast()), (std::vector<std::string>{"ts", "y"}));
}

TEST(HopPlan, OutputsOnlyTheColumnsReadAboveIt) {
    NQdb::TMockSource t({"ts", "x", "y"});
    std::map<std::string, ITable*> tables = {{"t", &t}};

    // Nothing above reads the time column or the window start, so HOP outputs neither,
    // and no projection is left over it to drop them.
    auto plan = OptimizedPlan("SELECT y FROM HOP(t, ts, 5, 10)", tables);
    ASSERT_NE(plan, nullptr);
    auto maybeHop = Find<THopOperator>(plan);
    ASSERT_TRUE(maybeHop);
    auto hop = maybeHop.Cast();
    EXPECT_EQ(ColumnNames(*hop), std::vector<std::string>{"y"});
    ASSERT_EQ(plan->Inputs().size(), 1u);
    EXPECT_EQ(plan->Inputs().front().Get(), hop.Get());

    const auto nodes = LoweredNodes<NScheduler::THopNode>(plan, NScheduler::EJoinTableKind::Row);
    ASSERT_FALSE(nodes.empty());
    for (const auto& node : nodes) {
        ASSERT_EQ(node.Plan.Outputs.size(), 1u);
        EXPECT_NE(node.Plan.Outputs[0], node.Plan.TimeColumn);
        EXPECT_FALSE(node.Plan.WindowStart);
    }
}

TEST(HopPlan, NothingReadAboveKeepsTheTimeColumn) {
    NQdb::TMockSource e({"ts", "v", "x"});
    NSexp::TRelParserOptions options;
    options.SourceFactory = [&](std::string_view path, NQumir::TLocation) -> TOperatorPtr {
        return NQumir::MakeIntrusive<TSourceOperator>(TestTypes(), Borrow(e), std::string(path));
    };
    NQumir::NAst::NCore::TParser parser(TestTypes());
    for (auto& [name, parse] : NSexp::MakeRelParsers(std::move(options))) {
        parser.NodeParsers[name] = std::move(parse);
    }
    // Typing puts v back into the filter's output before the last pruning, so HOP's
    // output must follow what its input keeps, not what it had.
    std::istringstream text(
        "(rel project (rel hop (rel filter (rel source \"e\") (> v 12)) (time ts) (slide 5) (size 10)) (one 1))");
    NQumir::NAst::NCore::TTokenStream tokens(text);
    auto parsed = parser.Parse(tokens);
    ASSERT_TRUE(parsed.has_value()) << (parsed ? "" : parsed.error().ToString());
    auto plan = NQumir::StaticPointerCast<IOperator>(*parsed);
    ApplyPlanPasses(TestTypes(), plan, {.Annotation = TestAnnotation()});

    auto maybeHop = Find<THopOperator>(plan);
    ASSERT_TRUE(maybeHop);
    EXPECT_EQ(ColumnNames(*maybeHop.Cast()), std::vector<std::string>{"ts"});
    const auto nodes = LoweredNodes<NScheduler::THopNode>(plan, NScheduler::EJoinTableKind::Row);
    ASSERT_FALSE(nodes.empty());
    for (const auto& node : nodes) {
        EXPECT_EQ(node.Plan.Outputs, std::vector<int64_t>{node.Plan.TimeColumn});
        EXPECT_FALSE(node.Plan.WindowStart);
    }
}

TEST(HopPlan, RowEstimate) {
    NQdb::TNdvMockSource t({"ts", "x"}, {}, 1000, {500, 10});
    std::map<std::string, ITable*> tables = {{"t", &t}};

    // A row lies in size / slide = 2.5 windows on average.
    auto plan = OptimizedPlan("SELECT x FROM HOP(t, ts, 4, 10)", tables);
    ASSERT_NE(plan, nullptr);
    auto maybeHop = Find<THopOperator>(plan);
    ASSERT_TRUE(maybeHop);
    auto hop = maybeHop.Cast();
    ASSERT_NE(hop->Stats_, nullptr);
    EXPECT_EQ(hop->Stats_->RowCount, 2500u);
}

TEST(HopPlan, AggregateGroupsByWindowStart) {
    NQdb::TMockSource t({"ts", "x"});
    std::map<std::string, ITable*> tables = {{"t", &t}};

    auto plan = OptimizedPlan("SELECT x, count(*) AS c FROM HOP(t, ts, 5, 10) GROUP BY x", tables);
    ASSERT_NE(plan, nullptr);
    auto maybeAggregate = Find<TAggregateOperator>(plan);
    ASSERT_TRUE(maybeAggregate);
    EXPECT_EQ(maybeAggregate.Cast()->GroupKeys(),
        (std::vector<std::string>{THopOperator::WindowStartColumn, "t.x"}));
    // The window start is a key, but an output only when selected.
    EXPECT_EQ(ColumnNames(*plan), (std::vector<std::string>{"x", "c"}));
}

TEST(HopPlan, AggregateWithoutGroupByGivesRowPerWindow) {
    NQdb::TMockSource t({"ts", "x"});
    std::map<std::string, ITable*> tables = {{"t", &t}};

    // Through a derived table, a CTE, the two aggregates of COUNT(DISTINCT) and a HOP
    // whose columns are renamed apart from those of another FROM item.
    for (const std::string sql : {
        "SELECT count(*) FROM HOP(t, ts, 5, 10)",
        "SELECT count(*) FROM (SELECT x FROM HOP(t, ts, 5, 10)) s",
        "WITH w AS (SELECT x FROM HOP(t, ts, 5, 10)) SELECT count(*) FROM w",
        "SELECT count(DISTINCT x) FROM HOP(t, ts, 5, 10)",
        "SELECT count(*), sum(h.x) FROM (SELECT x FROM t), HOP((SELECT ts, x FROM t), ts, 5, 10) AS h",
    }) {
        auto plan = OptimizedPlan(sql, tables);
        ASSERT_NE(plan, nullptr);
        std::vector<TMaybeOp<TAggregateOperator>> aggregates;
        Collect(plan, aggregates);
        ASSERT_FALSE(aggregates.empty()) << sql;
        for (const auto& maybeAggregate : aggregates) {
            auto aggregate = maybeAggregate.Cast();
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
        auto maybeJoin = Find<TJoinOperator>(plan);
        ASSERT_TRUE(maybeJoin) << sql;
        EXPECT_EQ(maybeJoin.Cast()->Keys().size(), 1u) << sql;
        auto maybeAggregate = Find<TAggregateOperator>(plan);
        ASSERT_TRUE(maybeAggregate) << sql;
        EXPECT_EQ(maybeAggregate.Cast()->GroupKeys().front(), THopOperator::WindowStartColumn) << sql;
    }
}

TEST(HopPlan, RuntimeFilterReachesTheScanBelowHop) {
    NQdb::TNdvMockSource f({"ts", "k"}, {}, 1000000, {1000000, 1000});
    NQdb::TNdvMockSource d({"k", "v"}, {}, 1000, {1000, 10});
    std::map<std::string, ITable*> tables = {{"f", &f}, {"d", &d}};

    auto plan = TryBuildSqlPlan("SELECT d.v FROM HOP(f, ts, 5, 10) h JOIN d ON h.k = d.k WHERE d.v = 1", tables);
    ASSERT_TRUE(plan.has_value()) << (plan ? "" : plan.error().ToString());
    ApplyPlanPasses(TestTypes(), *plan, {.EnableCbo = false, .ForceRuntimeFilters = true, .Annotation = TestAnnotation()});
    auto maybeHop = Find<THopOperator>(*plan);
    ASSERT_TRUE(maybeHop);
    auto hop = maybeHop.Cast();
    EXPECT_TRUE(hop->RuntimeFilterUses.empty());
    auto maybeScan = Find<TSourceOperator>(hop);
    ASSERT_TRUE(maybeScan);
    auto scan = maybeScan.Cast();
    ASSERT_EQ(scan->RuntimeFilterUses.size(), 1u);
    EXPECT_EQ(scan->RuntimeFilterUses.front().ProbeKeys, std::vector<std::string>{"f.k"});
}

TEST(StreamPlan, Windowing) {
    NQdb::TMockSource s({"ts", "k"});
    s.Stream = true;
    NQdb::TMockSource t({"ts", "k", "v"});
    std::map<std::string, ITable*> tables = {{"s", &s}, {"t", &t}};

    using EWindows = TStreamProperty::EWindows;
    const std::vector<std::tuple<std::string, bool, EWindows>> cases = {
        {"SELECT v FROM t", false, EWindows::Rows},
        {"SELECT k FROM s WHERE k > 1", true, EWindows::Rows},
        {"SELECT t.v FROM s JOIN t ON s.k = t.k", true, EWindows::Rows},
        {"SELECT k FROM HOP(s, ts, 5, 10)", true, EWindows::Windowed},
        {"SELECT t.v FROM HOP(s, ts, 5, 10) h JOIN t ON h.k = t.k", true, EWindows::Windowed},
        {"SELECT window_start, count(*) FROM HOP(s, ts, 5, 10) GROUP BY window_start HAVING count(*) > 1",
            true, EWindows::Aggregated},
    };
    for (const auto& [sql, unbounded, windows] : cases) {
        auto plan = TryBuildSqlPlan(sql, tables);
        ASSERT_TRUE(plan.has_value()) << sql << ": " << plan.error().ToString();
        EXPECT_EQ(Windowing(*plan).Unbounded, unbounded) << sql;
        EXPECT_EQ(Windowing(*plan).Windows, windows) << sql;
    }
}

// A stream is never a build side, even the far smaller input, and runtime filters
// go from the tables into the stream.
TEST(StreamPlan, JoinBuildsTheTable) {
    NQdb::TNdvMockSource s({"ts", "k", "j"}, {}, 1000, {1000, 1000, 1000});
    s.Stream = true;
    NQdb::TNdvMockSource t({"k", "v"}, {}, 100000000, {1000, 10});
    NQdb::TNdvMockSource u({"j", "w"}, {}, 100000000, {1000, 10});
    std::map<std::string, ITable*> tables = {{"s", &s}, {"t", &t}, {"u", &u}};

    for (const std::string sql : {
        "SELECT t.v FROM s JOIN t ON s.k = t.k",
        "SELECT t.v FROM t JOIN s ON s.k = t.k",
        "SELECT t.v, u.w FROM s, t, u WHERE s.k = t.k AND s.j = u.j",
        "SELECT k FROM s WHERE k IN (SELECT k FROM t)",
        "SELECT t.v FROM HOP(s, ts, 5, 10) h JOIN t ON h.k = t.k",
    }) {
        for (const bool force : {false, true}) {
            auto plan = OptimizedPlan(sql, tables, {.ForceRuntimeFilters = force});
            ASSERT_NE(plan, nullptr);
            std::vector<TMaybeOp<TJoinOperator>> joins;
            Collect(plan, joins);
            ASSERT_FALSE(joins.empty()) << sql;
            for (const auto& maybeJoin : joins) {
                auto join = maybeJoin.Cast();
                for (const auto table : {NScheduler::EJoinTableKind::Row, NScheduler::EJoinTableKind::Symmetric}) {
                    const auto build = ChooseJoinBuildSide(*join, table);
                    ASSERT_NE(build, EJoinBuildSide::Auto) << sql;
                    EXPECT_FALSE(Reads(build == EJoinBuildSide::Left ? join->Left() : join->Right(), s)) << sql;
                }
            }
            if (force) {
                std::vector<TMaybeOp<TSourceOperator>> scans;
                Collect(plan, scans);
                EXPECT_TRUE(std::ranges::any_of(scans, [&](const TMaybeOp<TSourceOperator>& maybeScan) {
                    const auto scan = maybeScan.Cast();
                    return scan->GetTable().get() == &s && !scan->RuntimeFilterUses.empty();
                })) << sql;
            }
        }
    }
}

// EXPLAIN prints the side the lowering builds: the table, never the stream.
TEST(StreamPlan, ExplainShowsTheBuildSide) {
    NQdb::TNdvMockSource s({"ts", "k"}, {}, 1000, {1000, 1000});
    s.Stream = true;
    NQdb::TNdvMockSource t({"k", "v"}, {}, 100000000, {1000, 10});
    std::map<std::string, ITable*> tables = {{"s", &s}, {"t", &t}};

    for (const std::string sql : {
        "SELECT t.v FROM s JOIN t ON s.k = t.k",
        "SELECT t.v FROM t JOIN s ON s.k = t.k",
    }) {
        auto plan = OptimizedPlan(sql, tables);
        ASSERT_NE(plan, nullptr);
        auto maybeJoin = Find<TJoinOperator>(plan);
        ASSERT_TRUE(maybeJoin) << sql;
        auto join = maybeJoin.Cast();
        const std::string side = Reads(join->Left(), s) ? " build=right" : " build=left";
        EXPECT_NE(PlanLabel(join, NScheduler::EJoinTableKind::Row).find(side), std::string::npos) << sql;
    }
}

// The side follows the engine's join table: a LEFT join with a residual builds
// the smaller input on the row table and the preserved one on the symmetric one.
TEST(StreamPlan, ExplainBuildSideFollowsTheJoinTable) {
    NQdb::TNdvMockSource t({"k", "v"}, {}, 100000000, {1000, 10});
    NQdb::TNdvMockSource u({"k", "w"}, {}, 1000, {1000, 10});
    std::map<std::string, ITable*> tables = {{"t", &t}, {"u", &u}};

    auto plan = OptimizedPlan("SELECT t.v FROM t LEFT JOIN u ON t.k = u.k AND t.v < u.w", tables);
    ASSERT_NE(plan, nullptr);
    auto join = Find<TJoinOperator>(plan);
    ASSERT_TRUE(join);
    EXPECT_NE(PlanLabel(join.Cast(), NScheduler::EJoinTableKind::Row).find(" build=right"), std::string::npos);
    EXPECT_NE(PlanLabel(join.Cast(), NScheduler::EJoinTableKind::Symmetric).find(" build=left"), std::string::npos);
    EXPECT_EQ(PlanLabel(join.Cast()).find(" build="), std::string::npos);
}

TEST(StreamPlan, OuterJoinPreservesTheStream) {
    NQdb::TNdvMockSource s({"k"}, {}, 1000, {1000});
    s.Stream = true;
    NQdb::TNdvMockSource t({"k", "v"}, {}, 100000000, {1000, 10});
    std::map<std::string, ITable*> tables = {{"s", &s}, {"t", &t}};

    for (const std::string sql : {
        "SELECT t.v FROM s LEFT JOIN t ON s.k = t.k",
        "SELECT t.v FROM t RIGHT JOIN s ON s.k = t.k",
    }) {
        auto plan = OptimizedPlan(sql, tables);
        ASSERT_NE(plan, nullptr);
        auto maybeJoin = Find<TJoinOperator>(plan);
        ASSERT_TRUE(maybeJoin) << sql;
        auto join = maybeJoin.Cast();
        const auto build = ChooseJoinBuildSide(*join, NScheduler::EJoinTableKind::Row);
        ASSERT_NE(build, EJoinBuildSide::Auto) << sql;
        EXPECT_FALSE(Reads(build == EJoinBuildSide::Left ? join->Left() : join->Right(), s)) << sql;
    }
}

// A keyless inner join streams the stream and broadcasts the table, even the far larger one;
// the other keyless joins store their right input, so a stream there is refused.
TEST(StreamPlan, KeylessJoinStreamsTheStream) {
    NQdb::TNdvMockSource s({"k", "x"}, {}, 1000, {1000, 1000});
    s.Stream = true;
    NQdb::TNdvMockSource t({"k", "v"}, {}, 100000000, {100000000, 10});
    NQdb::TNdvMockSource u({"w"}, {}, 100000000, {10});
    std::map<std::string, ITable*> tables = {{"s", &s}, {"t", &t}, {"u", &u}};

    for (const std::string sql : {
        "SELECT s.k FROM t, s WHERE s.x < t.v",
        "SELECT t.v, u.w FROM s, t, u WHERE s.k = t.k",
    }) {
        auto plan = OptimizedPlan(sql, tables);
        ASSERT_NE(plan, nullptr);
        std::vector<TMaybeOp<TJoinOperator>> joins;
        Collect(plan, joins);
        std::optional<bool> streamRight;
        for (const auto& maybeJoin : joins) {
            auto join = maybeJoin.Cast();
            if (join->Keys().empty()) {
                streamRight = Reads(join->Right(), s);
            }
        }
        ASSERT_TRUE(streamRight) << sql;
        const auto nodes = KernelNodes(plan, NScheduler::EJoinTableKind::Row, "cross-join");
        ASSERT_FALSE(nodes.empty()) << sql;
        for (const auto& node : nodes) {
            // The first word is the streamed input.
            EXPECT_EQ(node.Kernel.Words.at(0), *streamRight) << sql;
        }
    }
    auto plan = OptimizedPlan("SELECT t.v FROM t RIGHT JOIN s ON s.x < t.v", tables);
    ASSERT_NE(plan, nullptr);
    EXPECT_NE(LoweringError(plan).find("a stream on the right of an outer, SEMI or ANTI join without equality keys"),
        std::string::npos) << LoweringError(plan);
}

// The symmetric table builds only the preserved side of an outer join, and runs the residual
// of an outer, SEMI or ANTI join only with it built, so a stream there takes the row table.
TEST(StreamPlan, OuterOrResidualJoinTakesTheRowTable) {
    NQdb::TNdvMockSource s({"k", "x"}, {}, 1000, {1000, 1000});
    s.Stream = true;
    NQdb::TNdvMockSource t({"k", "v"}, {}, 100000000, {1000, 10});
    std::map<std::string, ITable*> tables = {{"s", &s}, {"t", &t}};

    for (const std::string sql : {
        "SELECT t.v FROM s LEFT JOIN t ON s.k = t.k",
        "SELECT t.v FROM t RIGHT JOIN s ON s.k = t.k",
        "SELECT t.v FROM s LEFT JOIN t ON s.k = t.k AND s.x > t.v",
        "SELECT t.v FROM t RIGHT JOIN s ON s.k = t.k AND s.x > t.v",
        "SELECT k FROM s WHERE EXISTS (SELECT 1 FROM t WHERE t.k = s.k AND t.v < s.x)",
        "SELECT k FROM s WHERE NOT EXISTS (SELECT 1 FROM t WHERE t.k = s.k AND t.v < s.x)",
    }) {
        auto plan = OptimizedPlan(sql, tables);
        ASSERT_NE(plan, nullptr);
        const auto table = NScheduler::EJoinTableKind::Symmetric;
        EXPECT_TRUE(KernelNodes(plan, table, "join").empty()) << sql;
        EXPECT_FALSE(KernelNodes(plan, table, "row-join").empty()) << sql;
    }
}

// An aggregate over HOP over a stream ends in the windowed sink, with no partial phase and tables
// that start small whatever the estimates, and the scan reports the event time of HOP's column. Both
// take their caps of stream state from the settings.
TEST(StreamPlan, WindowedAggregateTakesTheEventTime) {
    NQdb::TNdvMockSource s({"ts", "k"}, {}, 100000000, {100000000, 100000000});
    s.Stream = true;
    std::map<std::string, ITable*> tables = {{"s", &s}};

    for (const std::string sql : {
        "SELECT window_start, k, count(*) FROM HOP(s, ts, 5, 10) GROUP BY window_start, k",
        "SELECT k, count(*) FROM HOP((SELECT ts AS time, k FROM s WHERE k > 0), time, 5, 10) GROUP BY k "
            "HAVING count(*) > 1",
    }) {
        auto plan = OptimizedPlan(sql, tables);
        ASSERT_NE(plan, nullptr);
        const auto scans = LoweredNodes<NScheduler::TParquetScanNode>(plan, NScheduler::EJoinTableKind::Row);
        ASSERT_FALSE(scans.empty()) << sql;
        for (const auto& scan : scans) {
            EXPECT_EQ(scan.EventTimeColumn, std::optional<std::string>("ts")) << sql;
            EXPECT_EQ(scan.MaxDedupKeys, NScheduler::TStreamSettings{}.MaxDedupKeys) << sql;
        }
        const auto sinks = PipelineSinks(plan);
        EXPECT_FALSE(sinks.empty()) << sql;
        for (const auto& sink : sinks) {
            ASSERT_TRUE(sink.Window) << sql;
            EXPECT_EQ(sink.Window->Width, 8) << sql;
            EXPECT_FALSE(sink.Partial) << sql;
            EXPECT_EQ(sink.Table.InitialCapacity, 8) << sql;
            EXPECT_EQ(sink.Window->MaxGroups, static_cast<int64_t>(NScheduler::TStreamSettings{}.MaxWindowGroups))
                << sql;
        }
    }
}

// The windowed aggregate takes `late` from the stream that HOP's time traces to, the one rule for
// every late row of the table: unset, fail with lateness 0 and drop above it.
TEST(StreamPlan, WindowedAggregateTakesTheLateOfItsStream) {
    const std::string sql = "SELECT window_start, count(*) FROM "
        "HOP((SELECT ts AS time FROM s), time, INTERVAL '1' SECOND, INTERVAL '1' SECOND) GROUP BY window_start";
    for (const auto& [keys, late] : std::vector<std::pair<std::string, ELateRows>>{
             {"", ELateRows::Fail},
             {"lateness = 5\n", ELateRows::Drop},
             {"late = drop\n", ELateRows::Drop},
             {"lateness = 5\nlate = fail\n", ELateRows::Fail},
         }) {
        const auto table = TSyntheticTable::Load(
            "[synthetic]\nrows = 10\nrate = 10\ntime = ts\ncolumns = k i64 0 9\n" + keys, "s").value();
        auto plan = BuildSqlPlan(sql, [&](NQumir::NAst::TTypeFactory& types, std::string_view)
            -> std::expected<TOperatorPtr, NQumir::TError>
        {
            return NQumir::MakeIntrusive<TSourceOperator>(types, table, "s");
        });
        ApplyPlanPasses(TestTypes(), plan, {.Annotation = TestAnnotation()});
        const auto sinks = PipelineSinks(plan);
        EXPECT_FALSE(sinks.empty()) << keys;
        for (const auto& sink : sinks) {
            ASSERT_TRUE(sink.Window) << keys;
            EXPECT_EQ(sink.Window->Late, late) << keys;
        }
    }
}

int main(int argc, char** argv) {
    ::testing::InitGoogleTest(&argc, argv);
    return RUN_ALL_TESTS();
}
