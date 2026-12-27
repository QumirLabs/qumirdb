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

std::array<uint8_t, 4> RunStringLiteralFilter(
    const std::string& data,
    const std::array<int32_t, 5>& offsets,
    const std::string& op,
    const std::string& literal,
    bool literalFirst,
    bool castLiteral = false)
{
    std::array<TColumn, 1> columns = {
        TColumn{.Data = const_cast<char*>(data.data()), .Mask = nullptr,
            .Offsets = const_cast<int32_t*>(offsets.data()), .OffsetWidth = 4},
    };
    const auto& inputType = *TestTypes().MakeStruct({
        {"value", TestTypes().Make<TStringType>()},
    });
    auto predicate = ParsePredicate(literalFirst
        ? "(" + op + " \"placeholder\" value)"
        : "(" + op + " value \"placeholder\")");
    auto binary = TMaybeNode<TBinaryExpr>(predicate).Cast();
    auto literalExpr = TMaybeNode<TStringLiteralExpr>(
        literalFirst ? binary->Left() : binary->Right()).Cast();
    literalExpr->Value = literal;
    if (castLiteral) {
        auto cast = NQumir::MakeIntrusive<TCastExpr>(literalExpr->Location,
            NQumir::TIntrusivePtr<TStringLiteralExpr>(literalExpr), TestTypes().Make<TStringType>());
        (literalFirst ? binary->Left() : binary->Right()) = std::move(cast);
    }

    auto kernel = NTest::CompileFilterKernel(TKernelCompiler({.Types = SharedTestTypes(), .Annotation = TestAnnotation()}),
        NKernel::BuildFilterKernelSpec(TestTypes(), TestAnnotation(), inputType, predicate));
    TRowSet rowSet{
        .ColumnCount = static_cast<int64_t>(columns.size()),
        .RowCount = 4,
        .Columns = columns.data(),
        .RefCount = 1,
    };
    const auto selection = NTest::FilterSelection(kernel, rowSet);
    return {selection[0], selection[1], selection[2], selection[3]};
}

std::array<uint8_t, 6> RunNullableIntegerFilter(
    const std::string& predicateSource)
{
    std::array<int64_t, 6> left = {0, 1, 91, 92, 1, 0};
    std::array<int64_t, 6> right = {81, 82, 0, 1, 1, 0};
    std::array<uint8_t, 1> leftMask = {0b00110011};
    std::array<uint8_t, 1> rightMask = {0b00111100};
    std::array<TColumn, 2> columns = {
        TColumn{.Data = reinterpret_cast<char*>(left.data()),
            .Mask = leftMask.data()},
        TColumn{.Data = reinterpret_cast<char*>(right.data()),
            .Mask = rightMask.data()},
    };
    const auto& inputType = *TestTypes().MakeStruct({
        {"left", MakeNullableType(TestTypes(), TestTypes().MakeInteger())},
        {"right", MakeNullableType(TestTypes(), TestTypes().MakeInteger())},
    });
    auto kernel = NTest::CompileFilterKernel(TKernelCompiler({.Types = SharedTestTypes(), .Annotation = TestAnnotation()}),
        NKernel::BuildFilterKernelSpec(TestTypes(), TestAnnotation(),
            inputType, ParsePredicate(predicateSource)));
    TRowSet rowSet{
        .ColumnCount = static_cast<int64_t>(columns.size()),
        .RowCount = 6,
        .Columns = columns.data(),
        .RefCount = 1,
    };
    std::array<uint8_t, 6> selection{};
    std::ranges::copy(NTest::FilterSelection(kernel, rowSet), selection.begin());
    return selection;
}

// A filter over one i64 column "value", run the way the filter operator runs
// it: the batch brings its own selection and leaves with a narrowed one.
class FilterSelection : public testing::Test {
protected:
    // Returns the rows the filter keeps. An empty selection means the batch has
    // none; a non-empty validity bitmap makes the column nullable.
    std::vector<bool> Keep(
        const std::string& predicate,
        std::vector<int64_t> values,
        std::vector<uint8_t> selection,
        std::vector<uint8_t> validity = {})
    {
        TColumn column{
            .Data = reinterpret_cast<char*>(values.data()),
            .Mask = validity.empty() ? nullptr : validity.data(),
        };
        TTypePtr valueType = TestTypes().MakeInteger(TIntegerType::I64);
        if (!validity.empty()) {
            valueType = MakeNullableType(TestTypes(), valueType);
        }
        const auto& inputType = *TestTypes().MakeStruct({{"value", valueType}});
        auto kernel = NTest::CompileFilterKernel(TKernelCompiler({.Types = SharedTestTypes(), .Annotation = TestAnnotation()}),
            NKernel::BuildFilterKernelSpec(TestTypes(), TestAnnotation(), inputType, ParsePredicate(predicate)));
        TRowSet rowSet{
            .ColumnCount = 1,
            .RowCount = static_cast<int64_t>(values.size()),
            .Columns = &column,
            .Selection = selection.empty() ? nullptr : selection.data(),
            .RefCount = 1,
        };
        std::vector<bool> kept;
        for (const auto selected : NTest::FilterSelection(kernel, rowSet)) {
            kept.push_back(selected != 0);
        }
        return kept;
    }
};

TEST_F(FilterSelection, SparseSelectionNarrowsToRowsThatPass) {
    EXPECT_EQ(Keep("(> value 0)", {5, -1, 7, 9, -3, 2}, {1, 1, 0, 0xff, 0, 2}),
        (std::vector<bool>{true, false, false, true, false, true}));
}

TEST_F(FilterSelection, EmptySelectionKeepsNothing) {
    EXPECT_EQ(Keep("(> value 0)", {5, -1, 7}, {0, 0, 0}),
        (std::vector<bool>{false, false, false}));
}

TEST_F(FilterSelection, FullSelectionMatchesNoSelection) {
    const std::vector<bool> expected = {true, false, true, false};
    EXPECT_EQ(Keep("(> value 0)", {5, -1, 7, 0}, {}), expected);
    EXPECT_EQ(Keep("(> value 0)", {5, -1, 7, 0}, {1, 0xff, 2, 1}), expected);
}

TEST_F(FilterSelection, NullValuesStayRejectedUnderSelection) {
    // Rows 1 and 4 are NULL; rows 2 and 4 are not selected.
    EXPECT_EQ(Keep("(> value 0)", {5, 6, 7, -1, 8, 9},
            {1, 1, 0, 1, 0, 1}, {0b00101101}),
        (std::vector<bool>{true, false, false, false, false, true}));
    EXPECT_EQ(Keep("(call qdb_is_null value)", {5, 6, 7, -1, 8, 9},
            {1, 1, 0, 1, 0, 1}, {0b00101101}),
        (std::vector<bool>{false, true, false, false, false, false}));
}

// abs fails on the minimum i64. An earlier operator rejected those rows, so
// the filter must not evaluate them.
TEST_F(FilterSelection, DoesNotEvaluateRejectedRows) {
    const int64_t min = std::numeric_limits<int64_t>::min();
    EXPECT_EQ(Keep("(> (call abs value) 2)", {5, min, -7, 1, min},
            {1, 0, 1, 1, 0}),
        (std::vector<bool>{true, false, true, false, false}));
}

// The kernel owns every byte of its output: a rejected row gets 0 whatever
// the buffer held before.
TEST(FilterKernel, ClearsOutputOfRejectedRows) {
    const std::string data = std::string("a") + "same" + "z" + "same";
    const std::array<int32_t, 5> offsets = {0, 1, 5, 6, 10};
    TColumn column{.Data = const_cast<char*>(data.data()), .Mask = nullptr,
        .Offsets = const_cast<int32_t*>(offsets.data()), .OffsetWidth = 4};
    const auto& inputType = *TestTypes().MakeStruct({
        {"value", TestTypes().Make<TStringType>()},
    });
    auto kernel = NTest::CompileFilterKernel(TKernelCompiler({.Types = SharedTestTypes(), .Annotation = TestAnnotation()}),
        NKernel::BuildFilterKernelSpec(TestTypes(), TestAnnotation(),
            inputType, ParsePredicate("(== value \"same\")")));
    std::array<uint8_t, 4> inputSelection = {0, 1, 0xff, 0};
    TRowSet rowSet{
        .ColumnCount = 1,
        .RowCount = 4,
        .Columns = &column,
        .Selection = inputSelection.data(),
        .RefCount = 1,
    };
    const auto selection = NTest::FilterSelection(kernel, rowSet);

    EXPECT_EQ(selection[0], 0);
    EXPECT_NE(selection[1], 0);
    EXPECT_EQ(selection[2], 0);
    EXPECT_EQ(selection[3], 0);
}

TEST(FilterKernel, ComparesStringColumnsWithoutMutatingLogicalPredicate) {
    const std::string leftData = "absamez";
    const std::string rightData = "basamey";
    std::array<int32_t, 5> offsets = {0, 1, 2, 6, 7};
    std::array<TColumn, 2> columns = {
        TColumn{.Data = const_cast<char*>(leftData.data()), .Mask = nullptr,
            .Offsets = offsets.data(), .OffsetWidth = 4},
        TColumn{.Data = const_cast<char*>(rightData.data()), .Mask = nullptr,
            .Offsets = offsets.data(), .OffsetWidth = 4},
    };
    const auto& inputType = *TestTypes().MakeStruct({
        {"left", TestTypes().Make<TStringType>()},
        {"right", TestTypes().Make<TStringType>()},
    });
    const std::array<std::pair<const char*, std::array<uint8_t, 4>>, 6> cases = {{
        {"==", {0, 0, 0xff, 0}},
        {"!=", {0xff, 0xff, 0, 0xff}},
        {"<", {0xff, 0, 0, 0}},
        {"<=", {0xff, 0, 0xff, 0}},
        {">", {0, 0xff, 0, 0xff}},
        {">=", {0, 0xff, 0xff, 0xff}},
    }};

    for (const auto& [op, expected] : cases) {
        auto predicate = ParsePredicate(
            "(" + std::string(op) + " left right)");
        const std::string logical = NCore::PrintAst(predicate);
        auto kernel = NTest::CompileFilterKernel(TKernelCompiler({.Types = SharedTestTypes(), .Annotation = TestAnnotation()}),
            NKernel::BuildFilterKernelSpec(TestTypes(), TestAnnotation(), inputType, predicate));
        TRowSet rowSet{
            .ColumnCount = static_cast<int64_t>(columns.size()),
            .RowCount = 4,
            .Columns = columns.data(),
            .RefCount = 1,
        };
        EXPECT_EQ(NTest::FilterSelection(kernel, rowSet),
            std::vector<uint8_t>(expected.begin(), expected.end())) << op;
        EXPECT_EQ(NCore::PrintAst(predicate), logical) << op;
    }
}

TEST(FilterKernel, ComparesStringColumnAndLiteralInBothOrders) {
    const std::string data = std::string("a") + "same" + "z" + "same";
    const std::array<int32_t, 5> offsets = {0, 1, 5, 6, 10};
    const std::array<std::pair<const char*, std::array<uint8_t, 4>>, 6> cases = {{
        {"==", {0, 0xff, 0, 0xff}},
        {"!=", {0xff, 0, 0xff, 0}},
        {"<", {0xff, 0, 0, 0}},
        {"<=", {0xff, 0xff, 0, 0xff}},
        {">", {0, 0, 0xff, 0}},
        {">=", {0, 0xff, 0xff, 0xff}},
    }};

    for (const auto& [op, expected] : cases) {
        EXPECT_EQ(RunStringLiteralFilter(data, offsets, op, "same", false),
            expected) << op;
        const std::string reversedOp = op == std::string("<") ? ">"
            : op == std::string("<=") ? ">="
            : op == std::string(">") ? "<"
            : op == std::string(">=") ? "<=" : op;
        EXPECT_EQ(RunStringLiteralFilter(
            data, offsets, reversedOp, "same", true), expected) << op;
    }
}

// A StringView literal carries its codegen length instead of a per-row strlen,
// so bytes after an embedded zero take part in the comparison.
TEST(FilterKernel, StringViewLiteralKeepsItsLength) {
    const std::string literal("a\0b", 3);
    const std::string data = "a" + literal + "z" + "a";
    const std::array<int32_t, 5> offsets = {0, 1, 4, 5, 6};
    std::array<TColumn, 1> columns = {
        TColumn{.Data = const_cast<char*>(data.data()), .Mask = nullptr,
            .Offsets = const_cast<int32_t*>(offsets.data()), .OffsetWidth = 4},
    };
    const auto& inputType = *TestTypes().MakeStruct({
        {"value", TestTypes().Make<TStringType>()},
    });
    auto predicate = ParsePredicate(
        "(== value (cast \"placeholder\" <named StringView>))");
    auto cast = TMaybeNode<TCastExpr>(
        TMaybeNode<TBinaryExpr>(predicate).Cast()->Right()).Cast();
    TMaybeNode<TStringLiteralExpr>(cast->Operand).Cast()->Value = literal;

    std::ostringstream diagnostics;
    TKernelCompiler compiler({.Types = SharedTestTypes(), .Annotation = TestAnnotation(), .Diagnostics = &diagnostics});
    auto kernel = NTest::CompileFilterKernel(compiler,
        NKernel::BuildFilterKernelSpec(TestTypes(), TestAnnotation(), inputType, predicate));
    TRowSet rowSet{
        .ColumnCount = static_cast<int64_t>(columns.size()),
        .RowCount = 4,
        .Columns = columns.data(),
        .RefCount = 1,
    };

    EXPECT_EQ(NTest::FilterSelection(kernel, rowSet), (std::vector<uint8_t>{0, 0xff, 0, 0}));
    EXPECT_NE(diagnostics.str().find("qdb_sv_from_ptr"), std::string::npos);
}

TEST(FilterKernel, AppliesSqlThreeValuedLogicToNullableColumns) {
    EXPECT_EQ(RunNullableIntegerFilter(
        "(&& (== left 1) (== right 1))"),
        (std::array<uint8_t, 6>{0, 0, 0, 0, 0xff, 0}));
    EXPECT_EQ(RunNullableIntegerFilter(
        "(|| (== left 1) (== right 1))"),
        (std::array<uint8_t, 6>{0, 0xff, 0, 0xff, 0xff, 0}));
    EXPECT_EQ(RunNullableIntegerFilter("(! (== left 1))"),
        (std::array<uint8_t, 6>{0xff, 0, 0, 0, 0, 0xff}));
}

TEST(FilterKernel, HandsOnTheRowsThatPassWithTheirHashes) {
    std::array<int64_t, 3> values = {1, 2, -1};
    std::array<uint8_t, 3> inputSelection = {2, 0, 0xff};
    std::array<uint64_t, 3> hashes = {11, 22, 33};
    TColumn column{.Data = reinterpret_cast<char*>(values.data())};
    const auto& inputType = *TestTypes().MakeStruct({
        {"value", TestTypes().MakeInteger(TIntegerType::I64)},
    });
    auto kernel = NTest::CompileFilterKernel(TKernelCompiler({.Types = SharedTestTypes(), .Annotation = TestAnnotation()}),
        NKernel::BuildFilterKernelSpec(TestTypes(), TestAnnotation(), inputType, ParsePredicate("(> value 0)")));
    TRowSet rowSet{
        .ColumnCount = 1,
        .RowCount = 3,
        .Columns = &column,
        .Selection = inputSelection.data(),
        .Hash = hashes.data(),
        .RefCount = 1,
    };
    auto output = NTest::ExecuteStageKernel(kernel, rowSet, NTest::StepWords(kernel, TFilterPlanData{}));
    ASSERT_EQ(output.RowCount, 1);
    EXPECT_EQ(output.Selection, nullptr);
    EXPECT_EQ(reinterpret_cast<const int64_t*>(output.Columns[0].Data)[0], 1);
    ASSERT_NE(output.Hash, nullptr);
    EXPECT_EQ(output.Hash[0], 11u);
    Release(&output);
}

TEST(FilterKernel, InListHoistsNullableLhsGuard) {
    EXPECT_EQ(RunNullableIntegerFilter(
        "(call qdb_in_list left 1 92)"),
        (std::array<uint8_t, 6>{0, 0xff, 0, 0, 0xff, 0}));
    EXPECT_EQ(RunNullableIntegerFilter(
        "(! (call qdb_in_list left 1 92))"),
        (std::array<uint8_t, 6>{0xff, 0, 0, 0, 0, 0xff}));
}

TEST(FilterKernel, InListPreservesNullableItemSemantics) {
    EXPECT_EQ(RunNullableIntegerFilter(
        "(call qdb_in_list left (+ right 1))"),
        (std::array<uint8_t, 6>{0, 0, 0, 0, 0, 0}));
    EXPECT_EQ(RunNullableIntegerFilter(
        "(! (call qdb_in_list left (+ right 1)))"),
        (std::array<uint8_t, 6>{0, 0, 0, 0, 0xff, 0xff}));
}

TEST(FilterKernel, InListPreservesBareNullItemSemantics) {
    EXPECT_EQ(RunNullableIntegerFilter(
        "(call qdb_in_list left 1 (call qdb_sql_null))"),
        (std::array<uint8_t, 6>{0, 0xff, 0, 0, 0xff, 0}));
    EXPECT_EQ(RunNullableIntegerFilter(
        "(! (call qdb_in_list left 1 (call qdb_sql_null)))"),
        (std::array<uint8_t, 6>{0, 0, 0, 0, 0, 0}));
}

TEST(FilterKernel, CompilesFromKernelSpec) {
    std::array<int64_t, 4> values = {0, 1, 2, 3};
    std::array<TColumn, 1> columns = {
        TColumn{.Data = reinterpret_cast<char*>(values.data())},
    };
    const auto& inputType = *TestTypes().MakeStruct({
        {"value", TestTypes().MakeInteger()},
    });
    auto spec = NKernel::BuildFilterKernelSpec(TestTypes(), TestAnnotation(),
        inputType, ParsePredicate("(> value 1)"));
    auto kernel = NTest::CompileFilterKernel(TKernelCompiler({.Types = SharedTestTypes(), .Annotation = TestAnnotation()}), spec);
    TRowSet rowSet{
        .ColumnCount = static_cast<int64_t>(columns.size()),
        .RowCount = 4,
        .Columns = columns.data(),
        .RefCount = 1,
    };

    EXPECT_EQ(NTest::FilterSelection(kernel, rowSet), (std::vector<uint8_t>{0, 0, 0xff, 0xff}));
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

void CountRelease(TRowSet* rowSet) {
    ++*static_cast<int*>(rowSet->Private);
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
    std::vector<std::vector<int64_t>> values = {{0, 2, 3}, {5, 1}};
    std::vector<TColumn> columns;
    for (auto& batch : values) {
        columns.push_back(TColumn{.Data = reinterpret_cast<char*>(batch.data())});
    }
    int released = 0;
    // The query's heap, which reclaims the kernel's state.
    TKernelHeap heap;
    TKernelHeapScope scope(heap);
    TOneToOneConnection input(values.size());
    // Room for every output and the end: a full output blocks the task before its call.
    TOneToOneConnection output(values.size() + 1);
    TKernelTask task(
        std::make_shared<TKernelCode>(TKernelCode{.Slot = kernel.Slot, .Words = NTest::StepWords(kernel, TFilterPlanData{})}),
        {TInputPort{.Connection = &input}}, TOutputPort{.Connection = &output});
    for (size_t i = 0; i < values.size(); ++i) {
        ASSERT_TRUE(input.Push(0, TRowSet{
            .ColumnCount = 1,
            .RowCount = static_cast<int64_t>(values[i].size()),
            .Columns = &columns[i],
            .Destroy = CountRelease,
            .Private = &released,
            .RefCount = 1,
        }));
    }
    input.Finish(0);

    // An output per batch; the first run also makes the call without input.
    EXPECT_EQ(task.Execute(), ETaskResult::OK);
    EXPECT_EQ(task.Execute(), ETaskResult::OK);
    EXPECT_EQ(task.Execute(), ETaskResult::FINISHED);
    std::vector<TRowSet> outputs(values.size());
    for (auto& rows : outputs) {
        ASSERT_EQ(output.Fetch(0, rows), EFetchResult::OK);
    }
    auto passed = [&](size_t batch) {
        const auto* data = reinterpret_cast<const int64_t*>(outputs[batch].Columns[0].Data);
        return std::vector<int64_t>(data, data + outputs[batch].RowCount);
    };
    EXPECT_EQ(passed(0), (std::vector<int64_t>{2, 3}));
    EXPECT_EQ(passed(1), (std::vector<int64_t>{5}));
    // The outputs hold copies of the rows: each batch is released once its call ends.
    EXPECT_EQ(released, 2);
    for (auto& rows : outputs) {
        Release(&rows);
    }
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
    std::vector<int64_t> values = {0, 2, 3};
    std::vector<int64_t> other = {7, 8, 9};
    TColumn columns[] = {
        {.Data = reinterpret_cast<char*>(values.data())},
        {.Data = reinterpret_cast<char*>(other.data())},
    };
    for (const std::vector<int32_t>& keptColumns : {std::vector<int32_t>{1}, std::vector<int32_t>{}}) {
        const auto kept = static_cast<int64_t>(keptColumns.size());
        SCOPED_TRACE(kept);
        auto words = NTest::StepWords(kernel, TFilterPlanData{.KeptInputColumns = keptColumns});
        const TKernelParams params{.Strings = &strings, .Words = words.data()};
        auto* state = kernel.Slot->Call<TKernelCreateFn>(0, &params);
        std::ranges::fill(words, -1);
        int released = 0;
        TRowSet input{.ColumnCount = 2, .RowCount = 3, .Columns = columns,
            .Destroy = CountRelease, .Private = &released, .RefCount = 1};
        TRowSet output = {};

        EXPECT_EQ(kernel.Slot->Call<TKernelExecuteFn>(1, state, int64_t{0}, &input, &output),
            KernelNeedInput);
        ASSERT_EQ(output.ColumnCount, kept);
        ASSERT_EQ(output.RowCount, 2);
        if (kept == 1) {
            const auto* data = reinterpret_cast<const int64_t*>(output.Columns[0].Data);
            EXPECT_EQ(std::vector<int64_t>(data, data + 2), (std::vector<int64_t>{8, 9}));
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
    std::vector<int64_t> first = {0, 2, 3};
    std::vector<int64_t> second = {5, 1};
    TColumn columns[] = {
        {.Data = reinterpret_cast<char*>(first.data())},
        {.Data = reinterpret_cast<char*>(second.data())},
    };
    NTest::TStageKernelRun run(kernel.Slot, NTest::StepWords(kernel, TFilterPlanData{}));
    run.Add(TRowSet{.ColumnCount = 1, .RowCount = 3, .Columns = &columns[0], .RefCount = 1});
    run.PushWatermark(10);
    run.Run();
    run.Add(TRowSet{.ColumnCount = 1, .RowCount = 2, .Columns = &columns[1], .RefCount = 1});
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
        std::vector<int64_t> Values;
        uint64_t Watermark = 0;
    };
    struct TScan {
        std::vector<TScanCall> Calls;
        size_t Next = 0;
        uint64_t Watermark = 0;
        TColumn Column = {};
    };
    auto scan = std::make_shared<TScan>(TScan{.Calls = {
        {.Values = {0, 2, 3, 4, 5}, .Watermark = 10},
        {.Watermark = 10},
        {.Watermark = 15},
        {.Values = {7, 1}, .Watermark = 20},
    }});
    const auto next = [](void* raw, TRowSet& rowSet) {
        auto& state = *static_cast<TScan*>(raw);
        if (state.Next == state.Calls.size()) {
            return ETaskResult::FINISHED;
        }
        auto& call = state.Calls[state.Next++];
        state.Watermark = call.Watermark;
        if (call.Values.empty()) {
            return ETaskResult::WAITING;
        }
        state.Column = {.Data = reinterpret_cast<char*>(call.Values.data())};
        rowSet = {.ColumnCount = 1, .RowCount = static_cast<int64_t>(call.Values.size()),
            .Columns = &state.Column, .RefCount = 1};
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

INSTANTIATE_TEST_SUITE_P(Backends, FilterKernelTask, testing::Values(
    EKernelBackend::Llvm,
#ifdef QUMIR_ENABLE_TPDE
    EKernelBackend::Tpde,
#endif
    EKernelBackend::Vm));

} // namespace

int main(int argc, char** argv) {
    testing::InitGoogleTest(&argc, argv);
    NQumir::NCodeGen::TLLVMInitializer llvmInit;
    return RUN_ALL_TESTS();
}
