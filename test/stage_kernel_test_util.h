#pragma once

#include <qdb/exec/kernel_rowset.h>
#include <qdb/exec/plan_data.h>
#include <qdb/exec/planner_helpers.h>
#include <qdb/kernel/compiler.h>
#include <qdb/kernel/execution_context.h>
#include <qdb/kernel/generated.h>
#include <qdb/modules/qumirdb_runtime.h>
#include <qdb/scheduler/connections/local.h>
#include <qdb/scheduler/pipeline_window.h>
#include <qdb/scheduler/tasks/runtime_adapter.h>

#include <gtest/gtest.h>

#include <cstdint>
#include <memory>
#include <numeric>
#include <optional>
#include <stdexcept>
#include <utility>
#include <vector>

namespace NQdb::NTest {

// The backends a kernel suite runs on: the matrix every TEST_P of a kernel stage covers.
inline std::vector<EKernelBackend> KernelBackends()
{
    return {
        EKernelBackend::Llvm,
#ifdef QUMIR_ENABLE_TPDE
        EKernelBackend::Tpde,
#endif
        EKernelBackend::Vm,
    };
}

// A pipeline kernel of one filter or project step, with the layout codes of
// the rows it reads.
struct TStepKernel : TGeneratedKernel {
    std::vector<int64_t> InputLayouts;
};

inline TStepKernel CompileStepKernel(
    TKernelCompiler& compiler, EPipelineStepKind kind, const NKernel::TOperatorKernelSpec& spec)
{
    return {compiler.CompilePipeline({{.Kind = kind, .Spec = &spec}}).Kernel, PipelineLayoutCodes(spec.InputSchemas.at(0))};
}

inline TStepKernel CompileFilterKernel(TKernelCompiler& compiler, const NKernel::TOperatorKernelSpec& spec)
{
    return CompileStepKernel(compiler, EPipelineStepKind::Filter, spec);
}

inline TStepKernel CompileFilterKernel(TKernelCompiler&& compiler, const NKernel::TOperatorKernelSpec& spec)
{
    return CompileFilterKernel(compiler, spec);
}

inline TStepKernel CompileProjectKernel(TKernelCompiler& compiler, const NKernel::TOperatorKernelSpec& spec)
{
    return CompileStepKernel(compiler, EPipelineStepKind::Project, spec);
}

inline TStepKernel CompileProjectKernel(TKernelCompiler&& compiler, const NKernel::TOperatorKernelSpec& spec)
{
    return CompileProjectKernel(compiler, spec);
}

// The words of a pipeline of `step` of kernel, which hands on its rows in
// windows of windowRows rows.
inline std::vector<int64_t> StepWords(
    const TStepKernel& kernel,
    TPipelineStep step,
    int64_t windowRows = NScheduler::FallbackPipelineWindowRows)
{
    std::vector<int64_t> output;
    if (const auto* filter = std::get_if<TFilterPlanData>(&step)) {
        if (!filter->KeptInputColumns) {
            output = kernel.InputLayouts;
        } else {
            for (const auto column : *filter->KeptInputColumns) {
                output.push_back(kernel.InputLayouts.at(column));
            }
        }
    } else {
        const auto& project = std::get<TProjectPlanData>(step);
        for (const auto& column : project.Columns) {
            if (!column.Computed) {
                output.push_back(kernel.InputLayouts.at(column.Index));
            } else if (project.ComputedIsString.at(column.Index)) {
                output.push_back(-1);
            } else {
                output.push_back(static_cast<int64_t>(project.ComputedWidths.at(column.Index)));
            }
        }
    }
    return PipelineStageWords({
        .WindowRows = windowRows,
        .InputLayouts = kernel.InputLayouts,
        .OutputLayouts = std::move(output),
        .Steps = {std::move(step)},
    });
}

// An aggregate kernel as the lowering makes it: the sink of a pipeline of no
// steps, over rows with the layouts of its spec's input.
struct TAggregateKernel : TAggregateKernelMeta {
    std::shared_ptr<TKernelSlot> Slot;
    std::vector<int64_t> InputLayouts;
};

inline TAggregateKernel CompileAggregateKernel(
    TKernelCompiler& compiler,
    const NKernel::TOperatorKernelSpec& spec,
    EPipelineSinkKind kind = EPipelineSinkKind::Aggregate)
{
    const TPipelineSinkSpec sink{.Kind = kind, .Spec = &spec};
    auto pipeline = compiler.CompilePipeline({}, &sink);
    return {*pipeline.Sink, std::move(pipeline.Kernel.Slot), PipelineLayoutCodes(spec.InputSchemas.at(0))};
}

inline TAggregateKernel CompileAggregateKernel(TKernelCompiler&& compiler, const NKernel::TOperatorKernelSpec& spec)
{
    return CompileAggregateKernel(compiler, spec);
}

// The words of an aggregate kernel with `table`, in windows of windowRows rows;
// of a windowed one with `window`.
inline std::vector<int64_t> AggregateWords(
    const TAggregateKernel& kernel,
    const TAggregateTablePlan& table = {},
    int64_t windowRows = NScheduler::FallbackPipelineWindowRows,
    std::optional<TAggregateWindow> window = std::nullopt)
{
    return PipelineStageWords({
        .WindowRows = windowRows,
        .InputLayouts = kernel.InputLayouts,
        .Sink = TPipelineSink{
            .StringMetadataBuffers = kernel.StringMetadataBuffers, .Table = table, .Window = window},
    });
}

// Runs one batch through a stage kernel as TKernelTask does: the batch is lent
// for the call. Returns the output, RowCount 0 for none; Release frees it.
inline TRowSet ExecuteStageKernel(
    const TGeneratedKernel& kernel,
    TRowSet input,
    const std::vector<int64_t>& words,
    void** regexes = nullptr)
{
    // The state lives in the heap of the call, as in a query's task heap.
    TKernelHeap heap;
    TKernelHeapScope scope(heap);
    TStringArena strings;
    const TKernelParams params{.Regexes = regexes, .Strings = &strings, .Words = words.data()};
    auto* state = kernel.Slot->Call<TKernelCreateFn>(0, &params);
    TRowSet output = {};
    const int64_t status = kernel.Slot->Call<TKernelExecuteFn>(1, state, int64_t{0}, &input, &output);
    Release(&input);
    if (status != 0) {
        throw std::logic_error("stage kernel asked for another input");
    }
    AdoptKernelOwnedRowSet(output);
    return output;
}

// Drives a stage kernel as its task does, a batch at a time, so a test can read
// the kernel's reports between batches. `counters` gets its qdb_observe_* reports.
class TStageKernelRun {
public:
    TStageKernelRun(
        std::shared_ptr<TKernelSlot> slot,
        std::vector<int64_t> words,
        TOperatorInstrumentation* counters = nullptr,
        size_t inputs = 1)
        : Counters_(counters)
        , Inputs_(inputs)
        , Task_(
            std::make_shared<NScheduler::TKernelCode>(
                NScheduler::TKernelCode{.Slot = std::move(slot), .Words = std::move(words)}),
            Ports(), NScheduler::TOutputPort{.Connection = &Output_})
    {
    }

    ~TStageKernelRun()
    {
        for (auto& output : Outputs_) {
            Release(&output);
        }
    }

    // Puts a batch, or its end, on the one-batch queue of an input.
    void Push(TRowSet batch, size_t input = 0)
    {
        if (!Inputs_[input].Push(0, std::move(batch))) {
            throw std::logic_error("stage kernel input is full");
        }
    }

    void End(size_t input = 0)
    {
        Inputs_[input].Finish(0);
    }

    // Puts a watermark on the queue of an input.
    void PushWatermark(uint64_t time, size_t input = 0)
    {
        if (!Inputs_[input].PushWatermark(0, {.Time = time})) {
            throw std::logic_error("stage kernel input is full");
        }
    }

    // The watermarks the kernel passed on, each with the count of output batches before it.
    const std::vector<std::pair<size_t, uint64_t>>& Watermarks() const
    {
        return Watermarks_;
    }

    // Whether the kernel took the last batch of an input.
    bool Taken(size_t input) const
    {
        return Inputs_[input].CanPush(0);
    }

    // Runs the kernel over the batch until it asks for the next one.
    void Add(TRowSet batch, size_t input = 0)
    {
        Push(std::move(batch), input);
        Run();
    }

    // Hands over the outputs the kernel made so far; the caller releases them.
    std::vector<TRowSet> TakeOutputs()
    {
        return std::exchange(Outputs_, {});
    }

    // Ends the input, runs the kernel to its end and hands over the outputs
    // not taken yet.
    std::vector<TRowSet> Finish()
    {
        End();
        Run();
        return TakeOutputs();
    }

    // The late window rows the kernel dropped (TKernelTask::LateWindowRows).
    uint64_t LateWindowRows() const
    {
        return Task_.LateWindowRows();
    }

    // Before the first run: keep the windows the kernel closes (TKernelTask::RecordClosedWindows).
    void RecordClosedWindows()
    {
        Task_.RecordClosedWindows();
    }

    // The starts of the windows closed since the last call.
    std::vector<uint64_t> TakeClosedWindows()
    {
        std::vector<uint64_t> starts;
        for (const auto& window : Task_.TakeClosedWindows()) {
            starts.push_back(window.Start);
        }
        return starts;
    }

    // What the kernel holds in the task's heap, its outputs not included.
    size_t HeapBytes()
    {
        return State_.Heap(0).Bytes();
    }

    // One run of the task, which ends with an output at the latest.
    NScheduler::ETaskResult Step()
    {
        TTaskExecutionGuard guard(Context_, 0, Counters_);
        const auto result = Task_.Execute();
        for (;;) {
            TRowSet output{};
            NScheduler::TWatermark watermark;
            const auto fetch = Output_.Fetch(0, output, &watermark);
            if (fetch == NScheduler::EFetchResult::WATERMARK) {
                Watermarks_.emplace_back(Batches_, watermark.Time);
            } else if (fetch == NScheduler::EFetchResult::OK) {
                Outputs_.push_back(output);
                ++Batches_;
            } else {
                return result;
            }
        }
    }

    // Runs the task until it wants a batch or finishes.
    void Run()
    {
        NScheduler::ETaskResult result;
        do {
            result = Step();
        } while (result != NScheduler::ETaskResult::NEED_DATA && result != NScheduler::ETaskResult::FINISHED);
    }

private:
    std::vector<NScheduler::TInputPort> Ports()
    {
        std::vector<NScheduler::TInputPort> ports;
        for (auto& input : Inputs_) {
            ports.push_back(NScheduler::TInputPort{.Connection = &input});
        }
        return ports;
    }

    // The task's heap, which reclaims the kernel's state.
    TExecutionState State_{1};
    TExecutionContext Context_{.State = &State_};
    TOperatorInstrumentation* Counters_;
    // One lane and a queue of one batch each.
    std::vector<NScheduler::TOneToOneConnection> Inputs_;
    NScheduler::TOneToOneConnection Output_{1};
    NScheduler::TKernelTask Task_;
    std::vector<TRowSet> Outputs_;
    size_t Batches_ = 0;
    std::vector<std::pair<size_t, uint64_t>> Watermarks_;
};

// Runs the batches through a stage kernel to its end; the caller releases the
// outputs.
inline std::vector<TRowSet> RunStageKernel(
    std::shared_ptr<TKernelSlot> slot,
    std::vector<int64_t> words,
    std::vector<TRowSet> batches,
    TOperatorInstrumentation* counters = nullptr)
{
    TStageKernelRun run(std::move(slot), std::move(words), counters);
    for (auto& batch : batches) {
        run.Add(batch);
    }
    return run.Finish();
}

// Runs a project kernel whose output columns are all computed, column k being the
// computed column k of the given widths; a string column is a width 16 view buffer.
// The caller releases the output.
inline TRowSet ExecuteProjectKernel(
    const TStepKernel& kernel,
    TRowSet input,
    std::vector<size_t> widths,
    std::vector<bool> isString = {},
    void** regexes = nullptr)
{
    TProjectPlanData plan{.ComputedWidths = std::move(widths), .ComputedIsString = std::move(isString)};
    plan.ComputedIsString.resize(plan.ComputedWidths.size());
    plan.ComputedIsNullable.resize(plan.ComputedWidths.size());
    for (size_t k = 0; k < plan.ComputedWidths.size(); ++k) {
        plan.Columns.push_back({.Computed = true, .Index = static_cast<int32_t>(k)});
    }
    return ExecuteStageKernel(kernel, input, StepWords(kernel, std::move(plan)), regexes);
}

// The selection a filter kernel computes over the rows input.Selection selects,
// 0xff for a row that passes. The kernel reads the input with a column of row
// numbers appended, which the rows that pass hand on. The input stays the
// caller's: the kernel takes an unowned copy.
inline std::vector<uint8_t> FilterSelection(const TStepKernel& kernel, TRowSet input)
{
    std::vector<int64_t> rows(input.RowCount);
    std::iota(rows.begin(), rows.end(), 0);
    std::vector<TColumn> columns(input.Columns, input.Columns + input.ColumnCount);
    columns.push_back(TColumn{.Data = reinterpret_cast<char*>(rows.data())});
    input.Columns = columns.data();
    input.ColumnCount = static_cast<int64_t>(columns.size());
    input.Destroy = nullptr;
    auto numbered = kernel;
    numbered.InputLayouts.push_back(sizeof(int64_t));
    auto output = ExecuteStageKernel(kernel, input, StepWords(numbered, TFilterPlanData{}));
    std::vector<uint8_t> selection(rows.size());
    if (output.RowCount > 0) {
        const auto* passed = reinterpret_cast<const int64_t*>(output.Columns[columns.size() - 1].Data);
        for (int64_t i = 0; i < output.RowCount; ++i) {
            selection[passed[i]] = 0xff;
        }
    }
    Release(&output);
    return selection;
}

// Runs the batches of each input port and their end through a stage kernel with
// TKernelTask, in the heap of the call as in a query's task heap. Returns the
// output batches in order; Release frees them.
inline std::vector<TRowSet> RunKernelTaskPorts(
    std::shared_ptr<TKernelSlot> slot,
    std::vector<int64_t> words,
    std::vector<std::vector<TRowSet>> inputs)
{
    using namespace NScheduler;
    TKernelHeap heap;
    TKernelHeapScope scope(heap);
    std::vector<std::unique_ptr<TOneToOneConnection>> connections;
    std::vector<TInputPort> ports;
    for (auto& batches : inputs) {
        auto& connection = connections.emplace_back(
            std::make_unique<TOneToOneConnection>(batches.size() + 1));
        for (auto& rows : batches) {
            if (!connection->Push(0, std::move(rows))) {
                throw std::logic_error("the input connection is full");
            }
        }
        connection->Finish(0);
        ports.push_back(TInputPort{.Connection = connection.get()});
    }
    TOneToOneConnection output(1);
    TKernelTask task(std::make_shared<TKernelCode>(TKernelCode{.Slot = std::move(slot), .Words = std::move(words)}),
        std::move(ports), TOutputPort{.Connection = &output});
    std::vector<TRowSet> outputs;
    for (;;) {
        const auto result = task.Execute();
        TRowSet rows = {};
        while (output.Fetch(0, rows) == EFetchResult::OK) {
            outputs.push_back(rows);
        }
        if (result == ETaskResult::FINISHED) {
            return outputs;
        }
        if (result == ETaskResult::NEED_DATA) {
            throw std::logic_error("the kernel task waits for input after its end");
        }
    }
}

// The same for a kernel with one input port.
inline std::vector<TRowSet> RunKernelTask(
    std::shared_ptr<TKernelSlot> slot,
    std::vector<int64_t> words,
    std::vector<TRowSet> inputs)
{
    std::vector<std::vector<TRowSet>> ports;
    ports.push_back(std::move(inputs));
    return RunKernelTaskPorts(std::move(slot), std::move(words), std::move(ports));
}

} // namespace NQdb::NTest

// Runs `suite` (a TestWithParam<EKernelBackend>) on every backend of KernelBackends().
#define QDB_INSTANTIATE_BACKEND_TESTS(suite) \
    INSTANTIATE_TEST_SUITE_P(Backends, suite, testing::ValuesIn(::NQdb::NTest::KernelBackends()))
