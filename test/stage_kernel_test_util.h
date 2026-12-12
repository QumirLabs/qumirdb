#pragma once

#include <qdb/exec/kernel_rowset.h>
#include <qdb/kernel/compiler.h>
#include <qdb/kernel/execution_context.h>
#include <qdb/kernel/generated.h>
#include <qdb/modules/qumirdb_runtime.h>
#include <qdb/scheduler/connections/local.h>
#include <qdb/scheduler/tasks/runtime_adapter.h>

#include <cstdint>
#include <memory>
#include <stdexcept>
#include <vector>

namespace NQdb::NTest {

// Runs one batch through a stage kernel as TKernelTask does: the batch is lent
// for the call. Returns the output, RowCount 0 for none; Release frees it.
inline TRowSet ExecuteStageKernel(
    const TGeneratedKernel& kernel,
    TRowSet input,
    const std::vector<int64_t>& words = {-1})
{
    // The state lives in the heap of the call, as in a query's task heap.
    TKernelHeap heap;
    TKernelHeapScope scope(heap);
    TStringArena strings;
    const TKernelParams params{.Regexes = nullptr, .Strings = &strings, .Words = words.data()};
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

// Runs a stage kernel over whole inputs as the scheduler does: TKernelTask
// feeds the port the kernel asks for. Returns the outputs; Release frees them.
inline std::vector<TRowSet> RunKernelTask(
    const std::shared_ptr<TKernelSlot>& slot,
    std::vector<int64_t> words,
    std::vector<std::vector<TRowSet>> inputs)
{
    using namespace NScheduler;
    // The query's heap, which holds the kernel's state.
    TKernelHeap heap;
    TKernelHeapScope scope(heap);
    std::vector<std::unique_ptr<TOneToOneConnection>> connections;
    std::vector<TInputPort> ports;
    for (auto& batches : inputs) {
        auto& connection = connections.emplace_back(
            std::make_unique<TOneToOneConnection>(batches.size() + 1));
        for (auto& batch : batches) {
            if (!connection->Push(0, std::move(batch))) {
                throw std::logic_error("stage input does not fit its connection");
            }
        }
        connection->Finish(0);
        ports.push_back(TInputPort{.Connection = connection.get()});
    }
    TOneToOneConnection output(1);
    TKernelTask task(
        std::make_shared<TKernelCode>(TKernelCode{.Slot = slot, .Words = std::move(words)}),
        std::move(ports),
        TOutputPort{.Connection = &output});
    std::vector<TRowSet> outputs;
    for (;;) {
        const auto result = task.Execute();
        TRowSet batch;
        while (output.Fetch(0, batch) == EFetchResult::OK) {
            outputs.push_back(batch);
        }
        if (result == ETaskResult::FINISHED) {
            return outputs;
        }
        if (result == ETaskResult::NEED_DATA) {
            throw std::logic_error("stage kernel waits for input after its end");
        }
    }
}

} // namespace NQdb::NTest
