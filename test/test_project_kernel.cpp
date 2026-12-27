#include <gtest/gtest.h>

#include <qdb/io/rowset.h>
#include <qdb/exec/runtime_context.h>
#include <qdb/kernel/compiler.h>
#include <qdb/kernel/annotate_type.h>
#include <qdb/kernel/spec.h>
#include <qdb/modules/qumirdb_runtime.h>
#include <qdb/modules/qumirdb_types.h>
#include <qdb/plan/types/nullable.h>
#include <qdb/scheduler/connections/local.h>
#include <qdb/scheduler/tasks/runtime_adapter.h>
#include <qdb/utils/regex.h>

#include <qumir/codegen/llvm/llvm_initializer.h>
#include <qumir/parser/core/lexer.h>
#include <qumir/parser/core/parser.h>
#include <qumir/parser/type.h>

#include <array>
#include <limits>
#include <memory>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

#include "stage_kernel_test_util.h"
#include "test_types.h"

using namespace NQdb;
using namespace NQumir::NAst;

namespace {

TExprPtr Parse(const std::string& src) {
    std::istringstream in(src);
    NCore::TTokenStream tokens(in);
    NCore::TParser parser(TestTypes());
    auto parsed = parser.Parse(tokens);
    if (!parsed) {
        throw std::runtime_error(parsed.error().ToString());
    }
    return *parsed;
}

} // namespace

TEST(ProjectKernel, ComputesF64AndI64Columns) {
    // Input: p (f64), d (f64), k (i64).
    const auto& inputType = *TestTypes().MakeStruct({
        {"p", TestTypes().MakeFloat()},
        {"d", TestTypes().MakeFloat()},
        {"k", TestTypes().MakeInteger(TIntegerType::I64)},
    });

    // Computed: disc = p * (1.0 - d)  [f64];  bumped = k + 100  [i64].
    std::vector<TExprPtr> exprs = {Parse("(* p (- 1.0 d))"), Parse("(+ k 100)")};
    std::vector<TTypePtr> types;
    for (auto& e : exprs) {
        types.push_back(NKernel::AnnotateExprType(TestTypes(), e, inputType, TestAnnotation()));
    }
    ASSERT_TRUE(TMaybeType<TFloatType>(types[0]));
    ASSERT_TRUE(TMaybeType<TIntegerType>(types[1]));

    TKernelCompiler compiler({.Types = SharedTestTypes(), .Annotation = TestAnnotation()});
    auto kernel = NTest::CompileProjectKernel(compiler,
        NKernel::BuildProjectKernelSpec(TestTypes(), TestAnnotation(), inputType, exprs, types));

    std::array<double, 3> p = {100.0, 200.0, 50.0};
    std::array<double, 3> d = {0.1, 0.05, 0.2};
    std::array<int64_t, 3> k = {5, 6, 7};
    std::array<TColumn, 3> cols = {
        TColumn{.Data = reinterpret_cast<char*>(p.data())},
        TColumn{.Data = reinterpret_cast<char*>(d.data())},
        TColumn{.Data = reinterpret_cast<char*>(k.data())},
    };
    TRowSet batch{.ColumnCount = 3, .RowCount = 3, .Columns = cols.data(), .RefCount = 1};

    auto output = NTest::ExecuteProjectKernel(kernel, batch, {8, 8});
    ASSERT_EQ(output.ColumnCount, 2);
    const auto* outDisc = reinterpret_cast<const double*>(output.Columns[0].Data);
    const auto* outBumped = reinterpret_cast<const int64_t*>(output.Columns[1].Data);
    for (int i = 0; i < 3; ++i) {
        EXPECT_DOUBLE_EQ(outDisc[i], p[i] * (1.0 - d[i]));
        EXPECT_EQ(outBumped[i], k[i] + 100);
    }
    Release(&output);
}

TEST(ProjectKernel, CompilesFromKernelSpec) {
    const auto& inputType = *TestTypes().MakeStruct({
        {"value", TestTypes().MakeInteger(TIntegerType::I64)},
    });
    std::vector<TExprPtr> exprs = {Parse("(+ value 10)")};
    std::vector<TTypePtr> types = {
        NKernel::AnnotateExprType(TestTypes(), exprs[0], inputType, TestAnnotation()),
    };
    auto spec = NKernel::BuildProjectKernelSpec(TestTypes(), TestAnnotation(), inputType, exprs, types);
    auto kernel = NTest::CompileProjectKernel(TKernelCompiler({.Types = SharedTestTypes(), .Annotation = TestAnnotation()}), spec);

    std::array<int64_t, 3> values = {1, 2, 3};
    std::array<TColumn, 1> cols = {
        TColumn{.Data = reinterpret_cast<char*>(values.data())},
    };
    TRowSet batch{.ColumnCount = 1, .RowCount = 3, .Columns = cols.data(), .RefCount = 1};
    auto output = NTest::ExecuteProjectKernel(kernel, batch, {8});
    const auto* result = reinterpret_cast<const int64_t*>(output.Columns[0].Data);
    EXPECT_EQ(std::vector<int64_t>(result, result + 3), (std::vector<int64_t>{11, 12, 13}));
    Release(&output);
}

TEST(ProjectKernel, CastsIntegerIfBranchesBeforeLoweringPhi) {
    const auto& inputType = *TestTypes().MakeStruct({
        {"d", TestTypes().MakeInteger(TIntegerType::I32)},
        {"qty", TestTypes().MakeInteger(TIntegerType::I32)},
    });
    std::vector<TExprPtr> exprs = {
        Parse("(if (< d (: 10 i32)) qty 0)"),
    };
    std::vector<TTypePtr> types = {
        NKernel::AnnotateExprType(TestTypes(), exprs[0], inputType, TestAnnotation()),
    };
    auto spec = NKernel::BuildProjectKernelSpec(TestTypes(), TestAnnotation(), inputType, exprs, types);
    auto kernel = NTest::CompileProjectKernel(TKernelCompiler({.Types = SharedTestTypes(), .Annotation = TestAnnotation()}), spec);

    std::array<int32_t, 3> d = {5, 10, 3};
    std::array<int32_t, 3> qty = {11, 22, 33};
    std::array<TColumn, 2> cols = {
        TColumn{.Data = reinterpret_cast<char*>(d.data())},
        TColumn{.Data = reinterpret_cast<char*>(qty.data())},
    };
    TRowSet batch{.ColumnCount = 2, .RowCount = 3, .Columns = cols.data(), .RefCount = 1};
    // The native annotator unifies the branches (i32 qty, i64 literal 0) to i64.
    auto output = NTest::ExecuteProjectKernel(kernel, batch, {8});
    const auto* result = reinterpret_cast<const int64_t*>(output.Columns[0].Data);
    EXPECT_EQ(std::vector<int64_t>(result, result + 3), (std::vector<int64_t>{11, 0, 33}));
    Release(&output);
}

TEST(ProjectKernel, RegexpReplaceUsesCompiledQueryHandle) {
    const auto& inputType = *TestTypes().MakeStruct({
        {"url", TestTypes().Make<TStringType>()},
    });
    std::vector<TExprPtr> exprs = {Parse(
        "(call regexp_replace url "
        "(cast \"^https?://(?:www\\\\.)?([^/]+)/.*$\" StringView) "
        "(cast \"\\\\1\" StringView))")};
    ASSERT_TRUE(TMaybeType<TStringType>(
        NKernel::AnnotateExprType(TestTypes(), exprs[0], inputType, TestAnnotation())));
    std::vector<TTypePtr> types = {
        TestTypes().MakeNamed("StringView", nullptr),
    };
    auto runtime = std::make_shared<TRuntimeContext>();
    auto spec = NKernel::BuildProjectKernelSpec(TestTypes(), TestAnnotation(),
        inputType, exprs, types, runtime.get());
    auto kernel = NTest::CompileProjectKernel(TKernelCompiler(TKernelCompilerOptions{
        .Types = SharedTestTypes(), .Annotation = TestAnnotation(), .RuntimeContext = runtime,
    }), spec);

    const std::array<std::string_view, 3> values = {
        "https://www.example.com/a",
        "http://openai.com/x",
        "not-a-url",
    };
    std::string data;
    std::array<int64_t, 4> offsets{};
    for (size_t i = 0; i < values.size(); ++i) {
        data += values[i];
        offsets[i + 1] = static_cast<int64_t>(data.size());
    }
    std::array<TColumn, 1> columns = {
        TColumn{
            .Data = data.data(),
            .Offsets = offsets.data(),
            .OffsetWidth = 8,
        },
    };
    TRowSet batch{
        .ColumnCount = 1,
        .RowCount = static_cast<int64_t>(values.size()),
        .Columns = columns.data(),
        .RefCount = 1,
    };
    auto output = NTest::ExecuteProjectKernel(
        kernel, batch, {sizeof(TStringView)}, {true}, runtime->Regexes.Handles());
    const auto& result = output.Columns[0];
    const auto* resultOffsets = static_cast<const int64_t*>(result.Offsets);
    auto text = [&](size_t i) {
        return std::string_view(
            result.Data + resultOffsets[i],
            static_cast<size_t>(resultOffsets[i + 1] - resultOffsets[i]));
    };
    EXPECT_EQ(text(0), "example.com");
    EXPECT_EQ(text(1), "openai.com");
    EXPECT_EQ(text(2), "not-a-url");
    EXPECT_EQ(runtime->Regexes.Specs().size(), 1u);
    Release(&output);
}

TEST(ProjectKernel, PcreUsesExplicitMatchContexts) {
    NUtils::TRegex regex("(a)(b)?");
    NUtils::TRegexContext first;
    NUtils::TRegexContext second;
    auto ab = regex.Search(first, "xab");
    auto a = regex.Search(second, "ya");
    ASSERT_TRUE(ab);
    ASSERT_TRUE(a);
    EXPECT_EQ(ab->Capture(2)->End - ab->Capture(2)->Begin, 1u);
    EXPECT_FALSE(a->Capture(2));
    EXPECT_THROW(NUtils::TRegex("("), NUtils::TRegexError);
}

namespace {

void CountRelease(TRowSet* rowSet) {
    ++*static_cast<int*>(rowSet->Private);
}

// The project stage of #298 over a column "value": output column 0 passes it on,
// column 1 is the computed expression of width 8.
class ProjectKernelTask : public testing::TestWithParam<EKernelBackend> {
protected:
    NTest::TStepKernel Compile(const std::string& expression, bool nullable = false) const {
        TTypePtr valueType = TestTypes().MakeInteger(TIntegerType::I64);
        if (nullable) {
            valueType = MakeNullableType(TestTypes(), valueType);
        }
        const auto& inputType = *TestTypes().MakeStruct({{"value", valueType}});
        std::vector<TExprPtr> exprs = {Parse(expression)};
        std::vector<TTypePtr> types = {
            NKernel::AnnotateExprType(TestTypes(), exprs[0], inputType, TestAnnotation())};
        TKernelCompiler compiler({
            .Types = SharedTestTypes(), .Annotation = TestAnnotation(), .Backend = GetParam()});
        return NTest::CompileProjectKernel(compiler,
            NKernel::BuildProjectKernelSpec(TestTypes(), TestAnnotation(), inputType, exprs, types));
    }

    static std::vector<int64_t> Words(const NTest::TStepKernel& kernel, bool nullable = false) {
        return NTest::StepWords(kernel, TProjectPlanData{
            .Columns = {{.Index = 0}, {.Computed = true, .Index = 0}},
            .ComputedWidths = {8},
            .ComputedIsString = {false},
            .ComputedIsNullable = {nullable},
        });
    }
};

TEST_P(ProjectKernelTask, ProjectsEveryBatchAndReleasesIt) {
    auto kernel = Compile("(+ value 10)");
    std::vector<std::vector<int64_t>> values = {{1, 2, 3}, {5, 6}};
    std::vector<TColumn> columns;
    for (auto& batch : values) {
        columns.push_back(TColumn{.Data = reinterpret_cast<char*>(batch.data())});
    }
    int released = 0;
    // The query's heap, which reclaims the kernel's state.
    TKernelHeap heap;
    TKernelHeapScope scope(heap);
    NScheduler::TOneToOneConnection input(values.size());
    NScheduler::TOneToOneConnection output(values.size() + 1);
    NScheduler::TKernelTask task(
        std::make_shared<NScheduler::TKernelCode>(
            NScheduler::TKernelCode{.Slot = kernel.Slot, .Words = Words(kernel)}),
        std::vector{NScheduler::TInputPort{.Connection = &input}}, NScheduler::TOutputPort{.Connection = &output});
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
    EXPECT_EQ(task.Execute(), NScheduler::ETaskResult::OK);
    EXPECT_EQ(task.Execute(), NScheduler::ETaskResult::OK);
    EXPECT_EQ(task.Execute(), NScheduler::ETaskResult::FINISHED);
    // A kernel's output rides its lane as a row set, never as a watermark.
    std::vector<TRowSet> outputs(values.size());
    NScheduler::TWatermark watermark;
    for (auto& rowSet : outputs) {
        ASSERT_EQ(output.Fetch(0, rowSet, &watermark), NScheduler::EFetchResult::OK);
    }
    auto column = [&](size_t batch, size_t index) {
        const auto* data = reinterpret_cast<const int64_t*>(outputs[batch].Columns[index].Data);
        return std::vector<int64_t>(data, data + outputs[batch].RowCount);
    };
    EXPECT_EQ(column(0, 0), values[0]);
    EXPECT_EQ(column(0, 1), (std::vector<int64_t>{11, 12, 13}));
    EXPECT_EQ(column(1, 1), (std::vector<int64_t>{15, 16}));
    // The outputs hold copies of the rows: each batch is released once its call ends.
    EXPECT_EQ(released, 2);
    for (auto& rowSet : outputs) {
        Release(&rowSet);
    }
}

// The call without input asks for the next output: the project keeps none.
TEST_P(ProjectKernelTask, AnswersTheCallWithoutInputWithNeedInput) {
    auto kernel = Compile("(+ value 10)");
    TKernelHeap heap;
    TKernelHeapScope scope(heap);
    TStringArena strings;
    const auto words = Words(kernel);
    const TKernelParams params{.Strings = &strings, .Words = words.data()};
    auto* state = kernel.Slot->Call<TKernelCreateFn>(0, &params);
    TRowSet output = {};

    EXPECT_EQ(kernel.Slot->Call<TKernelExecuteFn>(
        1, state, KernelNoInput, static_cast<TRowSet*>(nullptr), &output), KernelNeedInput);
    EXPECT_EQ(output.RowCount, 0);
    EXPECT_EQ(output.Private, nullptr);
}

TEST_P(ProjectKernelTask, HandsOnTheSelectedRows) {
    auto kernel = Compile("(+ value 10)");
    std::array<int64_t, 3> values = {1, 2, 3};
    std::array<uint8_t, 3> selection = {1, 0, 1};
    TColumn column{.Data = reinterpret_cast<char*>(values.data())};
    auto output = NTest::ExecuteStageKernel(kernel,
        {.ColumnCount = 1, .RowCount = 3, .Columns = &column, .Selection = selection.data(), .RefCount = 1},
        Words(kernel));
    ASSERT_EQ(output.RowCount, 2);
    EXPECT_EQ(output.Selection, nullptr);
    const auto* passed = reinterpret_cast<const int64_t*>(output.Columns[0].Data);
    const auto* computed = reinterpret_cast<const int64_t*>(output.Columns[1].Data);
    EXPECT_EQ(passed[0], 1);
    EXPECT_EQ(passed[1], 3);
    EXPECT_EQ(computed[0], 11);
    EXPECT_EQ(computed[1], 13);
    Release(&output);
}

TEST_P(ProjectKernelTask, ComputesNullableColumnsWithTheirValidity) {
    auto kernel = Compile("(+ value 10)", /*nullable=*/true);
    std::array<int64_t, 4> values = {1, 2, 3, 4};
    std::array<uint8_t, 1> validity = {0b0101};
    TColumn column{.Data = reinterpret_cast<char*>(values.data()), .Mask = validity.data()};
    auto output = NTest::ExecuteStageKernel(kernel,
        {.ColumnCount = 1, .RowCount = 4, .Columns = &column, .RefCount = 1},
        Words(kernel, /*nullable=*/true));
    ASSERT_NE(output.Columns[1].Mask, nullptr);
    EXPECT_EQ(output.Columns[1].Mask[0] & 0b1111, 0b0101);
    const auto* computed = reinterpret_cast<const int64_t*>(output.Columns[1].Data);
    EXPECT_EQ(computed[0], 11);
    EXPECT_EQ(computed[2], 13);
    Release(&output);
}

// abs fails on the minimum i64: only a selected row raises it, whether the
// selection keeps most rows (one loop over all rows) or few (the masked loop).
TEST_P(ProjectKernelTask, RaisesRowErrorsOfSelectedRowsOnly) {
    auto kernel = Compile("(call abs value)");
    std::array<int64_t, 3> values = {-5, std::numeric_limits<int64_t>::min(), 7};
    TColumn column{.Data = reinterpret_cast<char*>(values.data())};
    std::array<uint8_t, 3> dense = {1, 0, 1};
    std::array<uint8_t, 3> sparse = {0, 0, 1};
    std::array<uint8_t, 3> selected = {1, 1, 1};
    auto run = [&](uint8_t* selection) {
        return NTest::ExecuteStageKernel(kernel,
            {.ColumnCount = 1, .RowCount = 3, .Columns = &column, .Selection = selection, .RefCount = 1},
            Words(kernel));
    };
    auto output = run(dense.data());
    const auto* computed = reinterpret_cast<const int64_t*>(output.Columns[1].Data);
    EXPECT_EQ(computed[0], 5);
    EXPECT_EQ(computed[1], 7);
    Release(&output);
    output = run(sparse.data());
    computed = reinterpret_cast<const int64_t*>(output.Columns[1].Data);
    EXPECT_EQ(computed[0], 7);
    Release(&output);
    // The VM wraps the error in its own type (#977).
    EXPECT_THROW(run(selected.data()), std::exception);
}

INSTANTIATE_TEST_SUITE_P(Backends, ProjectKernelTask, testing::Values(
    EKernelBackend::Llvm,
#ifdef QUMIR_ENABLE_TPDE
    EKernelBackend::Tpde,
#endif
    EKernelBackend::Vm));

} // namespace

int main(int argc, char** argv) {
    ::testing::InitGoogleTest(&argc, argv);
    NQumir::NCodeGen::TLLVMInitializer initializer;
    return RUN_ALL_TESTS();
}
