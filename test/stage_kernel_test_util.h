#pragma once

#include <qdb/exec/kernel_rowset.h>
#include <qdb/exec/plan_data.h>
#include <qdb/kernel/compiler.h>
#include <qdb/kernel/execution_context.h>
#include <qdb/kernel/generated.h>
#include <qdb/modules/qumirdb_runtime.h>

#include <cstdint>
#include <stdexcept>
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

} // namespace NQdb::NTest
