#include <gtest/gtest.h>
#include "mock_source.h"

#include <qumir/codegen/llvm/llvm_initializer.h>
#include <qumir/parser/core/lexer.h>
#include <qumir/parser/core/parser.h>
#include <qumir/parser/type.h>

#include "plan_runner.h"
#include "test_types.h"
#include "test_util.h"
#include <qdb/exec/runtime_filter.h>
#include <qdb/plan/ops/source.h>
#include <qdb/plan/ops/join.h>
#include <qdb/plan/ops/project.h>
#include <qdb/plan/ops/union.h>
#include <qdb/plan/passes/column_pruning.h>
#include <qdb/plan/passes/runtime_filters.h>
#include <qdb/plan/passes/typing.h>
#include <qdb/lang/sexp/parser.h>

#include <algorithm>
#include <functional>
#include <memory>
#include <sstream>
#include <string>
#include <tuple>
#include <unordered_map>
#include <utility>
#include <vector>

using namespace NQdb;
using namespace NQdb::NSexp;
using namespace NQumir::NAst::NCore;
using namespace NQumir::NAst;

namespace {

class TCountingFilterBindingFactory final : public IRuntimeFilterBindingFactory {
public:
    TCountingFilterBindingFactory(
        size_t maxKeys = TRuntimeFilter::DefaultMaxKeys,
        size_t bloomBytes = TRuntimeFilter::DefaultBloomBytes)
        : MaxKeys_(maxKeys), BloomBytes_(bloomBytes) {}

    TRuntimeFilterBinding Create(
        uint32_t id, size_t producerCount, size_t bloomBytes,
        std::shared_ptr<TRuntimeContext> runtimeContext) override {
        (void)id;
        ++Created;
        ProducerCount = producerCount;
        RequestedBloomBytes = bloomBytes;
        Filter = std::make_shared<TRuntimeFilter>(std::move(runtimeContext),
            /*cacheBytes=*/TRuntimeFilter::DefaultBloomBytes, MaxKeys_, BloomBytes_);
        Filter->SetProducerCount(producerCount);
        return {.Producer = Filter, .Probe = Filter};
    }

    size_t Created = 0;
    size_t ProducerCount = 0;
    size_t RequestedBloomBytes = 0;
    std::shared_ptr<TRuntimeFilter> Filter;

private:
    size_t MaxKeys_;
    size_t BloomBytes_;
};

std::unique_ptr<TTestRuntime> PlanJoinWithSources(
    const std::string& sexp,
    const std::function<ITable*(std::string_view)>& sourceLookup,
    NScheduler::TSettings settings = {},
    std::shared_ptr<IRuntimeFilterBindingFactory> filterBindings = nullptr,
    std::function<void(const TOperatorPtr&)> configure = {})
{
    TRelParserOptions opts;
    opts.SourceFactory = [&](std::string_view path, NQumir::TLocation)
        -> TOperatorPtr {
        auto* source = sourceLookup(path);
        return source
            ? NQumir::MakeIntrusive<TSourceOperator>(TestTypes(), Borrow(*source), std::string(path))
            : nullptr;
    };
    TParser parser(TestTypes());
    for (auto& [name, fn] : MakeRelParsers(std::move(opts))) {
        parser.NodeParsers[name] = std::move(fn);
    }
    std::istringstream in(sexp);
    TTokenStream ts(in);
    auto parsed = parser.Parse(ts);
    if (!parsed) {
        throw std::runtime_error(parsed.error().ToString());
    }
    auto root = NQumir::StaticPointerCast<IOperator>(*parsed);
    AnnotateTypes(TestTypes(), root, TestAnnotation());
    ApplyColumnPruning(TestTypes(), root);
    if (configure) {
        configure(root);
    }
    return RunPlan(root, settings, nullptr, std::move(filterBindings));
}

// Parses `sexp`, wiring "L" -> left source, anything else -> right source, then
// runs the full logical pipeline + physical planner.
std::unique_ptr<TTestRuntime> PlanJoin(
    const std::string& sexp,
    ITable& left,
    ITable& right,
    NScheduler::TSettings schedulerSettings = {},
    std::shared_ptr<IRuntimeFilterBindingFactory> filterBindings = nullptr)
{
    return PlanJoinWithSources(sexp,
        [&](std::string_view path) -> ITable* {
            return path == "L" ? &left : &right;
        }, schedulerSettings, std::move(filterBindings));
}

std::unique_ptr<TTestRuntime> PlanJoin3(
    const std::string& sexp,
    ITable& left,
    ITable& right,
    ITable& third)
{
    return PlanJoinWithSources(sexp, [&](std::string_view path) -> ITable* {
        if (path == "L") {
            return &left;
        }
        if (path == "R") {
            return &right;
        }
        return &third;
    });
}

std::unique_ptr<TTestRuntime> PlanJoinMany(
    const std::string& sexp,
    const std::unordered_map<std::string, ITable*>& sources,
    NScheduler::TSettings settings,
    std::shared_ptr<IRuntimeFilterBindingFactory> filterBindings,
    std::function<void(const TOperatorPtr&)> configure = {})
{
    return PlanJoinWithSources(sexp,
        [&](std::string_view path) -> ITable* {
            auto it = sources.find(std::string(path));
            return it == sources.end() ? nullptr : it->second;
        }, settings, std::move(filterBindings), std::move(configure));
}

// The rows (lk, lv, rk, rv) of a join, sorted.
using TJoined = TRowsOf<int64_t, int64_t, int64_t, int64_t>;

TJoined Joined(TTestRuntime& plan)
{
    return SortedRows<int64_t, int64_t, int64_t, int64_t>(plan.TakeOutputs());
}

// One i64 column of every row the plan produces, sorted.
TRowsOf<int64_t> Column(TTestRuntime& plan, int column)
{
    return SortedRows<int64_t>(plan.TakeOutputs(), {column});
}

} // namespace

TEST(JoinPlanner, InnerJoinE2E) {
    TMockTable left({"lk", "lv"}, TBatch(I64({1, 2, 1}), I64({10, 20, 30})));
    TMockTable right({"rk", "rv"}, TBatch(I64({1, 1, 3}), I64({100, 200, 300})));

    auto plan = PlanJoin(
        "(rel join (rel source \"L\") (rel source \"R\") ((lk rk)) (inner))",
        left, right);

    EXPECT_EQ(Joined(*plan), (TJoined{{1, 10, 1, 100}, {1, 10, 1, 200}, {1, 30, 1, 100}, {1, 30, 1, 200}}));
}

TEST(JoinPlanner, InnerJoinHonorsLeftSelection) {
    TMockTable left({"lk", "lv"}, TBatch(I64({1, 2, 3, 4}), I64({10, 20, 30, 40})).Select({1, 0, 1, 0}));
    TMockTable right({"rk", "rv"}, TBatch(I64({1, 2, 3, 4}), I64({100, 200, 300, 400})));

    auto plan = PlanJoin(R"qdb(
(rel join (rel source "L") (rel source "R") ((lk rk)) (inner))
)qdb", left, right);

    EXPECT_EQ(Joined(*plan), (TJoined{{1, 10, 1, 100}, {3, 30, 3, 300}}));
}

TEST(JoinPlanner, InnerJoinResidualHonorsLeftSelection) {
    TMockTable left({"lk", "lv"}, TBatch(I64({1, 1, 1, 1}), I64({2, 1, 4, 3})).Select({1, 0, 0, 1}));
    TMockTable right({"rk", "rv"}, TBatch(I64({1, 1, 1, 1}), I64({1, 2, 3, 4})));

    auto plan = PlanJoin(R"qdb(
(rel join (rel source "L") (rel source "R") ((lk rk)) (inner) (residual (== lv (+ rv 1))))
)qdb", left, right);

    EXPECT_EQ(Joined(*plan), (TJoined{{1, 2, 1, 1}, {1, 3, 1, 2}}));
}

TEST(JoinPlanner, ChainedInnerJoinResidualHonorsLeftSelection) {
    TMockTable left({"lk", "lv"}, TBatch(I64({1, 1, 1, 1}), I64({2, 1, 4, 3})).Select({1, 0, 0, 1}));
    TMockTable right({"rk", "rv"}, TBatch(I64({1, 1, 1, 1}), I64({1, 2, 3, 4})));
    TMockTable third({"sk", "sv"}, TBatch(I64({1, 1, 1, 1}), I64({1, 2, 3, 4})));

    auto plan = PlanJoin3(R"qdb(
(rel join
  (rel join (rel source "L") (rel source "R") ((lk rk)) (inner) (residual (== lv (+ rv 1))))
  (rel source "S")
  ((lk sk))
  (inner)
  (residual (== lv (- sv 1))))
)qdb", left, right, third);

    EXPECT_EQ((SortedRows<int64_t, int64_t, int64_t, int64_t, int64_t, int64_t>(plan->TakeOutputs())),
        (TRowsOf<int64_t, int64_t, int64_t, int64_t, int64_t, int64_t>{{1, 2, 1, 1, 1, 3}, {1, 3, 1, 2, 1, 4}}));
}

TEST(JoinPlanner, CrossJoinE2E) {
    TMockTable left({"lk", "lv"}, TBatch(I64({1, 2}), I64({10, 20})));
    TMockTable right({"rk", "rv"}, TBatch(I64({7, 8}), I64({70, 80})));

    auto plan = PlanJoin(
        "(rel join (rel source \"L\") (rel source \"R\") () (inner))",
        left, right);

    EXPECT_EQ(Joined(*plan), (TJoined{{1, 10, 7, 70}, {1, 10, 8, 80}, {2, 20, 7, 70}, {2, 20, 8, 80}}));
}

TEST(JoinPlanner, CrossJoinResidualSupportsRightGroupKeys) {
    for (auto mode : {NScheduler::EExecutionMode::SingleThreadedScheduler,
                      NScheduler::EExecutionMode::ThreadedScheduler}) {
        SCOPED_TRACE(static_cast<int>(mode));
        TMockTable left({"lk", "lv"}, TBatch(I64({1, 2, 3}), I64({10, 20, 30})));
        TMockTable right({"rk", "rv"}, TBatch(I64({7, 8, 9}), I64({15, 25, 25})));
        NScheduler::TSettings settings;
        settings.Scheduler.Mode = mode;
        settings.Scheduler.WorkerCount = 2;

        auto plan = PlanJoin(R"qdb(
(rel aggregate
  (rel join (rel source "L") (rel source "R") () (inner) (residual (> rv lv)))
  (keys rv) (agg n count) (agg total sum lv))
)qdb", left, right, settings);

        EXPECT_EQ((SortedRows<int64_t, int64_t, int64_t>(plan->TakeOutputs())),
            (TRowsOf<int64_t, int64_t, int64_t>{{15, 1, 10}, {25, 4, 60}}));
    }
}

TEST(JoinPlanner, SchedulerThreadedInnerJoinE2E) {
    TMockTable left({"lk", "lv"}, TBatch(I64({1, 2, 1, 3}), I64({10, 20, 30, 40})));
    TMockTable right({"rk", "rv"}, TBatch(I64({1, 1, 3, 4}), I64({100, 200, 300, 400})));
    NScheduler::TSettings settings;
    settings.Scheduler.Mode = NScheduler::EExecutionMode::ThreadedScheduler;
    settings.Scheduler.WorkerCount = 2;

    auto plan = PlanJoin(
        "(rel join (rel source \"L\") (rel source \"R\") ((lk rk)) (inner))",
        left,
        right,
        settings);

    EXPECT_EQ(Joined(*plan),
        (TJoined{{1, 10, 1, 100}, {1, 10, 1, 200}, {1, 30, 1, 100}, {1, 30, 1, 200}, {3, 40, 3, 300}}));
}

TEST(JoinPlanner, RuntimeFilterBindingKeepsThreadedJoinResult) {
    TMockTable left({"lk", "lv"}, TBatch(I64({1, 2, 3}), I64({10, 20, 30})));
    TMockTable right({"rk", "rv"}, TBatch(I64({1}), I64({100})));
    NScheduler::TSettings settings;
    settings.Scheduler.Mode = NScheduler::EExecutionMode::ThreadedScheduler;
    settings.Scheduler.WorkerCount = 2;
    settings.HashShuffle.PartitionCount = 2;
    settings.HashShuffle.MaxPartitionCount = 2;

    auto plan = PlanJoin(
        "(rel join (rel source \"L\") (rel source \"R\") "
        "((lk rk)) (inner) (emit-filter 7 right))",
        left, right, settings);

    EXPECT_EQ(Joined(*plan), (TJoined{{1, 10, 1, 100}}));
}

TEST(JoinPlanner, RuntimeFilterRejectsRowsWithOneLanePerSide) {
    for (auto mode : {NScheduler::EExecutionMode::SingleThreadedScheduler,
             NScheduler::EExecutionMode::ThreadedScheduler}) {
        SCOPED_TRACE(static_cast<int>(mode));
        TMockTable left({"lk", "lv"}, TBatch(I64({1, 2, 3}), I64({10, 20, 30})));
        TMockTable right({"rk", "rv"}, TBatch(I64({1}), I64({100})));
        auto bindings = std::make_shared<TCountingFilterBindingFactory>();
        NScheduler::TSettings settings;
        settings.Scheduler.Mode = mode;
        settings.Scheduler.WorkerCount = 2;

        auto plan = PlanJoin(
            "(rel join (rel source \"L\") (rel source \"R\") "
            "((lk rk)) (inner) (emit-filter 7 right))",
            left, right, settings, bindings);

        EXPECT_EQ(Column(*plan, 0), (TRowsOf<int64_t>{{1}}));
        ASSERT_EQ(bindings->Created, 1u);
        ASSERT_TRUE(bindings->Filter);
        EXPECT_EQ(bindings->Filter->StatsSnapshot().ProbeRows, 3u);
        EXPECT_EQ(bindings->Filter->StatsSnapshot().RejectedRows, 2u);
        EXPECT_EQ(bindings->Filter->StatsSnapshot().SkippedProbeRows, 0u);
    }
}

TEST(JoinPlanner, LeftBuildRuntimeFilterPreservesSemiAndAntiMatches) {
    for (const auto& [clauses, expected] : {
             std::pair{"(left_semi)", TRowsOf<int64_t>{{10}, {30}}},
             std::pair{"(left_semi) (residual (< lv rv))", TRowsOf<int64_t>{{10}}},
             std::pair{"(left_anti) (residual (< lv rv))", TRowsOf<int64_t>{{20}, {30}, {40}}}}) {
        SCOPED_TRACE(clauses);
        TMockTable left({"lk", "lv"}, TBatch(I64({1, 2, 1, 1}).Null({3}), I64({10, 20, 30, 40})));
        TMockTable right({"rk", "rv"}, TBatch(I64({1, 1, 3, 2}).Null({3}), I64({25, 25, 300, 200})));
        auto bindings = std::make_shared<TCountingFilterBindingFactory>();
        NScheduler::TSettings settings;
        settings.Scheduler.Mode = NScheduler::EExecutionMode::ThreadedScheduler;
        settings.Scheduler.WorkerCount = 2;
        settings.Queue.RowsetCapacityPerLane = 1;
        settings.HashShuffle.PartitionCount = 2;

        auto plan = PlanJoin(
            "(rel join (rel source \"L\") (rel source \"R\") ((lk rk)) "
                + std::string(clauses) + " (emit-filter 7 left))",
            left, right, settings, bindings);

        EXPECT_EQ(Column(*plan, 1), expected);
        ASSERT_TRUE(bindings->Filter);
        EXPECT_EQ(bindings->Filter->StatsSnapshot().ProbeRows, 4u);
        EXPECT_GE(bindings->Filter->StatsSnapshot().RejectedRows, 1u);
    }
}

TEST(JoinPlanner, LeftOuterRuntimeFilterPreservesUnmatchedRows) {
    for (auto mode : {NScheduler::EExecutionMode::SingleThreadedScheduler,
             NScheduler::EExecutionMode::ThreadedScheduler}) {
        SCOPED_TRACE(static_cast<int>(mode));
        TMockTable left({"lk", "lv"}, TBatch(I64({1, 2, 4}), I64({10, 20, 40})));
        TMockTable right({"rk", "rv"}, TBatch(I64({1, 9000}), I64({100, 900})), TBatch(I64({1, 9001}), I64({101, 901})));
        auto bindings = std::make_shared<TCountingFilterBindingFactory>();
        NScheduler::TSettings settings;
        settings.Scheduler.Mode = mode;
        settings.Scheduler.WorkerCount = 2;
        settings.Queue.RowsetCapacityPerLane = 1;
        settings.HashShuffle.PartitionCount = 2;
        settings.HashShuffle.MaxPartitionCount = 2;

        auto plan = PlanJoin(
            "(rel join (rel source \"L\") (rel source \"R\") "
            "((lk rk)) (left) (emit-filter 7 left))",
            left, right, settings, bindings);

        EXPECT_EQ((SortedRows<int64_t, int64_t>(plan->TakeOutputs(), {0, 2})),
            (TRowsOf<int64_t, int64_t>{{1, 1}, {1, 1}, {2, std::nullopt}, {4, std::nullopt}}));
        ASSERT_TRUE(bindings->Filter);
        EXPECT_EQ(bindings->Filter->StatsSnapshot().ProbeRows, 4u);
        EXPECT_EQ(bindings->Filter->StatsSnapshot().RejectedRows, 2u);
    }
}

TEST(JoinPlanner, OneRuntimeFilterServesTwoLeftJoinInputs) {
    for (auto mode : {NScheduler::EExecutionMode::SingleThreadedScheduler,
             NScheduler::EExecutionMode::ThreadedScheduler}) {
        SCOPED_TRACE(static_cast<int>(mode));
        TMockTable left({"lk", "lv"}, TBatch(I64({1, 2, 4}), I64({10, 20, 40})));
        TMockTable middle({"rk", "rv"}, TBatch(I64({1, 9000}), I64({100, 900})));
        TMockTable third({"ck", "cv"}, TBatch(I64({1, 2, 9001}), I64({1000, 2000, 9000})));
        auto bindings = std::make_shared<TCountingFilterBindingFactory>();
        NScheduler::TSettings settings;
        settings.Scheduler.Mode = mode;
        settings.Scheduler.WorkerCount = 2;
        settings.Queue.RowsetCapacityPerLane = 1;
        settings.HashShuffle.PartitionCount = 2;
        settings.HashShuffle.MaxPartitionCount = 2;

        auto plan = PlanJoinMany(
            "(rel join "
            "(rel join (rel source \"L\") (rel source \"R\") "
            "((lk rk)) (left) (emit-filter 7 left)) "
            "(rel source \"C\") ((lk ck)) (left))",
            {{"L", &left}, {"R", &middle}, {"C", &third}},
            settings, bindings,
            [](const TOperatorPtr& root) {
                auto& outer = static_cast<TJoinOperator&>(*root);
                outer.Right()->RuntimeFilterUses.push_back(
                    {.Id = 7, .ProbeKeys = {"ck"}});
                PlaceRuntimeFilterConsumers(root);
            });

        EXPECT_EQ((SortedRows<int64_t, int64_t, int64_t>(plan->TakeOutputs(), {0, 2, 4})),
            (TRowsOf<int64_t, int64_t, int64_t>{
                {1, 1, 1}, {2, std::nullopt, 2}, {4, std::nullopt, std::nullopt}}));
        ASSERT_EQ(bindings->Created, 1u);
        ASSERT_TRUE(bindings->Filter);
        EXPECT_EQ(bindings->Filter->StatsSnapshot().ProbeRows, 5u);
        EXPECT_EQ(bindings->Filter->StatsSnapshot().RejectedRows, 2u);
    }
}

TEST(JoinPlanner, LeftOuterRuntimeFilterRunsBeforeGroupedAggregate) {
    for (auto mode : {NScheduler::EExecutionMode::SingleThreadedScheduler,
             NScheduler::EExecutionMode::ThreadedScheduler}) {
        SCOPED_TRACE(static_cast<int>(mode));
        TMockTable left({"lk", "lv"}, TBatch(I64({1, 4}), I64({10, 40})));
        TMockTable right({"rk", "rv"}, TBatch(I64({1, 1, 3, 3}), I64({10, 20, 30, 40})));
        auto bindings = std::make_shared<TCountingFilterBindingFactory>();
        NScheduler::TSettings settings;
        settings.Scheduler.Mode = mode;
        settings.Scheduler.WorkerCount = 2;
        settings.Queue.RowsetCapacityPerLane = 1;
        settings.HashShuffle.PartitionCount = 2;
        settings.HashShuffle.MaxPartitionCount = 2;

        auto plan = PlanJoin(
            "(rel join (rel source \"L\") "
            "(rel aggregate (rel source \"R\") (keys rk) (agg total sum rv)) "
            "((lk rk)) (left) (emit-filter 8 left))",
            left, right, settings, bindings);

        EXPECT_EQ((SortedRows<int64_t, int64_t, int64_t>(plan->TakeOutputs(), {0, 2, 3})),
            (TRowsOf<int64_t, int64_t, int64_t>{{1, 1, 30}, {4, std::nullopt, std::nullopt}}));
        ASSERT_TRUE(bindings->Filter);
        EXPECT_EQ(bindings->Filter->StatsSnapshot().ProbeRows, 4u);
        EXPECT_EQ(bindings->Filter->StatsSnapshot().RejectedRows, 2u);
    }
}

TEST(JoinPlanner, RuntimeFilterAtSourceComposesWithStaticFilter) {
    TMockTable left({"lk", "lv"}, TBatch(I64({1, 2, 3}), I64({20, 20, 5})));
    TMockTable right({"rk", "rv"}, TBatch(I64({1}), I64({100})));
    auto bindings = std::make_shared<TCountingFilterBindingFactory>();
    NScheduler::TSettings settings;
    settings.Scheduler.Mode = NScheduler::EExecutionMode::ThreadedScheduler;
    settings.Scheduler.WorkerCount = 2;

    auto plan = PlanJoin(
        "(rel join (rel filter (rel source \"L\") (> lv 10)) "
        "(rel source \"R\") ((lk rk)) (inner) (emit-filter 7 right))",
        left, right, settings, bindings);

    EXPECT_EQ(Column(*plan, 0), (TRowsOf<int64_t>{{1}}));
    ASSERT_TRUE(bindings->Filter);
    EXPECT_EQ(bindings->Filter->StatsSnapshot().ProbeRows, 3u);
    EXPECT_EQ(bindings->Filter->StatsSnapshot().RejectedRows, 2u);
    EXPECT_EQ(bindings->Filter->StatsSnapshot().SkippedProbeRows, 0u);
}

TEST(JoinPlanner, RuntimeFilterCrossesOnlyDirectProjectKeyLineage) {
    for (const auto& [expression, reachesSource] :
         {std::pair{"lk", true}, std::pair{"(+ lk 0)", false}}) {
        SCOPED_TRACE(expression);
        TMockTable left({"lk", "lv"}, TBatch(I64({1, 2, 3}), I64({10, 20, 30})));
        TMockTable right({"rk", "rv"}, TBatch(I64({1}), I64({100})));
        auto source = NQumir::MakeIntrusive<TSourceOperator>(TestTypes(), Borrow(left), "L");
        auto projected = MakeProject(TestTypes(), source,
            {{"lv", "lv"}, {"alias_key", expression}});
        ASSERT_TRUE(projected);
        auto join = NQumir::MakeIntrusive<TJoinOperator>(TestTypes(), *projected,
            NQumir::MakeIntrusive<TSourceOperator>(TestTypes(), Borrow(right), "R"),
            std::vector<TJoinKey>{{"alias_key", "rk"}},
            EJoinType::Inner, nullptr);
        join->MutableRuntimeFilter() = TRuntimeFilterSpec{
            .Id = 7, .BuildSide = EJoinFilterSide::Right};
        TOperatorPtr root = join;
        AnnotateTypes(TestTypes(), root, TestAnnotation());
        PlaceRuntimeFilterConsumers(root);

        ASSERT_EQ(source->RuntimeFilterUses.size(), reachesSource ? 1u : 0u);
        ASSERT_EQ((*projected)->RuntimeFilterUses.size(), reachesSource ? 0u : 1u);
        const auto& use = reachesSource
            ? source->RuntimeFilterUses.front()
            : (*projected)->RuntimeFilterUses.front();
        EXPECT_EQ(use.ProbeKeys,
            (std::vector<std::string>{reachesSource ? "lk" : "alias_key"}));

        auto bindings = std::make_shared<TCountingFilterBindingFactory>();
        auto plan = RunPlan(root, {}, nullptr, bindings);
        EXPECT_EQ(Column(*plan, 1), (TRowsOf<int64_t>{{1}}));
        ASSERT_TRUE(bindings->Filter);
        EXPECT_EQ(bindings->Filter->StatsSnapshot().ProbeRows, 3u);
        EXPECT_EQ(bindings->Filter->StatsSnapshot().RejectedRows, 2u);
    }
}

TEST(JoinPlanner, RuntimeFilterTaskDropsEntireBatch) {
    for (auto mode : {NScheduler::EExecutionMode::SingleThreadedScheduler,
             NScheduler::EExecutionMode::ThreadedScheduler}) {
        SCOPED_TRACE(static_cast<int>(mode));
        TMockTable left({"lk", "lv"}, TBatch(I64({2, 3}), I64({20, 30})));
        TMockTable right({"rk", "rv"}, TBatch(I64({1}), I64({100})));
        auto bindings = std::make_shared<TCountingFilterBindingFactory>();
        NScheduler::TSettings settings;
        settings.Scheduler.Mode = mode;
        settings.Scheduler.WorkerCount = 2;
        auto plan = PlanJoin(
            "(rel join (rel source \"L\") (rel source \"R\") "
            "((lk rk)) (inner) (emit-filter 7 right))",
            left, right, settings, bindings);

        EXPECT_TRUE(plan->TakeOutputs().empty());
        ASSERT_TRUE(bindings->Filter);
        EXPECT_EQ(bindings->Filter->StatsSnapshot().ProbeRows, 2u);
        EXPECT_EQ(bindings->Filter->StatsSnapshot().RejectedRows, 2u);
    }
}

TEST(JoinPlanner, RuntimeFilterMergesTwoBuildLanesBeforeProbing) {
    TMockTable left1({"lk", "lv"}, TBatch(I64({1, 2}), I64({10, 20})));
    TMockTable left2({"lk", "lv"}, TBatch(I64({3, 4}), I64({30, 40})));
    TMockTable right1({"rk", "rv"}, TBatch(I64({1}), I64({100})));
    TMockTable right2({"rk", "rv"}, TBatch(I64({3}), I64({300})));
    const std::unordered_map<std::string, ITable*> sources{
        {"L1", &left1}, {"L2", &left2},
        {"R1", &right1}, {"R2", &right2},
    };
    NScheduler::TSettings settings;
    settings.Scheduler.Mode = NScheduler::EExecutionMode::ThreadedScheduler;
    settings.Scheduler.WorkerCount = 4;
    settings.HashShuffle.PartitionCount = 2;
    settings.HashShuffle.MaxPartitionCount = 2;
    auto bindings = std::make_shared<TCountingFilterBindingFactory>(
        /*maxKeys=*/1, /*bloomBytes=*/512);

    auto plan = PlanJoinMany(
        "(rel join "
        "(rel union-all (rel source \"L1\") (rel source \"L2\")) "
        "(rel union-all (rel source \"R1\") (rel source \"R2\")) "
        "((lk rk)) (inner) (emit-filter 7 right))",
        sources, settings, bindings);

    EXPECT_EQ(Column(*plan, 0), (TRowsOf<int64_t>{{1}, {3}}));
    EXPECT_EQ(bindings->Created, 1u);
    EXPECT_EQ(bindings->ProducerCount, 2u);
    ASSERT_TRUE(bindings->Filter);
    EXPECT_TRUE(bindings->Filter->UsesBloom());
    EXPECT_EQ(bindings->Filter->StatsSnapshot().ProbeRows, 4u);
    EXPECT_EQ(bindings->Filter->StatsSnapshot().RejectedRows, 2u);
}

// The lanes share one Bloom filter, so its size follows the build estimate and
// not the lane count (#232). Split per lane, 64 lanes left 1 MiB for q9's
// 4.35M-row build, which saturates it.
TEST(JoinPlanner, RuntimeFilterBloomSizeDoesNotShrinkWithBuildLanes) {
    constexpr size_t Lanes = 64;
    TMockTable left({"lk", "lv"}, TBatch(I64({1, 2, 3, 4}), I64({10, 20, 30, 40})));
    std::vector<std::unique_ptr<TMockTable>> rights;
    std::unordered_map<std::string, ITable*> sources{{"L", &left}};
    std::string build = "(rel union-all";
    for (size_t lane = 0; lane < Lanes; ++lane) {
        rights.push_back(std::make_unique<TMockTable>(std::vector<std::string>{"rk", "rv"},
            TBatch(I64({lane % 2 ? 1 : 3}), I64({static_cast<int64_t>(lane)}))));
        const auto name = "R" + std::to_string(lane);
        sources.emplace(name, rights.back().get());
        build += " (rel source \"" + name + "\")";
    }
    build += ")";
    NScheduler::TSettings settings;
    settings.Scheduler.Mode = NScheduler::EExecutionMode::ThreadedScheduler;
    settings.Scheduler.WorkerCount = 4;
    settings.HashShuffle.PartitionCount = 2;
    settings.HashShuffle.MaxPartitionCount = 2;
    auto bindings = std::make_shared<TCountingFilterBindingFactory>();

    auto plan = PlanJoinMany(
        "(rel join (rel source \"L\") " + build + " ((lk rk)) (inner) (emit-filter 7 right))",
        sources, settings, bindings, [](const TOperatorPtr& root) {
            auto stats = std::make_shared<TStats>();
            stats->RowCount = 4'350'000;
            TMaybeOp<TJoinOperator>(root).Cast()->Right()->Stats_ = std::move(stats);
        });

    EXPECT_EQ(Joined(*plan).size(), Lanes);
    EXPECT_EQ(bindings->ProducerCount, Lanes);
    EXPECT_EQ(bindings->RequestedBloomBytes, size_t{8} << 20);
    EXPECT_EQ(bindings->Filter->StatsSnapshot().RejectedRows, 2u);
}

TEST(JoinPlanner, RuntimeFilterUsesEachUnionBranchKeyName) {
    TMockTable left1({"lv", "lk"}, TBatch(I64({10, 20}), I64({1, 2})));
    TMockTable left2({"alternate_v", "alternate_k"}, TBatch(I64({30, 40}), I64({3, 4})));
    TMockTable left3({"raw_k", "raw_v"}, TBatch(I64({5, 6}), I64({50, 60})));
    TMockTable right({"rk", "rv"}, TBatch(I64({1, 3, 5}), I64({100, 300, 500})));
    auto first = NQumir::MakeIntrusive<TSourceOperator>(TestTypes(), Borrow(left1), "L1");
    auto second = NQumir::MakeIntrusive<TSourceOperator>(TestTypes(), Borrow(left2), "L2");
    auto third = NQumir::MakeIntrusive<TSourceOperator>(TestTypes(), Borrow(left3), "L3");
    auto computed = MakeProject(TestTypes(), third,
        {{"raw_v", "raw_v"}, {"computed_k", "(+ raw_k 0)"}});
    ASSERT_TRUE(computed);
    auto unionAll = NQumir::MakeIntrusive<TUnionAllOperator>(TestTypes(),
        std::vector<TOperatorPtr>{first, second, *computed});
    auto join = NQumir::MakeIntrusive<TJoinOperator>(TestTypes(), unionAll,
        NQumir::MakeIntrusive<TSourceOperator>(TestTypes(), Borrow(right), "R"),
        std::vector<TJoinKey>{{"lk", "rk"}}, EJoinType::Inner, nullptr);
    join->MutableRuntimeFilter() = TRuntimeFilterSpec{
        .Id = 7, .BuildSide = EJoinFilterSide::Right};
    TOperatorPtr root = join;
    AnnotateTypes(TestTypes(), root, TestAnnotation());
    PlaceRuntimeFilterConsumers(root);

    ASSERT_TRUE(unionAll->RuntimeFilterUses.empty());
    ASSERT_EQ(first->RuntimeFilterUses.size(), 1u);
    ASSERT_EQ(second->RuntimeFilterUses.size(), 1u);
    ASSERT_EQ((*computed)->RuntimeFilterUses.size(), 1u);
    EXPECT_TRUE(third->RuntimeFilterUses.empty());
    EXPECT_EQ(first->RuntimeFilterUses[0].ProbeKeys,
        (std::vector<std::string>{"lk"}));
    EXPECT_EQ(second->RuntimeFilterUses[0].ProbeKeys,
        (std::vector<std::string>{"alternate_k"}));
    EXPECT_EQ((*computed)->RuntimeFilterUses[0].ProbeKeys,
        (std::vector<std::string>{"computed_k"}));

    NScheduler::TSettings settings;
    settings.Scheduler.Mode = NScheduler::EExecutionMode::ThreadedScheduler;
    settings.Scheduler.WorkerCount = 4;
    settings.HashShuffle.PartitionCount = 2;
    settings.HashShuffle.MaxPartitionCount = 2;
    auto bindings = std::make_shared<TCountingFilterBindingFactory>();
    auto plan = RunPlan(root, settings, nullptr, bindings);
    EXPECT_EQ(Column(*plan, 1), (TRowsOf<int64_t>{{1}, {3}, {5}}));
    ASSERT_TRUE(bindings->Filter);
    EXPECT_EQ(bindings->Filter->StatsSnapshot().ProbeRows, 6u);
    EXPECT_EQ(bindings->Filter->StatsSnapshot().RejectedRows, 3u);
}

// A filter enters the join input that holds its key if the join preserves that
// input (targetSide 0 or 1) and stays above the join otherwise (2). The parent
// matches NULLs, as INTERSECT does, and its build holds one: a filter in a
// null-extended input would add the NULL-extended rows to the result.
TEST(JoinPlanner, RuntimeFilterCrossesJoinsIntoPreservedKeyInput) {
    for (const auto& [nestedType, parentKey, matchKey, targetSide, mode] : {
             std::tuple{EJoinType::Inner, "av", int64_t{10}, 0,
                 NScheduler::EExecutionMode::SingleThreadedScheduler},
             std::tuple{EJoinType::Inner, "av", int64_t{10}, 0,
                 NScheduler::EExecutionMode::ThreadedScheduler},
             std::tuple{EJoinType::Inner, "bv", int64_t{100}, 1,
                 NScheduler::EExecutionMode::ThreadedScheduler},
             std::tuple{EJoinType::Left, "av", int64_t{10}, 0,
                 NScheduler::EExecutionMode::ThreadedScheduler},
             std::tuple{EJoinType::Left, "bv", int64_t{100}, 2,
                 NScheduler::EExecutionMode::ThreadedScheduler},
             std::tuple{EJoinType::Right, "bv", int64_t{100}, 1,
                 NScheduler::EExecutionMode::ThreadedScheduler},
             std::tuple{EJoinType::Right, "av", int64_t{10}, 2,
                 NScheduler::EExecutionMode::ThreadedScheduler},
             std::tuple{EJoinType::Full, "av", int64_t{10}, 2,
                 NScheduler::EExecutionMode::ThreadedScheduler},
             std::tuple{EJoinType::LeftSemi, "av", int64_t{10}, 0,
                 NScheduler::EExecutionMode::ThreadedScheduler},
             std::tuple{EJoinType::LeftAnti, "av", int64_t{10}, 0,
                 NScheduler::EExecutionMode::ThreadedScheduler}}) {
        SCOPED_TRACE(parentKey);
        SCOPED_TRACE(JoinTypeName(nestedType));
        SCOPED_TRACE(static_cast<int>(mode));
        // The anti join keeps the rows of `a` that `b` does not match.
        const auto bk = nestedType == EJoinType::LeftAnti ? Range(4, 3) : Range(1, 3);
        // Nullable values keep their type under NULL extension, as Parquet
        // columns do, so only the join type decides.
        TMockTable a({"ak", "av"}, TBatch(I64({1, 2, 3}), I64({10, 20, 30}).Null({})));
        TMockTable b({"bk", "bv"}, TBatch(I64(bk), I64({100, 200, 300}).Null({})));
        TMockTable r({"rk", "rv"}, TBatch(I64({matchKey, 0}).Null({1}), I64({1000, 2000})));
        auto aSource = NQumir::MakeIntrusive<TSourceOperator>(TestTypes(), Borrow(a), "A");
        auto bSource = NQumir::MakeIntrusive<TSourceOperator>(TestTypes(), Borrow(b), "B");
        auto nested = NQumir::MakeIntrusive<TJoinOperator>(TestTypes(), aSource, bSource,
            std::vector<TJoinKey>{{"ak", "bk"}}, nestedType, nullptr);
        if (nestedType == EJoinType::Inner) {
            nested->MutableRuntimeFilter() = TRuntimeFilterSpec{
                .Id = 8, .BuildSide = EJoinFilterSide::Right};
        }
        auto parent = NQumir::MakeIntrusive<TJoinOperator>(TestTypes(), nested,
            NQumir::MakeIntrusive<TSourceOperator>(TestTypes(), Borrow(r), "R"),
            std::vector<TJoinKey>{{parentKey, "rk", true}},
            EJoinType::LeftSemi, nullptr);
        parent->MutableRuntimeFilter() = TRuntimeFilterSpec{
            .Id = 7, .BuildSide = EJoinFilterSide::Right};
        TOperatorPtr root = parent;
        AnnotateTypes(TestTypes(), root, TestAnnotation());
        PlaceRuntimeFilterConsumers(root);

        auto hasUse = [](const TOperatorPtr& op, uint32_t id) {
            return std::any_of(op->RuntimeFilterUses.begin(),
                op->RuntimeFilterUses.end(),
                [&](const auto& use) { return use.Id == id; });
        };
        EXPECT_EQ(hasUse(aSource, 7), targetSide == 0);
        EXPECT_EQ(hasUse(bSource, 7), targetSide == 1);
        EXPECT_EQ(hasUse(nested, 7), targetSide == 2);
        EXPECT_EQ(hasUse(aSource, 8), nestedType == EJoinType::Inner);

        NScheduler::TSettings settings;
        settings.Scheduler.Mode = mode;
        settings.Scheduler.WorkerCount = mode
                == NScheduler::EExecutionMode::SingleThreadedScheduler
            ? 1 : 4;
        settings.HashShuffle.PartitionCount = 4;
        settings.HashShuffle.MaxPartitionCount = 4;
        auto bindings = std::make_shared<TCountingFilterBindingFactory>();
        auto plan = RunPlan(root, settings, nullptr, bindings);
        EXPECT_EQ(Column(*plan, 0), (TRowsOf<int64_t>{{1}}));
        EXPECT_EQ(bindings->Created,
            nestedType == EJoinType::Inner ? 2u : 1u);
        ASSERT_TRUE(bindings->Filter);
        EXPECT_EQ(bindings->Filter->StatsSnapshot().ProbeRows, 3u);
        EXPECT_EQ(bindings->Filter->StatsSnapshot().RejectedRows, 2u);
    }
}

TEST(JoinPlanner, RuntimeFilterStaysAboveInnerJoinForSplitKeys) {
    TMockSource a({"ak"}), b({"bk", "bv"}), r({"rk1", "rk2"});
    auto aSource = NQumir::MakeIntrusive<TSourceOperator>(TestTypes(), Borrow(a), "A");
    auto bSource = NQumir::MakeIntrusive<TSourceOperator>(TestTypes(), Borrow(b), "B");
    auto nested = NQumir::MakeIntrusive<TJoinOperator>(TestTypes(), aSource, bSource,
        std::vector<TJoinKey>{{"ak", "bk"}}, EJoinType::Inner, nullptr);
    auto parent = NQumir::MakeIntrusive<TJoinOperator>(TestTypes(), nested,
        NQumir::MakeIntrusive<TSourceOperator>(TestTypes(), Borrow(r), "R"),
        std::vector<TJoinKey>{{"ak", "rk1"}, {"bv", "rk2"}},
        EJoinType::Inner, nullptr);
    parent->MutableRuntimeFilter() = TRuntimeFilterSpec{
        .Id = 7, .BuildSide = EJoinFilterSide::Right};
    TOperatorPtr root = parent;
    AnnotateTypes(TestTypes(), root, TestAnnotation());
    PlaceRuntimeFilterConsumers(root);

    ASSERT_EQ(nested->RuntimeFilterUses.size(), 1u);
    EXPECT_EQ(nested->RuntimeFilterUses[0].ProbeKeys,
        (std::vector<std::string>{"ak", "bv"}));
    EXPECT_TRUE(aSource->RuntimeFilterUses.empty());
    EXPECT_TRUE(bSource->RuntimeFilterUses.empty());
}

TEST(JoinPlanner, ProjectOnTopPrunesJoinInputs) {
    // Project keeps only lk and rv; lv and rk(beyond the key) are not selected.
    // Pruning narrows each source, but the key columns survive.
    TMockTable left({"lk", "lv"}, TBatch(I64({5, 6, 5}), I64({10, 20, 30})));
    TMockTable right({"rk", "rv"}, TBatch(I64({5, 5, 7}), I64({100, 200, 300})));

    auto plan = PlanJoin(
        "(rel project (rel join (rel source \"L\") (rel source \"R\") "
        "((lk rk)) (inner)) (a lk) (b rv))",
        left, right);

    // lk==rk matches: l0(5),l2(5) x r0(5),r1(5) -> 4 rows, each (lk=5, rv in {100,200}).
    EXPECT_EQ((SortedRows<int64_t, int64_t>(plan->TakeOutputs())),
        (TRowsOf<int64_t, int64_t>{{5, 100}, {5, 100}, {5, 200}, {5, 200}}));
}

TEST(JoinPlanner, Int32KeyE2E) {
    // int32 join key (the TPC-H *_key case) flows through the generic path.
    TMockTable left({"lk", "lv"}, TBatch(I32({1, 2, 1}), I64({10, 20, 30})));
    TMockTable right({"rk", "rv"}, TBatch(I32({1, 1, 3}), I64({100, 200, 300})));

    auto plan = PlanJoin(
        "(rel join (rel source \"L\") (rel source \"R\") ((lk rk)) (inner))", left, right);

    EXPECT_EQ((SortedRows<int32_t, int64_t, int32_t, int64_t>(plan->TakeOutputs())),
        (TRowsOf<int32_t, int64_t, int32_t, int64_t>{
            {1, 10, 1, 100}, {1, 10, 1, 200}, {1, 30, 1, 100}, {1, 30, 1, 200}}));
}

TEST(JoinPlanner, CompositeI32KeyE2E) {
    // Composite (i32, i32) key.
    TMockTable left({"la", "lb"}, TBatch(I32({1, 1, 2}), I32({7, 8, 7})));
    TMockTable right({"ra", "rb"}, TBatch(I32({1, 2, 1}), I32({7, 7, 9})));

    auto plan = PlanJoin(
        "(rel join (rel source \"L\") (rel source \"R\") ((la ra) (lb rb)) (inner))",
        left, right);

    EXPECT_EQ((SortedRows<int32_t, int32_t, int32_t, int32_t>(plan->TakeOutputs())),
        (TRowsOf<int32_t, int32_t, int32_t, int32_t>{{1, 7, 1, 7}, {2, 7, 2, 7}}));
}

TEST(JoinPlanner, ResidualLeftSemiMarksInKernel) {
    TMockTable left({"lk", "lv"}, TBatch(I64({1, 1, 2}), I64({10, 20, 30})));
    TMockTable right({"rk", "rv"}, TBatch(I64({1, 2}), I64({10, 30})));

    auto plan = PlanJoin(
        "(rel join (rel source \"L\") (rel source \"R\") "
        "((lk rk)) (left_semi) (residual (!= lv rv)))",
        left, right);

    EXPECT_EQ((SortedRows<int64_t, int64_t>(plan->TakeOutputs())), (TRowsOf<int64_t, int64_t>{{1, 20}}));
}

TEST(JoinPlanner, ResidualLeftAntiHonorsLeftSelection) {
    TMockTable left({"lk", "lv"}, TBatch(I64({1, 2, 3, 4}), I64({10, 20, 30, 40})).Select({1, 0, 1, 0}));
    TMockSource right({"rk", "rv"});

    auto plan = PlanJoin(
        "(rel join (rel source \"L\") (rel source \"R\") "
        "((lk rk)) (left_anti) (residual (!= lv rv)))",
        left, right);

    EXPECT_EQ((SortedRows<int64_t, int64_t>(plan->TakeOutputs())),
        (TRowsOf<int64_t, int64_t>{{1, 10}, {3, 30}}));
}

int main(int argc, char** argv) {
    ::testing::InitGoogleTest(&argc, argv);
    NQumir::NCodeGen::TLLVMInitializer initializer;
    return RUN_ALL_TESTS();
}
