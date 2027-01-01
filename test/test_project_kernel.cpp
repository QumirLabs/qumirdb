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

#include <limits>
#include <memory>
#include <sstream>
#include <stdexcept>
#include <string>
#include <vector>

#include "stage_kernel_test_util.h"
#include "test_batch.h"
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

// The i64 column that `expression` computes over the batch.
std::vector<int64_t> Compute(const std::string& expression, TBatch batch, const std::vector<std::string>& names) {
    const auto& inputType = batch.Type(names);
    std::vector<TExprPtr> exprs = {Parse(expression)};
    std::vector<TTypePtr> types = {
        NKernel::AnnotateExprType(TestTypes(), exprs[0], inputType, TestAnnotation()),
    };
    auto spec = NKernel::BuildProjectKernelSpec(TestTypes(), TestAnnotation(), inputType, exprs, types);
    auto kernel = NTest::CompileProjectKernel(TKernelCompiler({.Types = SharedTestTypes(), .Annotation = TestAnnotation()}), spec);
    return Values<int64_t>({NTest::ExecuteProjectKernel(kernel, batch, {8})}, 0);
}

} // namespace

TEST(ProjectKernel, ComputesF64AndI64Columns) {
    TBatch batch(F64({100.0, 200.0, 50.0}), F64({0.5, 0.25, 0.125}), I64({5, 6, 7}));
    const auto& inputType = batch.Type({"p", "d", "k"});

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

    EXPECT_EQ((AllRows<double, int64_t>({NTest::ExecuteProjectKernel(kernel, batch, {8, 8})})),
        (TRowsOf<double, int64_t>{{50.0, 105}, {150.0, 106}, {43.75, 107}}));
}

TEST(ProjectKernel, CompilesFromKernelSpec) {
    EXPECT_EQ(Compute("(+ value 10)", TBatch(I64({1, 2, 3})), {"value"}), (std::vector<int64_t>{11, 12, 13}));
}

TEST(ProjectKernel, CastsIntegerIfBranchesBeforeLoweringPhi) {
    // The native annotator unifies the branches (i32 qty, i64 literal 0) to i64.
    EXPECT_EQ(Compute("(if (< d (: 10 i32)) qty 0)", TBatch(I32({5, 10, 3}), I32({11, 22, 33})), {"d", "qty"}),
        (std::vector<int64_t>{11, 0, 33}));
}

TEST(ProjectKernel, RegexpReplaceUsesCompiledQueryHandle) {
    TBatch batch(Str({"https://www.example.com/a", "http://openai.com/x", "not-a-url"}));
    const auto& inputType = batch.Type({"url"});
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

    auto output = NTest::ExecuteProjectKernel(
        kernel, batch, {sizeof(TStringView)}, {true}, runtime->Regexes.Handles());
    EXPECT_EQ(Values<std::string>({output}, 0),
        (std::vector<std::string>{"example.com", "openai.com", "not-a-url"}));
    EXPECT_EQ(runtime->Regexes.Specs().size(), 1u);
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
    std::vector<TBatch> batches = {TBatch(I64({1, 2, 3})), TBatch(I64({5, 6}))};
    int released = 0;
    // The query's heap, which reclaims the kernel's state.
    TKernelHeap heap;
    TKernelHeapScope scope(heap);
    NScheduler::TOneToOneConnection input(batches.size());
    NScheduler::TOneToOneConnection output(batches.size() + 1);
    NScheduler::TKernelTask task(
        std::make_shared<NScheduler::TKernelCode>(
            NScheduler::TKernelCode{.Slot = kernel.Slot, .Words = Words(kernel)}),
        std::vector{NScheduler::TInputPort{.Connection = &input}}, NScheduler::TOutputPort{.Connection = &output});
    for (auto& batch : batches) {
        ASSERT_TRUE(input.Push(0, batch.Once(released)));
    }
    input.Finish(0);

    // An output per batch; the first run also makes the call without input.
    EXPECT_EQ(task.Execute(), NScheduler::ETaskResult::OK);
    EXPECT_EQ(task.Execute(), NScheduler::ETaskResult::OK);
    EXPECT_EQ(task.Execute(), NScheduler::ETaskResult::FINISHED);
    // A kernel's output rides its lane as a row set, never as a watermark.
    std::vector<TRowSet> outputs(batches.size());
    NScheduler::TWatermark watermark;
    for (auto& rowSet : outputs) {
        ASSERT_EQ(output.Fetch(0, rowSet, &watermark), NScheduler::EFetchResult::OK);
    }
    // The outputs hold copies of the rows: each batch is released once its call ends.
    EXPECT_EQ(released, 2);
    EXPECT_EQ((BatchRows<int64_t, int64_t>(std::move(outputs))),
        (std::vector<TRowsOf<int64_t, int64_t>>{{{1, 11}, {2, 12}, {3, 13}}, {{5, 15}, {6, 16}}}));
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
    auto batch = TBatch(I64({1, 2, 3})).Select({1, 0, 1});
    auto output = NTest::ExecuteStageKernel(kernel, batch, Words(kernel));
    EXPECT_EQ(output.Selection, nullptr);
    EXPECT_EQ((AllRows<int64_t, int64_t>({output})), (TRowsOf<int64_t, int64_t>{{1, 11}, {3, 13}}));
}

TEST_P(ProjectKernelTask, ComputesNullableColumnsWithTheirValidity) {
    auto kernel = Compile("(+ value 10)", /*nullable=*/true);
    TBatch batch(I64({1, 2, 3, 4}).Null({1, 3}));
    auto output = NTest::ExecuteStageKernel(kernel, batch, Words(kernel, /*nullable=*/true));
    EXPECT_EQ((AllRows<int64_t, int64_t>({output})),
        (TRowsOf<int64_t, int64_t>{{1, 11}, {std::nullopt, std::nullopt}, {3, 13}, {std::nullopt, std::nullopt}}));
}

// abs fails on the minimum i64: only a selected row raises it, whether the
// selection keeps most rows (one loop over all rows) or few (the masked loop).
TEST_P(ProjectKernelTask, RaisesRowErrorsOfSelectedRowsOnly) {
    auto kernel = Compile("(call abs value)");
    auto run = [&](std::vector<uint8_t> selection) {
        auto batch = TBatch(I64({-5, std::numeric_limits<int64_t>::min(), 7})).Select(std::move(selection));
        return Values<int64_t>({NTest::ExecuteStageKernel(kernel, batch, Words(kernel))}, 1);
    };
    EXPECT_EQ(run({1, 0, 1}), (std::vector<int64_t>{5, 7}));
    EXPECT_EQ(run({0, 0, 1}), (std::vector<int64_t>{7}));
    // The VM wraps the error in its own type (#977).
    EXPECT_THROW(run({1, 1, 1}), std::exception);
}

QDB_INSTANTIATE_BACKEND_TESTS(ProjectKernelTask);

} // namespace

int main(int argc, char** argv) {
    ::testing::InitGoogleTest(&argc, argv);
    NQumir::NCodeGen::TLLVMInitializer initializer;
    return RUN_ALL_TESTS();
}
