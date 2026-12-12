#pragma once

#include <qdb/exec/kernel_rowset.h>
#include <qdb/exec/plan_data.h>
#include <qdb/kernel/compiler.h>
#include <qdb/kernel/execution_context.h>
#include <qdb/kernel/generated.h>
#include <qdb/modules/qumirdb_runtime.h>
#include <qdb/scheduler/connections/local.h>
#include <qdb/scheduler/tasks/runtime_adapter.h>

#include <cstdint>
#include <memory>
#include <stdexcept>
#include <utility>
#include <vector>

namespace NQdb::NTest {

// Runs one batch through a stage kernel as TKernelTask does: the batch is lent
// for the call. Returns the output, RowCount 0 for none; Release frees it.
inline TRowSet ExecuteStageKernel(
    const TGeneratedKernel& kernel,
    TRowSet input,
    const std::vector<int64_t>& words = {-1},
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

// Runs a project kernel whose output columns are all computed, column k being the
// computed column k of the given widths; a string column is a width 16 view buffer.
// The caller releases the output.
inline TRowSet ExecuteProjectKernel(
    const TGeneratedKernel& kernel,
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
    return ExecuteStageKernel(kernel, input, ProjectStageWords(plan), regexes);
}

// The selection a filter kernel computes over the rows input.Selection selects.
// The input stays the caller's: the kernel takes an unowned copy.
inline std::vector<uint8_t> FilterSelection(const TGeneratedKernel& kernel, TRowSet input)
{
    input.Destroy = nullptr;
    auto output = ExecuteStageKernel(kernel, input);
    std::vector<uint8_t> selection(output.Selection, output.Selection + output.RowCount);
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
