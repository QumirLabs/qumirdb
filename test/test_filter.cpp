#include <gtest/gtest.h>

#include <qdb/exec/kernel_rowset.h>
#include <qdb/io/rowset.h>
#include <qdb/kernel/compiler.h>
#include <qdb/kernel/spec.h>
#include <qdb/plan/types/nullable.h>
#include <qdb/scheduler/connections/local.h>
#include <qdb/scheduler/tasks/runtime_adapter.h>

#include <qumir/codegen/llvm/llvm_initializer.h>
#include <qumir/parser/core/lexer.h>
#include <qumir/parser/core/parser.h>
#include <qumir/parser/core/printer.h>
#include <qumir/parser/type.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <limits>
#include <memory>
#include <sstream>
#include <string>
#include <vector>

#include "stage_kernel_test_util.h"
#include "test_batch.h"
#include "test_types.h"
#include "test_util.h"

namespace {

using namespace NQdb;
using namespace NQdb::NScheduler;
using namespace NQumir::NAst;

TExprPtr ParsePredicate(const std::string& source) {
    std::istringstream input(source);
    NCore::TTokenStream tokens(input);
    NCore::TParser parser(TestTypes());
    auto parsed = parser.Parse(tokens);
    if (!parsed) {
        throw std::runtime_error(parsed.error().ToString());
    }
    return std::move(*parsed);
}

NTest::TStepKernel CompileFilter(const TStructType& inputType, const TExprPtr& predicate) {
    return NTest::CompileFilterKernel(TKernelCompiler({.Types = SharedTestTypes(), .Annotation = TestAnnotation()}),
        NKernel::BuildFilterKernelSpec(TestTypes(), TestAnnotation(), inputType, predicate));
}

// The selection of the filter over the batch: 0xff for a row that it keeps.
std::vector<uint8_t> Filter(const std::string& predicate, TBatch batch, const std::vector<std::string>& names) {
    return NTest::FilterSelection(CompileFilter(batch.Type(names), ParsePredicate(predicate)), batch);
}

// Rows 2 and 3 of `left` and rows 0 and 1 of `right` are NULL.
std::vector<uint8_t> RunNullableIntegerFilter(const std::string& predicate) {
    return Filter(predicate,
        TBatch(I64({0, 1, 91, 92, 1, 0}).Null({2, 3}), I64({81, 82, 0, 1, 1, 0}).Null({0, 1})), {"left", "right"});
}

// Filters one column "value", run the way the filter operator runs it: the batch brings
// its own selection and leaves with a narrowed one. An empty selection means that it has none.
std::vector<uint8_t> Keep(
    const std::string& predicate, TTestColumn values, const std::vector<uint8_t>& selection)
{
    return Filter(predicate, TBatch(std::move(values)).Select(selection), {"value"});
}

TEST(FilterSelection, SparseSelectionNarrowsToRowsThatPass) {
    EXPECT_EQ(Keep("(> value 0)", I64({5, -1, 7, 9, -3, 2}), {1, 1, 0, 0xff, 0, 2}),
        (std::vector<uint8_t>{0xff, 0, 0, 0xff, 0, 0xff}));
}

TEST(FilterSelection, EmptySelectionKeepsNothing) {
    EXPECT_EQ(Keep("(> value 0)", I64({5, -1, 7}), {0, 0, 0}), (std::vector<uint8_t>{0, 0, 0}));
}

TEST(FilterSelection, FullSelectionMatchesNoSelection) {
    const std::vector<uint8_t> expected = {0xff, 0, 0xff, 0};
    EXPECT_EQ(Keep("(> value 0)", I64({5, -1, 7, 0}), {}), expected);
    EXPECT_EQ(Keep("(> value 0)", I64({5, -1, 7, 0}), {1, 0xff, 2, 1}), expected);
}

TEST(FilterSelection, NullValuesStayRejectedUnderSelection) {
    // Rows 2 and 4 are not selected.
    const auto values = I64({5, 6, 7, -1, 8, 9}).Null({1, 4});
    EXPECT_EQ(Keep("(> value 0)", values, {1, 1, 0, 1, 0, 1}), (std::vector<uint8_t>{0xff, 0, 0, 0, 0, 0xff}));
    EXPECT_EQ(Keep("(call qdb_is_null value)", values, {1, 1, 0, 1, 0, 1}),
        (std::vector<uint8_t>{0, 0xff, 0, 0, 0, 0}));
}

// abs fails on the minimum i64. An earlier operator rejected those rows, so
// the filter must not evaluate them.
TEST(FilterSelection, DoesNotEvaluateRejectedRows) {
    const int64_t min = std::numeric_limits<int64_t>::min();
    EXPECT_EQ(Keep("(> (call abs value) 2)", I64({5, min, -7, 1, min}), {1, 0, 1, 1, 0}),
        (std::vector<uint8_t>{0xff, 0, 0xff, 0, 0}));
}

// The kernel owns every byte of its output: a rejected row gets 0 whatever
// the buffer held before.
TEST(FilterKernel, ClearsOutputOfRejectedRows) {
    EXPECT_EQ(Keep("(== value \"same\")", Str<int32_t>({"a", "same", "z", "same"}), {0, 1, 0xff, 0}),
        (std::vector<uint8_t>{0, 0xff, 0, 0}));
}

TEST(FilterKernel, ComparesStringColumnsWithoutMutatingLogicalPredicate) {
    TBatch batch(Str<int32_t>({"a", "b", "same", "z"}), Str<int32_t>({"b", "a", "same", "y"}));
    const std::vector<std::pair<std::string, std::vector<uint8_t>>> cases = {
        {"==", {0, 0, 0xff, 0}},
        {"!=", {0xff, 0xff, 0, 0xff}},
        {"<", {0xff, 0, 0, 0}},
        {"<=", {0xff, 0, 0xff, 0}},
        {">", {0, 0xff, 0, 0xff}},
        {">=", {0, 0xff, 0xff, 0xff}},
    };

    for (const auto& [op, expected] : cases) {
        auto predicate = ParsePredicate("(" + op + " left right)");
        const std::string logical = NCore::PrintAst(predicate);
        auto kernel = CompileFilter(batch.Type({"left", "right"}), predicate);
        EXPECT_EQ(NTest::FilterSelection(kernel, batch), expected) << op;
        EXPECT_EQ(NCore::PrintAst(predicate), logical) << op;
    }
}

TEST(FilterKernel, ComparesStringColumnAndLiteralInBothOrders) {
    TBatch batch{Str<int32_t>({"a", "same", "z", "same"})};
    // An operator, the one that gives the same with its operands swapped, and the result.
    const std::vector<std::tuple<std::string, std::string, std::vector<uint8_t>>> cases = {
        {"==", "==", {0, 0xff, 0, 0xff}},
        {"!=", "!=", {0xff, 0, 0xff, 0}},
        {"<", ">", {0xff, 0, 0, 0}},
        {"<=", ">=", {0xff, 0xff, 0, 0xff}},
        {">", "<", {0, 0, 0xff, 0}},
        {">=", "<=", {0, 0xff, 0xff, 0xff}},
    };

    for (const auto& [op, swapped, expected] : cases) {
        EXPECT_EQ(Filter("(" + op + " value \"same\")", batch, {"value"}), expected) << op;
        EXPECT_EQ(Filter("(" + swapped + " \"same\" value)", batch, {"value"}), expected) << op;
    }
}

// A StringView literal carries its codegen length instead of a per-row strlen,
// so bytes after an embedded zero take part in the comparison.
TEST(FilterKernel, StringViewLiteralKeepsItsLength) {
    const std::string literal("a\0b", 3);
    TBatch batch{Str<int32_t>({"a", literal, "z", "a"})};
    auto predicate = ParsePredicate(
        "(== value (cast \"placeholder\" <named StringView>))");
    auto cast = TMaybeNode<TCastExpr>(
        TMaybeNode<TBinaryExpr>(predicate).Cast()->Right()).Cast();
    TMaybeNode<TStringLiteralExpr>(cast->Operand).Cast()->Value = literal;

    std::ostringstream diagnostics;
    TKernelCompiler compiler({.Types = SharedTestTypes(), .Annotation = TestAnnotation(), .Diagnostics = &diagnostics});
    auto kernel = NTest::CompileFilterKernel(compiler,
        NKernel::BuildFilterKernelSpec(TestTypes(), TestAnnotation(), batch.Type({"value"}), predicate));

    EXPECT_EQ(NTest::FilterSelection(kernel, batch), (std::vector<uint8_t>{0, 0xff, 0, 0}));
    EXPECT_NE(diagnostics.str().find("qdb_sv_from_ptr"), std::string::npos);
}

TEST(FilterKernel, AppliesSqlThreeValuedLogicToNullableColumns) {
    EXPECT_EQ(RunNullableIntegerFilter(
        "(&& (== left 1) (== right 1))"),
        (std::vector<uint8_t>{0, 0, 0, 0, 0xff, 0}));
    EXPECT_EQ(RunNullableIntegerFilter(
        "(|| (== left 1) (== right 1))"),
        (std::vector<uint8_t>{0, 0xff, 0, 0xff, 0xff, 0}));
    EXPECT_EQ(RunNullableIntegerFilter("(! (== left 1))"),
        (std::vector<uint8_t>{0xff, 0, 0, 0, 0, 0xff}));
}

TEST(FilterKernel, HandsOnTheRowsThatPassWithTheirHashes) {
    auto batch = TBatch(I64({1, 2, -1})).Select({2, 0, 0xff});
    auto kernel = CompileFilter(batch.Type({"value"}), ParsePredicate("(> value 0)"));
    std::array<uint64_t, 3> hashes = {11, 22, 33};
    TRowSet rowSet = batch;
    rowSet.Hash = hashes.data();
    auto output = NTest::ExecuteStageKernel(kernel, rowSet, NTest::StepWords(kernel, TFilterPlanData{}));
    EXPECT_EQ(output.Selection, nullptr);
    EXPECT_EQ(Rows<int64_t>(output), (TRowsOf<int64_t>{{1}}));
    ASSERT_NE(output.Hash, nullptr);
    EXPECT_EQ(output.Hash[0], 11u);
    Release(&output);
}

TEST(FilterKernel, InListHoistsNullableLhsGuard) {
    EXPECT_EQ(RunNullableIntegerFilter(
        "(call qdb_in_list left 1 92)"),
        (std::vector<uint8_t>{0, 0xff, 0, 0, 0xff, 0}));
    EXPECT_EQ(RunNullableIntegerFilter(
        "(! (call qdb_in_list left 1 92))"),
        (std::vector<uint8_t>{0xff, 0, 0, 0, 0, 0xff}));
}

TEST(FilterKernel, InListPreservesNullableItemSemantics) {
    EXPECT_EQ(RunNullableIntegerFilter(
        "(call qdb_in_list left (+ right 1))"),
        (std::vector<uint8_t>{0, 0, 0, 0, 0, 0}));
    EXPECT_EQ(RunNullableIntegerFilter(
        "(! (call qdb_in_list left (+ right 1)))"),
        (std::vector<uint8_t>{0, 0, 0, 0, 0xff, 0xff}));
}

TEST(FilterKernel, InListPreservesBareNullItemSemantics) {
    EXPECT_EQ(RunNullableIntegerFilter(
        "(call qdb_in_list left 1 (call qdb_sql_null))"),
        (std::vector<uint8_t>{0, 0xff, 0, 0, 0xff, 0}));
    EXPECT_EQ(RunNullableIntegerFilter(
        "(! (call qdb_in_list left 1 (call qdb_sql_null)))"),
        (std::vector<uint8_t>{0, 0, 0, 0, 0, 0}));
}

TEST(FilterKernel, CompilesFromKernelSpec) {
    EXPECT_EQ(Filter("(> value 1)", TBatch(I64({0, 1, 2, 3})), {"value"}), (std::vector<uint8_t>{0, 0, 0xff, 0xff}));
}

TEST(FilterKernel, SkipsThreeValuedLogicForNonNullablePredicate) {
    const auto& inputType = *TestTypes().MakeStruct({
        {"plain", TestTypes().MakeInteger()},
        {"optional", MakeNullableType(TestTypes(), TestTypes().MakeInteger())},
    });
    std::ostringstream diagnostics;
    TKernelCompiler compiler({.Types = SharedTestTypes(), .Annotation = TestAnnotation(), .Diagnostics = &diagnostics});
    auto kernel = NTest::CompileFilterKernel(compiler, NKernel::BuildFilterKernelSpec(TestTypes(), TestAnnotation(),
        inputType, ParsePredicate("(== plain 1)")));
    ASSERT_NE(kernel.Slot, nullptr);
    EXPECT_EQ(diagnostics.str().find("qdb_sql_bool_"), std::string::npos);
    EXPECT_EQ(diagnostics.str().find("filter_truth_state"), std::string::npos);
}

// The template of an operator on the kernel ABI (#298): its real kernel, built
// for each backend, driven by TKernelTask through the status loop.
class FilterKernelTask : public testing::TestWithParam<EKernelBackend> {
protected:
    NTest::TStepKernel Compile() const {
        const auto& inputType = *TestTypes().MakeStruct({{"value", TestTypes().MakeInteger()}});
        TKernelCompiler compiler({
            .Types = SharedTestTypes(), .Annotation = TestAnnotation(), .Backend = GetParam()});
        return NTest::CompileFilterKernel(compiler, NKernel::BuildFilterKernelSpec(TestTypes(), TestAnnotation(),
            inputType, ParsePredicate("(> value 1)")));
    }
};

TEST_P(FilterKernelTask, PacksTheRowsOfEveryBatchAndReleasesIt) {
    auto kernel = Compile();
    std::vector<TBatch> batches = {TBatch(I64({0, 2, 3})), TBatch(I64({5, 1}))};
    int released = 0;
    // The query's heap, which reclaims the kernel's state.
    TKernelHeap heap;
    TKernelHeapScope scope(heap);
    TOneToOneConnection input(batches.size());
    // Room for every output and the end: a full output blocks the task before its call.
    TOneToOneConnection output(batches.size() + 1);
    TKernelTask task(
        std::make_shared<TKernelCode>(TKernelCode{.Slot = kernel.Slot, .Words = NTest::StepWords(kernel, TFilterPlanData{})}),
        {TInputPort{.Connection = &input}}, TOutputPort{.Connection = &output});
    for (auto& batch : batches) {
        ASSERT_TRUE(input.Push(0, batch.Once(released)));
    }
    input.Finish(0);

    // An output per batch; the first run also makes the call without input.
    EXPECT_EQ(task.Execute(), ETaskResult::OK);
    EXPECT_EQ(task.Execute(), ETaskResult::OK);
    EXPECT_EQ(task.Execute(), ETaskResult::FINISHED);
    std::vector<TRowSet> outputs(batches.size());
    for (auto& rows : outputs) {
        ASSERT_EQ(output.Fetch(0, rows), EFetchResult::OK);
    }
    // The outputs hold copies of the rows: each batch is released once its call ends.
    EXPECT_EQ(released, 2);
    EXPECT_EQ(BatchRows<int64_t>(std::move(outputs)), (std::vector<TRowsOf<int64_t>>{{{2}, {3}}, {{5}}}));
}

// The call without input asks for the next output: the filter keeps none, so it
// asks for input 0 and leaves the output empty.
TEST_P(FilterKernelTask, AnswersTheCallWithoutInputWithNeedInput) {
    auto kernel = Compile();
    TKernelHeap heap;
    TKernelHeapScope scope(heap);
    TStringArena strings;
    const auto words = NTest::StepWords(kernel, TFilterPlanData{});
    const TKernelParams params{.Strings = &strings, .Words = words.data()};
    auto* state = kernel.Slot->Call<TKernelCreateFn>(0, &params);
    TRowSet output = {};

    EXPECT_EQ(kernel.Slot->Call<TKernelExecuteFn>(
        1, state, KernelNoInput, static_cast<TRowSet*>(nullptr), &output), KernelNeedInput);
    EXPECT_EQ(output.RowCount, 0);
    EXPECT_EQ(output.Private, nullptr);
}

// Create decodes the words once: execute narrows by them after the host's words
// change, to column 1 or to no column.
TEST_P(FilterKernelTask, DecodesItsWordsOnceAtCreate) {
    auto kernel = Compile();
    kernel.InputLayouts.push_back(sizeof(int64_t));
    TKernelHeap heap;
    TKernelHeapScope scope(heap);
    TStringArena strings;
    for (const std::vector<int32_t>& keptColumns : {std::vector<int32_t>{1}, std::vector<int32_t>{}}) {
        const auto kept = static_cast<int64_t>(keptColumns.size());
        SCOPED_TRACE(kept);
        auto words = NTest::StepWords(kernel, TFilterPlanData{.KeptInputColumns = keptColumns});
        const TKernelParams params{.Strings = &strings, .Words = words.data()};
        auto* state = kernel.Slot->Call<TKernelCreateFn>(0, &params);
        std::ranges::fill(words, -1);
        int released = 0;
        TBatch batch(I64({0, 2, 3}), I64({7, 8, 9}));
        TRowSet input = batch.Once(released);
        TRowSet output = {};

        EXPECT_EQ(kernel.Slot->Call<TKernelExecuteFn>(1, state, int64_t{0}, &input, &output),
            KernelNeedInput);
        ASSERT_EQ(output.ColumnCount, kept);
        ASSERT_EQ(output.RowCount, 2);
        if (kept == 1) {
            EXPECT_EQ(Rows<int64_t>(output), (TRowsOf<int64_t>{{8}, {9}}));
        }
        Release(&input);
        EXPECT_EQ(released, 1);
        DestroyKernelOwnedRowSet(&output);
    }
}

// A pipeline without a sink keeps no row past its batch: a watermark between two batches goes
// out between their outputs.
TEST_P(FilterKernelTask, PassesAWatermarkBetweenItsBatches) {
    auto kernel = Compile();
    TBatch first(I64({0, 2, 3}));
    TBatch second(I64({5, 1}));
    NTest::TStageKernelRun run(kernel.Slot, NTest::StepWords(kernel, TFilterPlanData{}));
    run.Add(first);
    run.PushWatermark(10);
    run.Run();
    run.Add(second);
    auto outputs = run.Finish();

    EXPECT_EQ(run.Watermarks(), (std::vector<std::pair<size_t, uint64_t>>{{1, 10}}));
    ASSERT_EQ(outputs.size(), 2u);
    EXPECT_EQ(outputs[0].RowCount, 2);
    EXPECT_EQ(outputs[1].RowCount, 1);
    for (auto& rows : outputs) {
        Release(&rows);
    }
}

// A pipeline that reads its scan in its task (TSourceTask::ReadWindowed) flushes the scan's
// watermark once the kernel has taken the last window of the batch before it: the rows of
// all its windows go out first. A watermark that rose while the source waits goes out too.
TEST_P(FilterKernelTask, FlushesTheScanWatermarkAfterTheLastWindowOfABatch) {
    auto kernel = Compile();
    // Per call of the source: the rows it hands out, none for WAITING, and its watermark then.
    struct TScanCall {
        std::optional<TBatch> Rows;
        uint64_t Watermark = 0;
    };
    struct TScan {
        std::vector<TScanCall> Calls;
        size_t Next = 0;
        uint64_t Watermark = 0;
    };
    auto scan = std::make_shared<TScan>(TScan{.Calls = {
        {.Rows = TBatch(I64({0, 2, 3, 4, 5})), .Watermark = 10},
        {.Watermark = 10},
        {.Watermark = 15},
        {.Rows = TBatch(I64({7, 1})), .Watermark = 20},
    }});
    const auto next = [](void* raw, TRowSet& rowSet) {
        auto& state = *static_cast<TScan*>(raw);
        if (state.Next == state.Calls.size()) {
            return ETaskResult::FINISHED;
        }
        auto& call = state.Calls[state.Next++];
        state.Watermark = call.Watermark;
        if (!call.Rows) {
            return ETaskResult::WAITING;
        }
        rowSet = *call.Rows;
        return ETaskResult::OK;
    };
    auto code = std::make_shared<TSourceCode>(next, next);
    code->Watermark = [](void* raw) {
        return TWatermark{.Time = static_cast<TScan*>(raw)->Watermark};
    };
    TKernelHeap heap;
    TKernelHeapScope scope(heap);
    TOneToOneConnection output(4);
    // Windows of two rows: the first batch passes the pipeline in three.
    TKernelTask task(
        std::make_shared<TKernelCode>(TKernelCode{
            .Slot = kernel.Slot, .Words = NTest::StepWords(kernel, TFilterPlanData{}, /*windowRows=*/2)}),
        std::make_unique<TSourceTask>(code, scan, TOutputPort{}), TOutputPort{.Connection = &output});

    std::vector<ETaskResult> results;
    std::vector<std::string> items;
    while (results.size() < 20 && (results.empty() || results.back() != ETaskResult::FINISHED)) {
        results.push_back(task.Execute());
        auto taken = LaneItems(output);
        items.insert(items.end(), taken.begin(), taken.end());
    }
    EXPECT_EQ(items, (std::vector<std::string>{"r4", "w10", "w15", "r1", "w20"}));
    EXPECT_EQ(results, (std::vector<ETaskResult>{
        ETaskResult::OK, ETaskResult::OK, ETaskResult::WAITING, ETaskResult::OK, ETaskResult::OK,
        ETaskResult::OK, ETaskResult::FINISHED}));
}

QDB_INSTANTIATE_BACKEND_TESTS(FilterKernelTask);

} // namespace

int main(int argc, char** argv) {
    testing::InitGoogleTest(&argc, argv);
    NQumir::NCodeGen::TLLVMInitializer llvmInit;
    return RUN_ALL_TESTS();
}
