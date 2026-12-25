#include <gtest/gtest.h>

#include <qdb/io/rowset.h>
#include <qdb/kernel/annotate_type.h>
#include <qdb/kernel/compiler.h>
#include <qdb/kernel/finalize.h>
#include <qdb/kernel/spec.h>
#include <qdb/kernel/execution_context.h>
#include <qdb/kernel/vm_program.h>

#include <qumir/codegen/llvm/llvm_initializer.h>
#include <qumir/parser/core/lexer.h>
#include <qumir/parser/core/parser.h>
#include <qumir/parser/type.h>

#include <array>
#include <cstdint>
#include <map>
#include <sstream>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include "stage_kernel_test_util.h"
#include "test_types.h"

using namespace NQdb;
using namespace NQumir::NAst;

namespace {

TExprPtr Parse(const std::string& source) {
    std::istringstream input(source);
    NCore::TTokenStream tokens(input);
    NCore::TParser parser(TestTypes());
    auto parsed = parser.Parse(tokens);
    if (!parsed) {
        throw std::runtime_error(parsed.error().ToString());
    }
    return std::move(*parsed);
}

const TStructType& KeyValueType() {
    return *TestTypes().MakeStruct({
        {"k", TestTypes().MakeInteger(TIntegerType::I64)},
        {"v", TestTypes().MakeInteger(TIntegerType::I64)},
    });
}

struct TKeyValueBatch {
    std::vector<int64_t> Keys;
    std::vector<int64_t> Values;
    std::array<TColumn, 2> Columns{};

    TRowSet RowSet(uint8_t* selection = nullptr) {
        Columns = {
            TColumn{.Data = reinterpret_cast<char*>(Keys.data())},
            TColumn{.Data = reinterpret_cast<char*>(Values.data())},
        };
        return TRowSet{
            .ColumnCount = 2,
            .RowCount = static_cast<int64_t>(Keys.size()),
            .Columns = Columns.data(),
            .Selection = selection,
            .RefCount = 1,
        };
    }
};

std::vector<int64_t> RunProject(EKernelBackend backend) {
    const auto& inputType = KeyValueType();
    std::vector<TExprPtr> exprs = {Parse("(+ (* k 10) v)")};
    std::vector<TTypePtr> types = {NKernel::AnnotateExprType(TestTypes(), exprs[0], inputType, TestAnnotation())};
    TKernelCompiler compiler({.Types = SharedTestTypes(), .Annotation = TestAnnotation(), .Backend = backend});
    auto kernel = NTest::CompileProjectKernel(compiler,
        NKernel::BuildProjectKernelSpec(TestTypes(), TestAnnotation(), inputType, exprs, types));
    TKeyValueBatch batch{.Keys = {1, 2, 3}, .Values = {7, 8, 9}};
    auto output = NTest::ExecuteProjectKernel(kernel, batch.RowSet(), {8});
    const auto* values = reinterpret_cast<const int64_t*>(output.Columns[0].Data);
    std::vector<int64_t> result(values, values + batch.Keys.size());
    Release(&output);
    return result;
}

// The VM aggregate stage of sum(v) by k, as a task over `input`.
std::unique_ptr<NScheduler::TKernelTask> SumByKeyTask(
    NScheduler::TOneToOneConnection& input, NScheduler::TOneToOneConnection& output)
{
    std::vector<TAggregateSpec> aggs = {{
        .Name = "s",
        .Func = "sum",
        .Arg = NQumir::MakeIntrusive<TIdentExpr>(NQumir::TLocation{}, "v"),
    }};
    TKernelCompiler compiler({.Types = SharedTestTypes(), .Annotation = TestAnnotation(), .Backend = EKernelBackend::Vm});
    const auto kernels = NTest::CompileAggregateKernel(compiler,
        NKernel::BuildAggregateKernelSpec(TestTypes(), TestAnnotation(), KeyValueType(), {"k"}, aggs));
    return std::make_unique<NScheduler::TKernelTask>(
        std::make_shared<NScheduler::TKernelCode>(NScheduler::TKernelCode{
            .Slot = kernels.Slot, .Words = NTest::AggregateWords(kernels)}),
        std::vector{NScheduler::TInputPort{.Connection = &input}}, NScheduler::TOutputPort{.Connection = &output});
}

} // namespace

TEST(KernelVm, ProjectMatchesLlvm) {
    const auto vm = RunProject(EKernelBackend::Vm);
    EXPECT_EQ(vm, RunProject(EKernelBackend::Llvm));
    EXPECT_EQ(vm, (std::vector<int64_t>{17, 28, 39}));
}

// Abandoned state belongs to the heap, without calling a teardown kernel.
TEST(KernelVm, UnfinishedAggregateUsesHeapCleanup) {
    TExecutionState state(1);
    TExecutionContext worker{.State = &state};
    auto& heap = state.Heap(0);
    {
        TTaskExecutionGuard pin(worker, 0);
        NScheduler::TOneToOneConnection input(1);
        NScheduler::TOneToOneConnection output(1);
        auto task = SumByKeyTask(input, output);
        TKeyValueBatch batch{.Keys = {1, 2}, .Values = {3, 4}};
        ASSERT_TRUE(input.Push(0, batch.RowSet()));
        // The batch is folded, then the task waits for more.
        EXPECT_EQ(task->Execute(), NScheduler::ETaskResult::NEED_DATA);
        EXPECT_GT(heap.Bytes(), 0u);
    }
    EXPECT_GT(heap.Bytes(), 0u);
    heap.Reset();
    EXPECT_EQ(heap.Bytes(), 0u);
}

TEST(KernelVm, AggregateMigratesAndOutputOutlivesExecutionState) {
    TRowSet result{};
    {
        TExecutionState state(1);
        TExecutionContext first{.State = &state};
        TExecutionContext second{.State = &state};
        NScheduler::TOneToOneConnection input(1);
        NScheduler::TOneToOneConnection output(1);
        auto task = SumByKeyTask(input, output);
        TKeyValueBatch batch{.Keys = {1, 2, 1}, .Values = {10, 20, 30}};
        ASSERT_TRUE(input.Push(0, batch.RowSet()));
        {
            TTaskExecutionGuard pin(first, 0);
            EXPECT_EQ(task->Execute(), NScheduler::ETaskResult::NEED_DATA);
            ASSERT_TRUE(first.Vm);
            EXPECT_GT(state.Heap(0).Bytes(), 0u);
        }
        input.Finish(0);
        {
            TTaskExecutionGuard pin(second, 0);
            EXPECT_EQ(task->Execute(), NScheduler::ETaskResult::FINISHED);
            ASSERT_TRUE(second.Vm);
            EXPECT_NE(first.Vm, second.Vm);
        }
        ASSERT_EQ(output.Fetch(0, result), NScheduler::EFetchResult::OK);
    }
    ASSERT_EQ(result.RowCount, 2);
    const auto* keys = reinterpret_cast<const int64_t*>(result.Columns[0].Data);
    const auto* sums = reinterpret_cast<const int64_t*>(result.Columns[1].Data);
    std::map<int64_t, int64_t> groups;
    for (int64_t row = 0; row < result.RowCount; ++row) {
        groups.emplace(keys[row], sums[row]);
    }
    EXPECT_EQ(groups, (std::map<int64_t, int64_t>{{1, 40}, {2, 20}}));
    Release(&result);
}

// Workers may each run the same program; their instances are independent.
TEST(KernelVm, ContextsShareOneProgram) {
    TKernelCompiler compiler({.Types = SharedTestTypes(), .Annotation = TestAnnotation(), .Backend = EKernelBackend::Vm});
    auto kernel = NTest::CompileFilterKernel(compiler, NKernel::BuildFilterKernelSpec(TestTypes(), TestAnnotation(),
        KeyValueType(), Parse("(> v 2)")));
    TKeyValueBatch batch{.Keys = {1, 2}, .Values = {3, 1}};
    TExecutionState state(1);
    std::array<TExecutionContext, 2> workers{{{.State = &state}, {.State = &state}}};
    for (auto& worker : workers) {
        TTaskExecutionGuard pin(worker, 0);
        auto selection = NTest::FilterSelection(kernel, batch.RowSet());
        auto instance = worker.Vm;
        ASSERT_TRUE(instance);
        selection = NTest::FilterSelection(kernel, batch.RowSet());
        EXPECT_EQ(worker.Vm, instance);
        EXPECT_NE(selection[0], 0);
        EXPECT_EQ(selection[1], 0);
    }
    EXPECT_NE(workers[0].Vm, workers[1].Vm);
}

TEST(KernelVm, KernelProgramHasNoModuleConstructor) {
    std::vector<TGeneratedKernel> kernels;
    TKernelCompiler compiler({.Types = SharedTestTypes(), .Annotation = TestAnnotation(), .Sink = &kernels, .BindNow = false});
    NTest::CompileAggregateKernel(compiler, NKernel::BuildAggregateKernelSpec(TestTypes(), TestAnnotation(), KeyValueType(), {"k"}, {}));
    NTest::CompileFilterKernel(compiler, NKernel::BuildFilterKernelSpec(TestTypes(), TestAnnotation(), KeyValueType(), Parse("(> v 2)")));
    FinalizeKernels(
        kernels, SharedTestTypes(), TestAnnotation(), EKernelBackend::Vm);
    ASSERT_TRUE(kernels.front().Slot->Vm);
    // Kernels hold no module state, so an instance needs no constructor run.
    EXPECT_EQ(kernels.front().Slot->Vm->Module.ModuleConstructorFunctionId, -1);
    // Both kernels share one prepared program.
    EXPECT_EQ(kernels.front().Slot->Vm, kernels.back().Slot->Vm);
}

TEST(KernelVm, RefinalizingForAnotherBackendThrows) {
    std::vector<TGeneratedKernel> kernels;
    TKernelCompiler compiler({.Types = SharedTestTypes(), .Annotation = TestAnnotation(), .Sink = &kernels, .BindNow = false});
    NTest::CompileFilterKernel(compiler, NKernel::BuildFilterKernelSpec(TestTypes(), TestAnnotation(), KeyValueType(), Parse("(> v 2)")));
    const auto annotation = TestAnnotation();
    FinalizeKernels(kernels, SharedTestTypes(), annotation, EKernelBackend::Vm);
    EXPECT_NO_THROW(FinalizeKernels(kernels, SharedTestTypes(), annotation, EKernelBackend::Vm));
    EXPECT_THROW(FinalizeKernels(kernels, SharedTestTypes(), annotation, EKernelBackend::Llvm), std::logic_error);
}

int main(int argc, char** argv) {
    ::testing::InitGoogleTest(&argc, argv);
    NQumir::NCodeGen::TLLVMInitializer llvmInit;
    return RUN_ALL_TESTS();
}
