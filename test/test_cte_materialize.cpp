#include <gtest/gtest.h>
#include "mock_source.h"
#include "plan_runner.h"
#include "test_types.h"
#include "sql_plan.h"

#include <qumir/codegen/llvm/llvm_initializer.h>

#include <qdb/plan/build.h>
#include <qdb/plan/ops/filter.h>
#include <qdb/plan/ops/join.h>
#include <qdb/plan/ops/source.h>
#include <qdb/plan/pipeline.h>
#include <qdb/scheduler/graph.h>
#include <qdb/scheduler/lowering/plan_lowerer.h>
#include <qdb/scheduler/lowering/scan_split.h>
#include <qdb/lang/sql/parser.h>

#include <algorithm>
#include <cstdint>
#include <expected>
#include <mutex>
#include <sstream>
#include <string>
#include <unordered_map>
#include <vector>

using namespace NQdb;

namespace {

// The keys 1, 2, ... `rows` and ten times each, in `batches` batches.
std::vector<TBatch> KeyValues(int64_t rows, int64_t batches) {
    return Each(batches, [count = rows / batches](int64_t batch) {
        const int64_t first = batch * count + 1;
        return TBatch(I64(Range(first, count)), I64(Range(10 * first, count, 10)));
    });
}

// The plan of `sql` over `sources`, with the default plan passes.
TOperatorPtr BuildOptimizedPlan(
    const std::string& sql,
    const std::unordered_map<std::string, ITable*>& sources)
{
    TOperatorPtr plan = BuildSqlPlan(sql, sources);
    ApplyPlanPasses(TestTypes(), plan, {.Annotation = TestAnnotation()});
    return plan;
}

// The first column of the plan's rows, sorted.
std::vector<int64_t> RunSorted(const TOperatorPtr& plan, const NScheduler::TSettings& settings = {}) {
    auto values = Values<int64_t>(RunPlan(plan, settings)->TakeOutputs(), 0);
    std::ranges::sort(values);
    return values;
}

// The same for `sql` over the table t.
std::vector<int64_t> RunSql(const std::string& sql, ITable& t, const NScheduler::TSettings& settings = {}) {
    return RunSorted(BuildOptimizedPlan(sql, {{"t", &t}}), settings);
}

NQumir::TIntrusivePtr<TFilterOperator> FindFilter(const TOperatorPtr& op) {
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

TJoinOperator* FindJoin(const TOperatorPtr& op) {
    if (auto join = TMaybeOp<TJoinOperator>(op)) {
        return join.Cast().Get();
    }
    for (const auto& child : op->Inputs()) {
        if (auto* join = FindJoin(child)) {
            return join;
        }
    }
    return nullptr;
}

// Four row groups give the source four scan lanes. The lanes share one batch
// cursor, so threaded lanes can read it concurrently.
class TSplitSource final : public TMockTable {
public:
    using TMockTable::TMockTable;

    bool Next(TRowSet& rowSet) override {
        std::lock_guard lock(Mutex_);
        return TMockSource::Next(rowSet);
    }

    std::vector<NScheduler::TScanRowGroup> PruneRowGroups(
        NQumir::NAst::TTypeFactory&,
        const NQumir::NAst::TExprPtr&,
        std::string_view,
        const NQdb::NKernel::TAnnotationContext&,
        std::ostream*,
        const std::unordered_set<std::string>*) const override {
        return {
            {.RowGroup = 0, .RowCount = 10, .ByteSize = 160},
            {.RowGroup = 1, .RowCount = 10, .ByteSize = 160},
            {.RowGroup = 2, .RowCount = 10, .ByteSize = 160},
            {.RowGroup = 3, .RowCount = 10, .ByteSize = 160},
        };
    }

private:
    std::mutex Mutex_;
};

// Queues of one batch a lane, on four workers when threaded.
NScheduler::TSettings CapacityOne(bool threaded = false) {
    NScheduler::TSettings settings;
    settings.Queue.RowsetCapacityPerLane = 1;
    if (threaded) {
        settings.Scheduler.Mode = NScheduler::EExecutionMode::ThreadedScheduler;
        settings.Scheduler.WorkerCount = 4;
    }
    return settings;
}

size_t CountTasks(const NScheduler::TTaskGraph& graph, std::string_view kind) {
    return std::ranges::count_if(graph.Nodes(), [&](const auto& node) {
        return node->DebugKind == kind;
    });
}

} // namespace

constexpr const char* SelfJoin =
    "WITH x AS (SELECT k, v FROM t) SELECT p.k, q.v FROM x p JOIN x q ON p.k = q.k";

// A source drained more than once yields nothing the second time, so a correct
// self-join result over a single-use mock proves the definition was materialized
// once (inlining would leave the second reference empty -> 0 join rows).
TEST(CteMaterialize, DiamondSelfJoinRunsDefinitionOnce) {
    TMockTable t({"k", "v"}, KeyValues(/*rows=*/12, /*batches=*/3));
    EXPECT_EQ(RunSql(SelfJoin, t), Range(1, 12));
}

// The diamond is the classic multicast-deadlock shape; with a single-slot queue
// the blocking spool must still complete (producer never blocks on a consumer).
TEST(CteMaterialize, DiamondCapacityOneNoDeadlock) {
    TMockTable t({"k", "v"}, KeyValues(/*rows=*/40, /*batches=*/20));
    EXPECT_EQ(RunSql(SelfJoin, t, CapacityOne()), Range(1, 40));
}

TEST(CteMaterialize, DiamondCapacityOneThreadedNoDeadlock) {
    TMockTable t({"k", "v"}, KeyValues(/*rows=*/40, /*batches=*/20));
    EXPECT_EQ(RunSql(SelfJoin, t, CapacityOne(/*threaded=*/true)), Range(1, 40));
}

TEST(CteMaterialize, RuntimeFilterAfterSharedReaderDoesNotDeadlock) {
    for (bool threaded : {false, true}) {
        TMockTable t({"k", "v"}, KeyValues(/*rows=*/40, /*batches=*/20));
        auto plan = BuildOptimizedPlan(
            "WITH x AS (SELECT k, v FROM t) "
            "SELECT p.k FROM x p JOIN "
            "(SELECT k FROM x WHERE k <= 10) q ON p.k = q.k",
            {{"t", &t}});
        auto* join = FindJoin(plan);
        ASSERT_NE(join, nullptr);
        join->MutableRuntimeFilter() = TRuntimeFilterSpec{
            .Id = 1, .BuildSide = EJoinFilterSide::Right};
        EXPECT_EQ(RunSorted(plan, CapacityOne(threaded)), Range(1, 10)) << "threaded=" << threaded;
    }
}

// Every lane of the definition writes its own spool segment, and every
// reference reads the spool on as many lanes, each batch on one of them.
TEST(CteMaterialize, ParallelSpoolKeepsDefinitionLanes) {
    for (bool threaded : {false, true}) {
        TSplitSource t({"k", "v"}, KeyValues(/*rows=*/40, /*batches=*/20));
        const std::string sql =
            "WITH x AS (SELECT k, v FROM t WHERE v > 0) "
            "SELECT k FROM x UNION ALL SELECT k FROM x";

        auto settings = CapacityOne(threaded);
        settings.ScanSplit.MaxScanTasks = 4;
        auto lowered = NScheduler::LowerPlanToGraph(
            BuildOptimizedPlan(sql, {{"t", &t}}), SharedTestTypes(), settings, nullptr, TestAnnotation());
        EXPECT_EQ(std::ranges::count_if(lowered.Graph->Nodes(),
            [](const auto& node) { return !ScanLaneLabel(*node).empty(); }), 4);
        EXPECT_EQ(CountTasks(*lowered.Graph, "cte-producer"), 4u);
        EXPECT_EQ(CountTasks(*lowered.Graph, "cte-consumer"), 8u);
        EXPECT_EQ(lowered.Lanes, 8u);

        // Each key of 1..40 twice.
        EXPECT_EQ(RunSql(sql, t, settings), Each(80, [](int64_t i) { return i / 2 + 1; })) << "threaded=" << threaded;
    }
}

TEST(CteMaterialize, EmptyCte) {
    TMockTable t({"k", "v"}, KeyValues(/*rows=*/0, /*batches=*/1));
    EXPECT_EQ(RunSql(SelfJoin, t), std::vector<int64_t>{});
}

// b is materialized (referenced twice); a is inlined inside b's producer plan,
// so a's single-use source is still scanned exactly once.
TEST(CteMaterialize, NestedMaterializedProducer) {
    TMockTable t({"k", "v"}, KeyValues(/*rows=*/12, /*batches=*/3));
    EXPECT_EQ(RunSql(
        "WITH a AS (SELECT k, v FROM t), b AS (SELECT k, v FROM a) "
        "SELECT p.k, q.v FROM b p JOIN b q ON p.k = q.k", t), Range(1, 12));
}

// Both UNION ALL branches read the full shared spool independently.
TEST(CteMaterialize, UnionAllTwoConsumers) {
    TMockTable t({"k", "v"}, KeyValues(/*rows=*/12, /*batches=*/3));
    EXPECT_EQ(RunSql("WITH x AS (SELECT k FROM t) SELECT k FROM x UNION ALL SELECT k FROM x", t),
        Each(24, [](int64_t i) { return i / 2 + 1; }));
}

// One consumer feeds a sort (a potentially in-place operator); it must not
// corrupt the batches the other consumer streams from the shared spool.
TEST(CteMaterialize, SortBranchDoesNotCorruptSpool) {
    TMockTable t({"k", "v"}, KeyValues(/*rows=*/12, /*batches=*/3));
    EXPECT_EQ(RunSql(
        "WITH x AS (SELECT k FROM t) "
        "SELECT k FROM x "
        "UNION ALL "
        "SELECT k FROM (SELECT k FROM x ORDER BY k) s", t), Each(24, [](int64_t i) { return i / 2 + 1; }));
}

TEST(CteMaterialize, ChainedSelfJoinHonorsFilteredConsumerSelection) {
    TMockTable t({"k", "rn"}, TBatch(I64({1, 1, 1, 1}), I64({1, 2, 3, 4})));
    EXPECT_EQ(RunSql(R"sql(
WITH x AS (SELECT k, rn FROM t)
SELECT v1.rn
FROM x v1
JOIN x lag ON v1.k = lag.k AND v1.rn = lag.rn + 1
JOIN x lead ON v1.k = lead.k AND v1.rn = lead.rn - 1
WHERE v1.rn = 2 OR v1.rn = 3
)sql", t), (std::vector<int64_t>{2, 3}));
}

// Regression test for filter selection ownership. The CTE is materialized (the
// self-join references it twice), so each filtered batch is parked in the spool
// while the next batch is filtered, reusing the kernel's selection scratch. If a
// parked batch does not own its selection mask, the next batch overwrites it and
// the join returns wrong rows. Two batches are needed to trigger the reuse; the
// expected result is exactly the rows the filter kept.
void RunFilteredCteSelfJoin(const NScheduler::TSettings& settings) {
    TMockTable t({"id", "flag"}, TBatch(I64({10, 11}), I64({1, 0})), TBatch(I64({20, 21}), I64({0, 1})));
    EXPECT_EQ(RunSql(
        "WITH x AS (SELECT id FROM t WHERE flag = 1) "
        "SELECT a.id FROM x a JOIN x b ON a.id = b.id", t, settings), (std::vector<int64_t>{10, 21}));
}

TEST(CteMaterialize, FilteredCteSelfJoinPrunesAndKeepsSelection) {
    RunFilteredCteSelfJoin({});
}

// Capacity 1 interleaves the batches, stressing selection reuse.
TEST(CteMaterialize, FilteredCteSelfJoinCapacityOne) {
    RunFilteredCteSelfJoin(CapacityOne());
}

// Empty filter demand (COUNT(*) WHERE) keeps one technical column; id before
// flag exercises ordering.
TEST(CteMaterialize, CountStarWithFilterKeepsTechnicalColumn) {
    TMockTable t({"id", "flag"}, TBatch(I64({10, 11, 20, 21}), I64({1, 0, 0, 1})));
    EXPECT_EQ(RunSql("SELECT COUNT(*) FROM t WHERE flag = 1", t), std::vector<int64_t>{2});
}

// Proves the pruning actually fired: `flag` is gone from the filter's output
// schema (only the predicate uses it) but stays in its input schema.
TEST(CteMaterialize, FilterDropsPredicateOnlyColumnFromOutput) {
    TMockSource t({"id", "flag"});
    std::unordered_map<std::string, ITable*> sources = {{"t", &t}};
    auto plan = BuildOptimizedPlan("SELECT id FROM t WHERE flag = 1", sources);

    auto filter = FindFilter(plan);
    ASSERT_TRUE(filter);

    auto has = [](const NQumir::NAst::TTypePtr& type, const std::string& needle) {
        auto* st = static_cast<const NQumir::NAst::TStructType*>(type);
        for (const auto& [name, _] : st->Fields) {
            if (name.find(needle) != std::string::npos) {
                return true;
            }
        }
        return false;
    };

    EXPECT_FALSE(has(filter->OutputColumns(), "flag"));
    EXPECT_TRUE(has(filter->OutputColumns(), "id"));
    EXPECT_TRUE(has(filter->RequiredColumns(), "flag"));
}

int main(int argc, char** argv) {
    ::testing::InitGoogleTest(&argc, argv);
    NQumir::NCodeGen::TLLVMInitializer initializer;
    return RUN_ALL_TESTS();
}
