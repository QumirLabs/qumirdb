#include <gtest/gtest.h>
#include "mock_source.h"
#include "plan_runner.h"
#include "stage_kernel_test_util.h"
#include "test_types.h"
#include "test_util.h"

#include <qdb/exec/planner_helpers.h>
#include <qdb/kernel/compiler.h>
#include <qdb/plan/ops/operator.h>
#include <qdb/plan/ops/source.h>
#include <qdb/plan/ops/window.h>
#include <qdb/plan/passes/column_pruning.h>
#include <qdb/plan/passes/typing.h>
#include <qdb/plan/pipeline.h>
#include <qdb/plan/types/nullable.h>
#include <qdb/lang/sexp/parser.h>
#include <qdb/scheduler/connections/local.h>
#include <qdb/scheduler/tasks/runtime_adapter.h>

#include <qumir/codegen/llvm/llvm_initializer.h>
#include <qumir/parser/core/lexer.h>
#include <qumir/parser/core/parser.h>

#include <algorithm>
#include <array>
#include <functional>
#include <limits>
#include <map>
#include <memory>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string>
#include <tuple>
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
    constexpr int64_t Rows = 3 * 16384 + 1000;
    constexpr int64_t Batches = 3;
    constexpr int64_t NullRows = 6;
    // A NULL order sorts as the greatest value.
    constexpr int64_t Null = std::numeric_limits<int64_t>::max();
    for (const int64_t partitions : {int64_t{3}, Rows}) {
        std::vector<std::array<std::vector<int64_t>, 2>> data(Batches);
        std::vector<std::vector<uint8_t>> masks(Batches);
        std::vector<std::vector<TColumn>> columns(Batches);
        std::vector<TRowSet> batches;
        std::map<int64_t, std::vector<int64_t>> byPartition;
        for (int64_t i = 0; i < Rows; ++i) {
            // Peers of two rows; the best orders arrive last.
            const int64_t k = i % partitions;
            const int64_t o = i < NullRows ? Null : i / (2 * partitions);
            auto& batch = data[i * Batches / Rows];
            auto& mask = masks[i * Batches / Rows];
            const size_t row = batch[0].size();
            if (row % 8 == 0) {
                mask.push_back(0);
            }
            if (o != Null) {
                mask.back() |= static_cast<uint8_t>(1u << (row % 8));
            }
            batch[0].push_back(k);
            batch[1].push_back(o == Null ? 0 : o);
            byPartition[k].push_back(o);
        }
        for (size_t b = 0; b < data.size(); ++b) {
            columns[b] = {
                TColumn{.Data = reinterpret_cast<char*>(data[b][0].data())},
                TColumn{.Data = reinterpret_cast<char*>(data[b][1].data()), .Mask = masks[b].data()},
            };
            batches.push_back(TRowSet{
                .ColumnCount = 2,
                .RowCount = static_cast<int64_t>(data[b][0].size()),
                .Columns = columns[b].data(),
                .RefCount = 1,
            });
        }
        std::multiset<std::tuple<int64_t, int64_t, int64_t>> expected;
        for (auto& [k, orders] : byPartition) {
            std::ranges::sort(orders, std::greater{});
            for (size_t pos = 0; pos < orders.size(); ++pos) {
                const auto first = std::ranges::find(orders, orders[pos]) - orders.begin();
                if (first < K) {
                    expected.emplace(k, orders[pos], first + 1);
                }
            }
        }
        auto i64 = TestTypes().MakeInteger();
        TMockSource source({"k", "o"}, std::move(batches), {i64, MakeNullableType(TestTypes(), i64)});
        auto root = ParsePlan(
            "(rel window (rel source \"data.parquet\") (top rank " + std::to_string(K) + ") "
            "(partition k) (order (o desc nulls-default)) (fn r rank))",
            source);
        auto runtime = RunPlan(root);
        std::multiset<std::tuple<int64_t, int64_t, int64_t>> kept;
        TRowSet result{};
        while (runtime->Next(result)) {
            ASSERT_EQ(result.ColumnCount, 3);
            const auto* keys = reinterpret_cast<const int64_t*>(result.Columns[0].Data);
            const auto* orders = reinterpret_cast<const int64_t*>(result.Columns[1].Data);
            const auto* ranks = reinterpret_cast<const int64_t*>(result.Columns[2].Data);
            for (int64_t row = 0; row < result.RowCount; ++row) {
                kept.emplace(keys[row], IsValid(result.Columns[1], row) ? orders[row] : Null, ranks[row]);
            }
            Release(&result);
        }
        EXPECT_EQ(kept, expected) << partitions;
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
    std::vector<std::array<std::vector<int64_t>, 2>> values = {{{{1, 2, 1}, {5, 3, 2}}}, {{{2}, {4}}}};
    std::vector<std::array<TColumn, 2>> columns;
    for (auto& batch : values) {
        columns.push_back({
            TColumn{.Data = reinterpret_cast<char*>(batch[0].data())},
            TColumn{.Data = reinterpret_cast<char*>(batch[1].data())},
        });
    }
    int released = 0;
    TKernelHeap heap;
    TKernelHeapScope scope(heap);
    TOneToOneConnection input(values.size());
    TOneToOneConnection output(2);
    TKernelTask task(Code(false),
        {TInputPort{.Connection = &input}}, TOutputPort{.Connection = &output});
    for (size_t i = 0; i < values.size(); ++i) {
        ASSERT_TRUE(input.Push(0, TRowSet{
            .ColumnCount = 2,
            .RowCount = static_cast<int64_t>(values[i][0].size()),
            .Columns = columns[i].data(),
            .Destroy = CountRelease,
            .Private = &released,
            .RefCount = 1,
        }));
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
    ASSERT_EQ(result.RowCount, 4);
    ASSERT_EQ(result.ColumnCount, 3);
    // Sorted by (k, v): (1,2) (1,5) (2,3) (2,4).
    const auto* sums = reinterpret_cast<const int64_t*>(result.Columns[2].Data);
    EXPECT_EQ(std::vector<int64_t>(sums, sums + 4), (std::vector<int64_t>{2, 7, 3, 7}));
    Release(&result);
}

// A key range of the range scheme reads its carries on input 1 after the end of
// its rows. A carry is one row of a route lane: the rows, the sum and the count
// of values of the range's first partition that precede the range.
TEST_P(WindowKernelTask, FoldsTheCarriesIntoTheFirstPartition) {
    std::array<std::vector<int64_t>, 2> values = {{{3, 2, 2}, {7, 5, 3}}};
    std::array<TColumn, 2> columns = {
        TColumn{.Data = reinterpret_cast<char*>(values[0].data())},
        TColumn{.Data = reinterpret_cast<char*>(values[1].data())},
    };
    std::array<std::array<int64_t, 3>, 2> states = {{{2, 10, 2}, {1, 4, 1}}};
    std::array<std::array<TColumn, 3>, 2> stateColumns;
    int released = 0;
    const auto batch = [&](auto& batchColumns, int64_t rows) {
        return TRowSet{
            .ColumnCount = static_cast<int64_t>(batchColumns.size()),
            .RowCount = rows,
            .Columns = batchColumns.data(),
            .Destroy = CountRelease,
            .Private = &released,
            .RefCount = 1,
        };
    };
    TKernelHeap heap;
    TKernelHeapScope scope(heap);
    TOneToOneConnection rows(1);
    TOneToOneConnection carries(states.size());
    TOneToOneConnection output(2);
    TKernelTask task(Code(true),
        {TInputPort{.Connection = &rows}, TInputPort{.Connection = &carries}},
        TOutputPort{.Connection = &output});
    ASSERT_TRUE(rows.Push(0, batch(columns, 3)));
    rows.Finish(0);

    // Reads the rows to their end and asks for the carries.
    EXPECT_EQ(task.Execute(), ETaskResult::NEED_DATA);
    for (size_t lane = 0; lane < states.size(); ++lane) {
        for (size_t c = 0; c < states[lane].size(); ++c) {
            stateColumns[lane][c] = TColumn{.Data = reinterpret_cast<char*>(&states[lane][c])};
        }
        ASSERT_TRUE(carries.Push(0, batch(stateColumns[lane], 1)));
    }
    EXPECT_EQ(task.Execute(), ETaskResult::NEED_DATA);
    EXPECT_EQ(released, 0);
    carries.Finish(0);
    EXPECT_EQ(task.Execute(), ETaskResult::OK);
    EXPECT_EQ(released, 3);
    EXPECT_EQ(task.Execute(), ETaskResult::FINISHED);
    TRowSet result{};
    ASSERT_EQ(output.Fetch(0, result), EFetchResult::OK);
    ASSERT_EQ(result.RowCount, 3);
    // Sorted by (k, v): (2,3) (2,5) (3,7); the carries add 10 + 4 to partition 2.
    const auto* sums = reinterpret_cast<const int64_t*>(result.Columns[2].Data);
    EXPECT_EQ(std::vector<int64_t>(sums, sums + 3), (std::vector<int64_t>{17, 22, 7}));
    Release(&result);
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
