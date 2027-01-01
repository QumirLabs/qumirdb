#include "mock_source.h"
#include "plan_runner.h"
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
#include <qdb/plan/types/nullable.h>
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

struct TTable {
    std::vector<int64_t> Keys;
    std::vector<int64_t> Values;
    std::vector<uint8_t> KeyMask;
    std::vector<uint8_t> ValueMask;
    std::vector<TColumn> Columns;
    TMockSource Source;

    TTable(
        std::vector<int64_t> keys,
        std::vector<int64_t> values,
        std::vector<uint8_t> keyMask = {},
        std::vector<uint8_t> valueMask = {})
        : Keys(std::move(keys))
        , Values(std::move(values))
        , KeyMask(std::move(keyMask))
        , ValueMask(std::move(valueMask))
    {
        Columns = {
            TColumn{.Data = reinterpret_cast<char*>(Keys.data()),
                .Mask = KeyMask.empty() ? nullptr : KeyMask.data()},
            TColumn{.Data = reinterpret_cast<char*>(Values.data()),
                .Mask = ValueMask.empty() ? nullptr : ValueMask.data()},
        };
        TTypePtr keyType = TestTypes().MakeInteger(TIntegerType::I64);
        TTypePtr valueType = TestTypes().MakeInteger(TIntegerType::I64);
        if (!KeyMask.empty()) {
            keyType = MakeNullableType(TestTypes(), keyType);
        }
        if (!ValueMask.empty()) {
            valueType = MakeNullableType(TestTypes(), valueType);
        }
        std::vector<TRowSet> batches;
        if (!Keys.empty()) {
            batches.push_back(TRowSet{
                .ColumnCount = 2, .RowCount = static_cast<int64_t>(Keys.size()),
                .Columns = Columns.data(), .RefCount = 1});
        }
        Source = TMockSource({"key", "value"}, std::move(batches),
            std::vector<TTypePtr>{keyType, valueType});
    }
};

TOperatorPtr PlanSql(
    std::string_view sql,
    TTable& sales,
    TTable& returns,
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
        {"sales", &sales.Source}, {"returns", &returns.Source},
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

std::vector<int64_t> RunValues(
    const TOperatorPtr& plan,
    NScheduler::TSettings settings = {})
{
    auto runtime = RunPlan(plan, settings);
    std::vector<int64_t> result;
    TRowSet output{};
    while (runtime->Next(output)) {
        EXPECT_EQ(output.ColumnCount, 1);
        for (int64_t row = 0; row < output.RowCount; ++row) {
            if (!output.Selection || output.Selection[row]) {
                result.push_back(reinterpret_cast<const int64_t*>(output.Columns[0].Data)[row]);
            }
        }
        Release(&output);
    }
    std::ranges::sort(result);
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
    TTable sales({1}, {10});
    TTable returns({1}, {10});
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
    TTable sales({111, 222}, {10, 0}, {0}, {0b00000001});
    TTable returns({333, 444, 555}, {10, 0, 0}, {0}, {0b00000001});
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
    EXPECT_EQ(RunValues(plan, Settings()), (std::vector<int64_t>{10}));
}

TEST_P(OuterJoinToAntiExecution, DoesNotRewriteNullEqualMarker) {
    TTable sales({1, 111}, {10, 20}, {0b00000001});
    TTable returns({1, 222, 333}, {100, 200, 201}, {0b00000001});
    auto plan = PlanSql(R"sql(
SELECT s.value FROM sales s LEFT JOIN returns r ON s.key = r.key
WHERE r.key IS NULL
)sql", sales, returns, false);
    Joins(plan).front()->MutableKeys().front().NullsEqual = true;
    EXPECT_FALSE(RewriteOuterJoinAsAnti(TestTypes(), plan));
    ApplyPlanPasses(TestTypes(), plan, {.Annotation = TestAnnotation()});
    EXPECT_EQ(Joins(plan).front()->JoinType(), EJoinType::Left);
    EXPECT_EQ(RunValues(plan, Settings()), (std::vector<int64_t>{20, 20}));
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
