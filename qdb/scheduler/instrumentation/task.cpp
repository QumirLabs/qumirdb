#include <qdb/scheduler/instrumentation/task.h>

#include <qdb/kernel/compiler.h>
#include <qdb/scheduler/lowering/plan_lowerer.h>

#include <algorithm>
#include <ctime>
#include <iomanip>
#include <map>
#include <ostream>
#include <stdexcept>
#include <tuple>

namespace NQdb {
namespace NScheduler {

namespace {

// A string has no fixed width and a bool is one byte of the bit-packed column.
std::vector<int64_t> ColumnWidths(const IConnection& connection) {
    std::vector<int64_t> widths;
    for (const auto& layout : connection.RowLayouts()) {
        widths.push_back(layout.IsString() ? -1 : layout.Bitmap ? 1 : layout.Width);
    }
    return widths;
}

} // namespace

TTaskInstrumentationSetup::TTaskInstrumentationSetup(TTaskNode& node)
    : Node_(node)
{}

void TTaskInstrumentationSetup::Input(TInputPort& port) {
    if (!port.Connection || port.Connection->Auxiliary()) {
        return;
    }
    auto& counter = Node_.Instrumentation->Inputs.emplace_back();
    counter.Kernel = Node_.Instrumentation->Kernel;
    counter.Widths = ColumnWidths(*port.Connection);
    port.Instrumentation = &counter;
}

void TTaskInstrumentationSetup::Output(TOutputPort& port) {
    if (port.Connection && !port.Connection->Auxiliary()) {
        port.Instrumentation = &Output(*port.Connection);
    }
}

TRowSetInstrumentation& TTaskInstrumentationSetup::Output(IConnection& connection) {
    auto& output = Node_.Instrumentation->Output;
    output.Kernel = Node_.Instrumentation->Kernel;
    output.Widths = ColumnWidths(connection);
    return output;
}

TOperatorInstrumentation& TTaskInstrumentationSetup::Counters() {
    return *Node_.Instrumentation;
}

void EnableOperatorInstrumentation(TLoweredPlan& lowered) {
    TKernelCompiler compiler({
        .Types = lowered.Types,
        .Annotation = lowered.Annotation,
        .Sink = &lowered.Kernels,
        .BindNow = false,
    });
    auto kernel = compiler.CompileInstrumentation();
    for (const auto& node : lowered.Graph->Nodes()) {
        node->Instrumentation = std::make_unique<TOperatorInstrumentation>();
        auto& counters = *node->Instrumentation;
        counters.Kernel = kernel;
        counters.Inputs.reserve(node->Inbound.size() + 2);
        counters.MaterializesOutput = MaterializesOutput(node->DebugKind);
        for (const auto& stage : node->FusedStages) {
            counters.Steps.push_back({.Kernel = kernel, .Widths = stage.Widths});
        }
        TTaskInstrumentationSetup setup(*node);
        node->Task->ConfigureInstrumentation(setup);
    }
}

namespace {

uint64_t ThreadCpuNanoseconds() {
    timespec value{};
    if (clock_gettime(CLOCK_THREAD_CPUTIME_ID, &value) != 0) {
        throw std::runtime_error("thread CPU clock is unavailable");
    }
    return static_cast<uint64_t>(value.tv_sec) * 1'000'000'000 + value.tv_nsec;
}

struct TStageSnapshot {
    std::vector<uint64_t> TaskRows;
    uint64_t ActualRowsIn = 0;
    uint64_t RowsOut = 0;
    uint64_t BytesIn = 0;
    uint64_t BytesOut = 0;
    uint64_t Cpu = 0;
    uint64_t Groups = 0;
    uint64_t Capacity = 0;
    uint64_t Growths = 0;
    uint64_t Rehashes = 0;
    uint64_t HashMemory = 0;
    uint64_t RetainedInput = 0;
    uint64_t RetainedInputPeak = 0;
    uint64_t BuildMemory = 0;
    uint64_t Materialized = 0;
    uint64_t RowLayoutTasks = 0;
    bool HasHash = false;
    bool HasBuildMemory = false;
    bool Materializes = false;

    // A task's counters: its input is what the last of its fused stages hands on.
    void Add(const TOperatorInstrumentation& counters) {
        uint64_t inputRows = 0;
        uint64_t inputBytes = 0;
        for (const auto& input : counters.Inputs) {
            inputRows += input.Rows;
            inputBytes += input.Bytes;
        }
        if (!counters.Steps.empty()) {
            inputRows = counters.Steps.back().Rows;
            inputBytes = counters.Steps.back().Bytes;
        }
        BytesIn += inputBytes;
        TaskRows.push_back(counters.Inputs.empty() ? counters.Output.Rows : inputRows);
        ActualRowsIn += inputRows;
        RowsOut += counters.Output.Rows;
        BytesOut += counters.Output.Bytes;
        Cpu += counters.ExecutionCpuNanoseconds;
        Groups += counters.Groups;
        Capacity += counters.HashCapacity;
        Growths += counters.HashGrowthEvents;
        Rehashes += counters.Rehashes;
        HashMemory += counters.HashMemoryPeakBytes;
        RetainedInput += counters.RetainedInputBytes;
        RetainedInputPeak += counters.RetainedInputPeakBytes;
        BuildMemory += counters.BuildMemoryPeakBytes;
        Materialized += counters.MaterializesOutput ? counters.Output.Bytes : 0;
        RowLayoutTasks += counters.RowLayout;
        HasHash |= counters.HasHash;
        HasBuildMemory |= counters.HasBuildMemory;
        Materializes |= counters.MaterializesOutput;
    }

    // A fused stage of a task: `rows` and `bytes` came in, `output` went on. A source, which
    // has no input, counts the rows it read, as Add does.
    void AddStep(uint64_t rows, uint64_t bytes, const TRowSetInstrumentation& output, bool source) {
        TaskRows.push_back(source ? output.Rows : rows);
        ActualRowsIn += rows;
        BytesIn += bytes;
        RowsOut += output.Rows;
        BytesOut += output.Bytes;
    }
};

void WriteSnapshot(std::ostream& out, const TStageSnapshot& value) {
    uint64_t rowsIn = 0;
    for (const auto rows : value.TaskRows) {
        rowsIn += rows;
    }
    out << " rows_in=" << value.ActualRowsIn << " rows_out=" << value.RowsOut
        << " bytes_in=" << value.BytesIn << " bytes_out=" << value.BytesOut
        << " execution_cpu_seconds=" << std::setprecision(9)
        << static_cast<double>(value.Cpu) / 1e9;
    if (value.HasHash) {
        out << " groups=" << value.Groups << " hash_capacity=" << value.Capacity
            << " hash_growth_events=" << value.Growths << " rehashes=" << value.Rehashes
            << " hash_memory_peak_bytes=" << value.HashMemory
            << " hash_row_layout_tasks=" << value.RowLayoutTasks;
    } else {
        out << " groups=null hash_capacity=null hash_growth_events=null rehashes=null"
            << " hash_memory_peak_bytes=null hash_row_layout_tasks=null";
    }
    if (value.HasBuildMemory) {
        out << " retained_input_bytes=" << value.RetainedInput
            << " retained_input_peak_bytes=" << value.RetainedInputPeak
            << " build_memory_peak_bytes=" << value.BuildMemory;
    } else {
        out << " retained_input_bytes=null retained_input_peak_bytes=null build_memory_peak_bytes=null";
    }
    out << " materialized_bytes=";
    if (value.Materializes) {
        out << value.Materialized;
    } else {
        out << "null";
    }
    auto bounds = std::minmax_element(value.TaskRows.begin(), value.TaskRows.end());
    out << " task_rows_min=" << *bounds.first << " task_rows_max=" << *bounds.second
        << " partition_skew=";
    if (rowsIn) {
        out << static_cast<double>(*bounds.second) * value.TaskRows.size() / rowsIn;
    } else {
        out << "null";
    }
    out << '\n';
}

} // namespace

ETaskResult ExecuteTask(TTaskNode& node, TExecutionContext& context) {
    TTaskExecutionGuard guard(context, node.ExecutionSlot, node.Instrumentation.get());
    if (!node.Instrumentation) {
        return node.Task->Execute();
    }
    const auto start = ThreadCpuNanoseconds();
    const auto result = node.Task->Execute();
    node.Instrumentation->ExecutionCpuNanoseconds += ThreadCpuNanoseconds() - start;
    return result;
}

void PrintOperatorInstrumentation(std::ostream& out, const TTaskGraph& graph) {
    out << "\noperator-instrumentation schema_version=1 bytes=logical_nonnull_payload"
        << " memory=batch_boundary_hash_plus_retained_payload stage_memory=sum_task_peaks cpu=thread_execute\n";
    using TKey = std::tuple<TExecStageId, TTaskGroupId, std::string>;
    std::map<TKey, TStageSnapshot> stages;
    size_t task = 0;
    for (const auto& node : graph.Nodes()) {
        if (!node->Instrumentation) {
            continue;
        }
        const auto& counters = *node->Instrumentation;
        TStageSnapshot value;
        value.Add(counters);
        auto label = node->DebugLabel;
        std::replace(label.begin(), label.end(), '\n', ' ');
        std::replace(label.begin(), label.end(), '\r', ' ');
        out << "operator-task task=" << task++ << " stage=" << node->ExecStageId
            << " group=" << node->TaskGroupId << " kind=" << node->DebugKind
            << " label=" << std::quoted(label)
            << " finished=" << (node->State.load(std::memory_order_relaxed) == ETaskState::Finished);
        WriteSnapshot(out, value);
        for (size_t input = 0; input < counters.Inputs.size(); ++input) {
            out << "operator-input task=" << task - 1 << " input=" << input
                << " rows=" << counters.Inputs[input].Rows
                << " bytes=" << counters.Inputs[input].Bytes << '\n';
        }
        stages[{node->ExecStageId, node->TaskGroupId, node->DebugKind}].Add(counters);
        uint64_t rows = 0;
        uint64_t bytes = 0;
        for (const auto& input : counters.Inputs) {
            rows += input.Rows;
            bytes += input.Bytes;
        }
        for (size_t i = 0; i < counters.Steps.size(); ++i) {
            const auto& stage = node->FusedStages[i];
            stages[{stage.ExecStageId, stage.ExecStageId, stage.DebugKind}].AddStep(
                rows, bytes, counters.Steps[i], i == 0 && counters.Inputs.empty());
            rows = counters.Steps[i].Rows;
            bytes = counters.Steps[i].Bytes;
        }
    }
    for (const auto& [key, value] : stages) {
        const auto& [stage, group, kind] = key;
        out << "operator-stage stage=" << stage << " group=" << group << " kind=" << kind
            << " tasks=" << value.TaskRows.size();
        WriteSnapshot(out, value);
    }
}

} // namespace NScheduler
} // namespace NQdb
