#include <qdb/exec/project_exec.h>
#include <qdb/kernel/execution_context.h>
#include <qdb/modules/qumirdb_types.h>
#include <qdb/modules/qumirdb_runtime.h>

#include <cstring>
#include <memory>
#include <utility>

namespace NQdb {

namespace {

struct TProjectedRowSetData {
    TRowSet Input = {};
    std::vector<std::vector<uint8_t>> ComputedBuffers; // one per computed column
    std::vector<std::vector<uint8_t>> MaskBuffers;     // validity mask for nullable columns
    std::vector<std::vector<char>> StringData;         // owned bytes for string columns
    std::vector<std::vector<int64_t>> StringOffsets;   // owned offsets for string columns
    std::vector<TColumn> Columns;                      // output columns (mixed)
};

void DestroyProjectedRowSet(TRowSet* rowSet) {
    auto* data = static_cast<TProjectedRowSetData*>(rowSet->Private);
    Release(&data->Input);
    delete data;
}

} // namespace

TUnaryStreamProcess MakeProjectProcess(
    TProjectPlanData plan,
    TKernelCompiler::TProjectDispatch computeDispatch)
{
    return [
        columns = std::move(plan.Columns),
        computeDispatch = std::move(computeDispatch),
        computedWidths = std::move(plan.ComputedWidths),
        computedIsString = std::move(plan.ComputedIsString),
        computedIsNullable = std::move(plan.ComputedIsNullable),
        selectedRowsOnly = plan.SelectedRowsOnly](
        TRowSet& rowSet,
        TUnaryStreamingKernelState&)
    {
        // Owned until the rowset takes it: the second dispatch can raise a row error.
        auto owned = std::make_unique<TProjectedRowSetData>();
        auto* data = owned.get();
        data->Input = rowSet;
        const int64_t rowCount = rowSet.RowCount;
        uint8_t* selection = rowSet.Selection;

        // Materialize computed columns into owned buffers and run the kernel.
        const size_t numComputed = computedWidths.size();
        if (numComputed > 0) {
            // out[k] = data buffer, out[numComputed + k] = validity mask (nullable).
            data->ComputedBuffers.resize(numComputed);
            data->MaskBuffers.resize(numComputed);
            std::vector<void*> outBuffers(2 * numComputed, nullptr);
            const size_t maskBytes = (static_cast<size_t>(rowCount) + 7) / 8;
            for (size_t k = 0; k < numComputed; ++k) {
                data->ComputedBuffers[k].resize(
                    static_cast<size_t>(rowCount) * computedWidths[k]);
                outBuffers[k] = data->ComputedBuffers[k].data();
                if (k < computedIsNullable.size() && computedIsNullable[k]) {
                    data->MaskBuffers[k].assign(maskBytes, 0);
                    outBuffers[numComputed + k] = data->MaskBuffers[k].data();
                }
            }
            // Scratch for strings the kernel produces (e.g. `||` concatenation). It must
            // outlive the kernel *and* the string post-processing below, which copies the
            // bytes into owned StringData - a local here does exactly that.
            TStringArena arena;
            bool failed = false;
            {
                TRowErrorDeferral deferral;
                computeDispatch(&rowSet, outBuffers.data(), &arena, selectedRowsOnly ? selection : nullptr);
                failed = deferral.Deferred();
            }
            if (failed) {
                // A row failed: evaluate the selected rows again, now raising their errors.
                computeDispatch(&rowSet, outBuffers.data(), &arena, selection);
            }

            // Post-process string computed columns: convert TStringView array
            // (ptr + size per row) into a proper offset-based string TColumn.
            data->StringData.resize(numComputed);
            data->StringOffsets.resize(numComputed);
            const size_t n = static_cast<size_t>(rowCount);
            for (size_t k = 0; k < numComputed; ++k) {
                if (k < computedIsString.size() && computedIsString[k]) {
                    const auto* svs = reinterpret_cast<const TStringView*>(
                        data->ComputedBuffers[k].data());
                    auto& offsets = data->StringOffsets[k];
                    offsets.resize(n + 1);
                    offsets[0] = 0;
                    for (size_t r = 0; r < n; ++r) {
                        offsets[r + 1] = offsets[r] + svs[r].Size;
                    }
                    auto& strData = data->StringData[k];
                    strData.resize(static_cast<size_t>(offsets[n]));
                    for (size_t r = 0; r < n; ++r) {
                        if (svs[r].Size > 0 && svs[r].Data) {
                            std::memcpy(strData.data() + offsets[r], svs[r].Data,
                                static_cast<size_t>(svs[r].Size));
                        }
                    }
                }
            }
        }

        // Output columns: ident -> zero-copy input column; computed -> owned buffer.
        data->Columns.reserve(columns.size());
        for (const auto& col : columns) {
            if (col.Computed) {
                const size_t k = static_cast<size_t>(col.Index);
                if (k < computedIsString.size() && computedIsString[k]) {
                    TColumn column{
                        .Data = data->StringData[k].data(),
                        .Offsets = data->StringOffsets[k].data(),
                        .OffsetWidth = 8,
                    };
                    if (k < computedIsNullable.size() && computedIsNullable[k]) {
                        column.Mask = data->MaskBuffers[k].data();
                    }
                    data->Columns.push_back(column);
                } else {
                    TColumn column{
                        .Data = reinterpret_cast<char*>(data->ComputedBuffers[k].data())};
                    if (k < computedIsNullable.size() && computedIsNullable[k]) {
                        column.Mask = data->MaskBuffers[k].data();
                    }
                    data->Columns.push_back(column);
                }
            } else {
                data->Columns.push_back(rowSet.Columns[col.Index]);
            }
        }

        rowSet = {
            .Columns = data->Columns.data(),
            .ColumnCount = static_cast<int64_t>(data->Columns.size()),
            .RowCount = rowCount,
            .Selection = selection,
            .Destroy = DestroyProjectedRowSet,
            .Private = owned.release(),
            .RefCount = 1,
        };
    };
}

} // namespace NQdb
