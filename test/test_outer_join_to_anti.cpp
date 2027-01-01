#include "mock_source.h"
#include "plan_runner.h"
#include "test_batch.h"
#include "test_types.h"

#include <qdb/plan/build.h>
#include <qdb/plan/ops/join.h>
#include <qdb/plan/ops/source.h>
#include <qdb/plan/passes/column_pruning.h>
#include <qdb/plan/passes/const_eval.h>
#include <qdb/plan/passes/equijoin.h>
#include <qdb/plan/passes/qualify_columns.h>
#include <qdb/plan/passes/typing.h>
#include <qdb/plan/pipeline.h>
#include <qdb/lang/sql/parser.h>

#include <qumir/codegen/llvm/llvm_initializer.h>

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <expected>
#include <map>
#include <memory>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

using namespace NQdb;
using namespace NQumir::NAst;

namespace {

TMockTable Table(TTestColumn keys, TTestColumn values) {
    return TMockTable({"key", "value"}, TBatch(std::move(keys), std::move(values)));
}

TOperatorPtr PlanSql(
    std::string_view sql,
    TMockTable& sales,
    TMockTable& returns,
    bool optimize = true)
{
    std::istringstream input{std::string(sql)};
    NSql::TTokenStream tokens(input);
    NSql::TParser parser(TestTypes(), DefaultMaxNesting);
    auto parsed = parser.Parse(tokens);
    if (!parsed) {
        throw std::runtime_error(parsed.error().ToString());
    }
    const std::map<std::string, ITable*> tables = {
        {"sales", &sales}, {"returns", &returns},
    };
    auto plan = BuildPlan(TestTypes(), TestAnnotation(), *parsed, [&](NQumir::NAst::TTypeFactory& types, std::string_view name)
        -> std::expected<TOperatorPtr, NQumir::TError>
    {
        return NQumir::MakeIntrusive<TSourceOperator>(types,
            Borrow(*tables.at(std::string(name))), std::string(name));
    });
    if (!plan) {
        throw std::runtime_error(plan.error().ToString());
    }
    auto root = *plan;
    if (optimize) {
        ApplyPlanPasses(TestTypes(), root, {.Annotation = TestAnnotation()});
    } else {
        AssignSourceAliases(TestTypes(), root);
        QualifyColumns(TestTypes(), root);
        AnnotateTypes(TestTypes(), root, TestAnnotation());
        TConstEvaluator evaluator(TestTypes(), TestAnnotation());
        root = ExtractEquiJoins(root, evaluator);
        AnnotateTypes(TestTypes(), root, TestAnnotation());
        ApplyColumnPruning(TestTypes(), root);
    }
    return root;
}

std::vector<NQumir::TIntrusivePtr<TJoinOperator>> Joins(const TOperatorPtr& root) {
    std::vector<NQumir::TIntrusivePtr<TJoinOperator>> result;
    if (auto join = TMaybeOp<TJoinOperator>(root)) {
        result.push_back(join.Cast());
    }
    for (const auto& child : root->Inputs()) {
        auto joins = Joins(child);
        result.insert(result.end(), joins.begin(), joins.end());
    }
    return result;
}

class OuterJoinToAntiExecution
    : public ::testing::TestWithParam<NScheduler::EExecutionMode>
{
protected:
    NScheduler::TSettings Settings() const {
        NScheduler::TSettings settings;
        settings.Scheduler.Mode = GetParam();
        settings.Scheduler.WorkerCount = 2;
        settings.HashShuffle.PartitionCount = 2;
        return settings;
    }
};

TEST(OuterJoinKeys, CompositeKeysFollowOn) {
    auto sales = Table(I64({1}), I64({10}));
    auto returns = Table(I64({1}), I64({10}));
    for (const auto* type : {"LEFT", "RIGHT", "FULL"}) {
        for (const auto& [on, first, second] : {
            std::array{"s.key = r.key AND s.value = r.value", "key", "value"},
            std::array{"s.value = r.value AND s.key = r.key", "value", "key"},
            std::array{"r.value = s.value AND r.key = s.key", "value", "key"}})
        {
            const auto sql = std::string("SELECT s.value FROM sales s ") + type
                + " JOIN returns r ON " + on;
            SCOPED_TRACE(sql);
            const auto joins = Joins(PlanSql(sql, sales, returns, false));
            ASSERT_EQ(joins.size(), 1);
            const auto& keys = joins[0]->Keys();
            ASSERT_EQ(keys.size(), 2);
            EXPECT_EQ(keys[0].Left, std::string("s.") + first);
            EXPECT_EQ(keys[0].Right, std::string("r.") + first);
            EXPECT_EQ(keys[1].Left, std::string("s.") + second);
            EXPECT_EQ(keys[1].Right, std::string("r.") + second);
        }
    }
}

TEST_P(OuterJoinToAntiExecution, PreservesMixedNullEqualityThroughOptimizer) {
    auto sales = Table(I64({111, 222}).Null({0, 1}), I64({10, 0}).Null({1}));
    auto returns = Table(I64({333, 444, 555}).Null({0, 1, 2}), I64({10, 0, 0}).Null({1, 2}));
    auto plan = PlanSql(R"sql(
SELECT s.value FROM sales s INNER JOIN returns r
ON s.key = r.key AND s.value = r.value
)sql", sales, returns, false);
    for (auto& key : Joins(plan).front()->MutableKeys()) {
        key.NullsEqual = key.Left == "s.key";
    }
    ApplyPlanPasses(TestTypes(), plan, {.Annotation = TestAnnotation()});
    auto join = Joins(plan).front();
    ASSERT_EQ(join->Keys().size(), 2);
    EXPECT_EQ(std::ranges::count_if(join->Keys(), [](const TJoinKey& key) {
        return key.NullsEqual;
    }), 1);
    EXPECT_EQ(SortedRows<int64_t>(RunPlan(plan, Settings())->TakeOutputs()), (TRowsOf<int64_t>{{10}}));
}

TEST_P(OuterJoinToAntiExecution, DoesNotRewriteNullEqualMarker) {
    auto sales = Table(I64({1, 111}).Null({1}), I64({10, 20}));
    auto returns = Table(I64({1, 222, 333}).Null({1, 2}), I64({100, 200, 201}));
    auto plan = PlanSql(R"sql(
SELECT s.value FROM sales s LEFT JOIN returns r ON s.key = r.key
WHERE r.key IS NULL
)sql", sales, returns, false);
    Joins(plan).front()->MutableKeys().front().NullsEqual = true;
    EXPECT_FALSE(RewriteOuterJoinAsAnti(TestTypes(), plan));
    ApplyPlanPasses(TestTypes(), plan, {.Annotation = TestAnnotation()});
    EXPECT_EQ(Joins(plan).front()->JoinType(), EJoinType::Left);
    EXPECT_EQ(SortedRows<int64_t>(RunPlan(plan, Settings())->TakeOutputs()), (TRowsOf<int64_t>{{20}, {20}}));
}

INSTANTIATE_TEST_SUITE_P(Schedulers, OuterJoinToAntiExecution,
    ::testing::Values(NScheduler::EExecutionMode::SingleThreadedScheduler,
        NScheduler::EExecutionMode::ThreadedScheduler));

} // namespace

int main(int argc, char** argv) {
    ::testing::InitGoogleTest(&argc, argv);
    NQumir::NCodeGen::TLLVMInitializer initializer;
    return RUN_ALL_TESTS();
}
