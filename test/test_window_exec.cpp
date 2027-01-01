#include <gtest/gtest.h>
#include "mock_source.h"
#include "plan_runner.h"
#include "stage_kernel_test_util.h"
#include "test_types.h"

#include <qdb/exec/planner_helpers.h>
#include <qdb/kernel/compiler.h>
#include <qdb/plan/ops/operator.h>
#include <qdb/plan/ops/source.h>
#include <qdb/plan/ops/window.h>
#include <qdb/plan/passes/column_pruning.h>
#include <qdb/plan/passes/typing.h>
#include <qdb/plan/pipeline.h>
#include <qdb/lang/sexp/parser.h>
#include <qdb/scheduler/connections/local.h>
#include <qdb/scheduler/tasks/runtime_adapter.h>

#include <qumir/codegen/llvm/llvm_initializer.h>
#include <qumir/parser/core/lexer.h>
#include <qumir/parser/core/parser.h>

#include <algorithm>
#include <functional>
#include <limits>
#include <map>
#include <memory>
#include <sstream>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <vector>

using namespace NQdb;

// A bounded window keeps the rows ranked at most K per partition and ranks them
// as over all rows. Batches larger than its 16384-row chunk compact while rows
// arrive, in the middle of a batch; one row per partition stops the compactions,
// which then keep everything. The order key is nullable: the first rows are
// NULL, which rank first (DESC).
TEST(WindowExec, BoundedRankKeepsTopKAcrossCompactions) {
    constexpr int64_t K = 5;
    // kernel/state/window.oz compacts every 16384 rows.
    constexpr int64_t BatchRows = 16384 + 334;
    constexpr int64_t Rows = 3 * BatchRows;
    constexpr int64_t NullRows = 6;
    // A NULL order sorts as the greatest value.
    constexpr int64_t Null = std::numeric_limits<int64_t>::max();
    for (const int64_t partitions : {int64_t{3}, Rows}) {
        // Peers of two rows; the best orders arrive last.
        const auto order = [&](int64_t row) {
            return row / (2 * partitions);
        };
        std::map<int64_t, std::vector<int64_t>> byPartition;
        for (int64_t row = 0; row < Rows; ++row) {
            byPartition[row % partitions].push_back(row < NullRows ? Null : order(row));
        }
        TRowsOf<int64_t, int64_t, int64_t> expected;
        for (auto& [k, orders] : byPartition) {
            std::ranges::sort(orders, std::greater{});
            for (const auto o : orders) {
                const auto first = std::ranges::find(orders, o) - orders.begin();
                if (first < K) {
                    expected.push_back({k, o == Null ? std::nullopt : std::optional(o), first + 1});
                }
            }
        }
        std::ranges::sort(expected);
        const auto batch = [&](int64_t from, const std::vector<int64_t>& nulls) {
            return TBatch(
                I64(Each(BatchRows, [&](int64_t row) { return (from + row) % partitions; })),
                I64(Each(BatchRows, [&](int64_t row) { return order(from + row); })).Null(nulls));
        };
        TMockTable source({"k", "o"}, batch(0, Range(0, NullRows)), batch(BatchRows, {}), batch(2 * BatchRows, {}));
        auto root = ParsePlan(
            "(rel window (rel source \"data.parquet\") (top rank " + std::to_string(K) + ") "
            "(partition k) (order (o desc nulls-default)) (fn r rank))",
            source);
        EXPECT_EQ((SortedRows<int64_t, int64_t, int64_t>(RunPlan(root)->TakeOutputs())), expected) << partitions;
    }
}

namespace {

using namespace NQdb::NScheduler;

// The window stage on the kernel ABI (#298): its real kernel, built for each
// backend, driven by TKernelTask through the status loop.
class WindowKernelTask : public testing::TestWithParam<EKernelBackend> {
protected:
    // A running sum of v per k, ordered by v. A range stage reads the carries
    // of the range scheme on input 1.
    std::shared_ptr<TKernelCode> Code(bool range) const {
        TMockSource source({"k", "v"});
        auto window = ParsePlan(
            "(rel window (rel source \"data.parquet\") "
            "(partition k) "
            "(order (v asc nulls-default)) "
            "(frame rows (start unbounded-preceding) (end current-row)) "
            "(fn s sum v))",
            source);
        std::vector<TGeneratedKernel> kernels;
        auto plan = BuildWindowPlanData(
            TestTypes(), static_cast<TWindowOperator&>(*window),
            StructTypeFromSchema(TestTypes(), source.Schema(TestTypes())),
            {.Types = SharedTestTypes(), .Annotation = TestAnnotation(), .Sink = &kernels, .Backend = GetParam()},
            range);
        return std::make_shared<TKernelCode>(
            TKernelCode{.Slot = kernels[plan.Kernel.Index].Slot, .Words = std::move(plan.Kernel.Words)});
    }
};

TEST_P(WindowKernelTask, SortsAllBatchesAndGivesThemBackWithTheOutput) {
    std::vector<TBatch> batches = {TBatch(I64({1, 2, 1}), I64({5, 3, 2})), TBatch(I64({2}), I64({4}))};
    int released = 0;
    TKernelHeap heap;
    TKernelHeapScope scope(heap);
    TOneToOneConnection input(batches.size());
    TOneToOneConnection output(2);
    TKernelTask task(Code(false),
        {TInputPort{.Connection = &input}}, TOutputPort{.Connection = &output});
    for (auto& batch : batches) {
        ASSERT_TRUE(input.Push(0, batch.Once(released)));
    }

    EXPECT_EQ(task.Execute(), ETaskResult::NEED_DATA);
    EXPECT_EQ(released, 0);
    input.Finish(0);
    // The output owns its data: the call that fills it gives the batches back.
    EXPECT_EQ(task.Execute(), ETaskResult::OK);
    EXPECT_EQ(released, 2);
    EXPECT_EQ(task.Execute(), ETaskResult::FINISHED);
    TRowSet result{};
    ASSERT_EQ(output.Fetch(0, result), EFetchResult::OK);
    EXPECT_EQ((AllRows<int64_t, int64_t, int64_t>({result})),
        (TRowsOf<int64_t, int64_t, int64_t>{{1, 2, 2}, {1, 5, 7}, {2, 3, 3}, {2, 4, 7}}));
}

// A key range of the range scheme reads its carries on input 1 after the end of
// its rows. A carry is one row of a route lane: the rows, the sum and the count
// of values of the range's first partition that precede the range.
TEST_P(WindowKernelTask, FoldsTheCarriesIntoTheFirstPartition) {
    TBatch rows(I64({3, 2, 2}), I64({7, 5, 3}));
    std::vector<TBatch> carries = {
        TBatch(I64({2}), I64({10}), I64({2})),
        TBatch(I64({1}), I64({4}), I64({1})),
    };
    int released = 0;
    TKernelHeap heap;
    TKernelHeapScope scope(heap);
    TOneToOneConnection rowsInput(1);
    TOneToOneConnection carriesInput(carries.size());
    TOneToOneConnection output(2);
    TKernelTask task(Code(true),
        {TInputPort{.Connection = &rowsInput}, TInputPort{.Connection = &carriesInput}},
        TOutputPort{.Connection = &output});
    ASSERT_TRUE(rowsInput.Push(0, rows.Once(released)));
    rowsInput.Finish(0);

    // Reads the rows to their end and asks for the carries.
    EXPECT_EQ(task.Execute(), ETaskResult::NEED_DATA);
    for (auto& carry : carries) {
        ASSERT_TRUE(carriesInput.Push(0, carry.Once(released)));
    }
    EXPECT_EQ(task.Execute(), ETaskResult::NEED_DATA);
    EXPECT_EQ(released, 0);
    carriesInput.Finish(0);
    EXPECT_EQ(task.Execute(), ETaskResult::OK);
    EXPECT_EQ(released, 3);
    EXPECT_EQ(task.Execute(), ETaskResult::FINISHED);
    TRowSet result{};
    ASSERT_EQ(output.Fetch(0, result), EFetchResult::OK);
    // The carries add 10 + 4 to partition 2.
    EXPECT_EQ((AllRows<int64_t, int64_t, int64_t>({result})),
        (TRowsOf<int64_t, int64_t, int64_t>{{2, 3, 17}, {2, 5, 22}, {3, 7, 7}}));
}

// A window without rows finishes at once and has no output.
TEST_P(WindowKernelTask, FinishesWithoutOutputForNoRows) {
    TKernelHeap heap;
    TKernelHeapScope scope(heap);
    TOneToOneConnection input(1);
    TOneToOneConnection output(1);
    TKernelTask task(Code(false),
        {TInputPort{.Connection = &input}}, TOutputPort{.Connection = &output});
    input.Finish(0);

    EXPECT_EQ(task.Execute(), ETaskResult::FINISHED);
    TRowSet result{};
    EXPECT_EQ(output.Fetch(0, result), EFetchResult::FINISHED);
}

// The call without input before the end of the rows asks for input 0 and leaves
// the output empty.
TEST_P(WindowKernelTask, AnswersTheCallWithoutInputWithNeedInput) {
    TKernelHeap heap;
    TKernelHeapScope scope(heap);
    TStringArena strings;
    const auto code = Code(false);
    const TKernelParams params{.Strings = &strings, .Words = code->Words.data()};
    auto* state = code->Slot->Call<TKernelCreateFn>(0, &params);
    TRowSet output = {};

    EXPECT_EQ(code->Slot->Call<TKernelExecuteFn>(
        1, state, KernelNoInput, static_cast<TRowSet*>(nullptr), &output), KernelNeedInput);
    EXPECT_EQ(output.RowCount, 0);
    EXPECT_EQ(output.Private, nullptr);
}

QDB_INSTANTIATE_BACKEND_TESTS(WindowKernelTask);

} // namespace

int main(int argc, char** argv) {
    NQumir::NCodeGen::TLLVMInitializer initializer;
    ::testing::InitGoogleTest(&argc, argv);
    return RUN_ALL_TESTS();
}
