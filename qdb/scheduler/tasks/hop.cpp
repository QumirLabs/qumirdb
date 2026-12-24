#include <qdb/scheduler/tasks/hop.h>

#include <qdb/exec/kernel_rowset.h>
#include <qdb/io/row_layouts.h>
#include <qdb/plan/types/type_text.h>
#include <qdb/scheduler/instrumentation/task.h>

#include <algorithm>
#include <cstring>
#include <limits>
#include <stdexcept>
#include <utility>

// Who owns a batch that is cut into windows.
//
// Every window is a view of the batch, so the batch must live until the last of its
// windows is released. TRowSet::RefCount cannot count that: it lives inside the struct,
// is not atomic, and a copy of the struct has a count of its own. So the batch is held
// by one shared_ptr, and each window keeps a reference to it, as the views of a CTE
// spool keep the spool (cte_spool.cpp):
//
//   THopTask::Batch_ --------------------+
//   window 0: Private -> THopWindowData -+--> shared_ptr --> TRowSet: the batch
//   window 1: Private -> THopWindowData -+    (atomic        (the compacted one,
//   window 2: Private -> THopWindowData -+     count)         if OpenBatch compacted)
//
//   OpenBatch          references: task
//   MakeWindow x 3     references: task, window 0, window 1, window 2
//   CloseBatch         references: window 0, window 1, window 2  (the last one is made)
//   windows released   2, 1, 0: the last runs DestroySharedBatch, which releases the batch
//
// The windows are released on whichever worker consumes them, and after the task is
// gone, so nothing they own belongs to a task heap.

namespace NQdb {
namespace NScheduler {
namespace {

struct THopWindowData {
    std::shared_ptr<TRowSet> Batch;
    std::unique_ptr<TColumn[]> Columns;
    // What the window cannot share, in one allocation: $window_start, which differs
    // per window, then the string offsets it rebased.
    std::unique_ptr<char[]> Buffers;
};

void DestroyHopWindow(TRowSet* rowSet) {
    delete static_cast<THopWindowData*>(rowSet->Private);
}

void DestroySharedBatch(TRowSet* batch) {
    Release(batch);
    delete batch;
}

template <typename T>
T Load(const char* data, int64_t row) {
    T value;
    std::memcpy(&value, data + row * sizeof(T), sizeof(T));
    return value;
}

int64_t LoadSigned(const char* data, int32_t width, int64_t row) {
    switch (width) {
        case 1: return Load<int8_t>(data, row);
        case 2: return Load<int16_t>(data, row);
        case 4: return Load<int32_t>(data, row);
        default: return Load<int64_t>(data, row);
    }
}

uint64_t LoadUnsigned(const char* data, int32_t width, int64_t row) {
    switch (width) {
        case 1: return Load<uint8_t>(data, row);
        case 2: return Load<uint16_t>(data, row);
        case 4: return Load<uint32_t>(data, row);
        default: return Load<uint64_t>(data, row);
    }
}

bool IsSigned(const TValueType& time) {
    return time.Kind != EValueKind::Unsigned;
}

// Windows start at 0 or later, so a time below zero is before every bound, which
// keeps the bounds in uint64.
bool TimeBefore(const char* times, const TValueType& time, int64_t row, uint64_t bound) {
    if (IsSigned(time)) {
        const int64_t value = LoadSigned(times, time.Width, row);
        return value < 0 || static_cast<uint64_t>(value) < bound;
    }
    return LoadUnsigned(times, time.Width, row) < bound;
}

// The time of a row that is not below zero.
uint64_t TimeAt(const char* times, const TValueType& time, int64_t row) {
    return IsSigned(time)
        ? static_cast<uint64_t>(LoadSigned(times, time.Width, row))
        : LoadUnsigned(times, time.Width, row);
}

uint64_t MaxTime(const TValueType& time) {
    const int bits = time.Width * 8 - (IsSigned(time) ? 1 : 0);
    return bits == 64
        ? std::numeric_limits<uint64_t>::max()
        : (uint64_t{1} << bits) - 1;
}

// The first window that holds the time `at`, which is not before the offset: the
// first n with offset + n * slide + size > at.
uint64_t FirstWindowOf(const THopCode& code, uint64_t at) {
    const uint64_t sinceOffset = at - code.Offset;
    return sinceOffset < code.Size
        ? 0
        : (sinceOffset - code.Size) / code.Slide + 1;
}

// The layout the code was prepared for is a promise of the plan: a batch that
// breaks it would be cut at wrong bytes, so it fails here instead.
void CheckBatchLayout(const THopCode& code, const TRowSet& batch) {
    if (batch.ColumnCount != static_cast<int64_t>(code.Layouts.size())) {
        throw std::logic_error("hop: a batch of " + std::to_string(batch.ColumnCount)
            + " columns for a schema of " + std::to_string(code.Layouts.size()));
    }
    for (size_t c = 0; c < code.Layouts.size(); ++c) {
        const auto& column = batch.Columns[c];
        if (column.Dictionary) {
            throw std::logic_error("hop: column " + std::to_string(c) + " is dictionary-encoded");
        }
        const bool string = code.Layouts[c].IsString();
        if (string != (column.Offsets != nullptr)
            || (string && column.OffsetWidth != 4 && column.OffsetWidth != 8))
        {
            throw std::logic_error("hop: column " + std::to_string(c) + " does not have the layout of its type");
        }
    }
}

// Bytes of a window's buffer for `bytes` of data, so the next one in the
// allocation is aligned for any offset or time.
size_t Padded(size_t bytes) {
    return (bytes + 7) & ~size_t{7};
}

int64_t OffsetAt(const TColumn& column, int64_t row) {
    return column.OffsetWidth == 4
        ? static_cast<const int32_t*>(column.Offsets)[row]
        : static_cast<const int64_t*>(column.Offsets)[row];
}

struct THopSchema {
    int64_t TimeColumn = 0;
    TValueType Time;
    std::vector<TValueLayout> Layouts;
};

std::expected<THopSchema, NQumir::TError> HopSchema(
    const NQumir::NAst::TStructType& inputType,
    const std::string& timeColumn,
    uint64_t slide,
    uint64_t size)
{
    // The plan builder rejects both in the query.
    if (slide == 0 || size == 0) {
        throw std::logic_error("hop: slide and size must be positive");
    }
    THopSchema schema;
    schema.TimeColumn = -1;
    for (size_t c = 0; c < inputType.Fields.size(); ++c) {
        const auto& [name, type] = inputType.Fields[c];
        const auto value = ValueTypeOf(type);
        if (!value || value->Kind == EValueKind::Bool || value->Kind == EValueKind::DictString) {
            return std::unexpected(NQumir::TError(
                "HOP does not support column " + name + " of type " + SqlTypeName(type)));
        }
        if (name == timeColumn) {
            const bool integer = value->Kind == EValueKind::Signed || value->Kind == EValueKind::Unsigned
                || value->Kind == EValueKind::Date;
            // The bounds of the windows are uint64.
            if (!integer || value->Width > 8) {
                return std::unexpected(NQumir::TError(
                    "HOP time column " + name + " must be an integer or a date, not " + SqlTypeName(type)));
            }
            schema.TimeColumn = static_cast<int64_t>(c);
            schema.Time = *value;
        }
        schema.Layouts.push_back({.Width = value->Width});
    }
    if (schema.TimeColumn < 0) {
        // The plan builder resolves the column.
        throw std::logic_error("hop: no time column " + timeColumn + " in the input");
    }
    return schema;
}

std::shared_ptr<const THopCode> BindHopCode(
    TKernelCompiler::THopDispatch kernels,
    THopSchema schema,
    uint64_t slide,
    uint64_t size,
    uint64_t offset)
{
    if (!kernels) {
        throw std::logic_error("hop: no kernels");
    }
    auto code = std::make_shared<THopCode>();
    code->FillWindowStart = [kernels](char* out, int64_t rows, uint64_t start) {
        kernels.FillWindowStart(out, rows, start);
    };
    code->Compact = [kernels](TRowSet* input, TRowSet* output) {
        return kernels.Compact(input, output);
    };
    code->RebaseStringOffsets = [kernels](const void* offsets, int64_t width, int64_t rows, char* out) {
        kernels.RebaseStringOffsets(offsets, width, rows, out);
    };
    code->TimeColumn = schema.TimeColumn;
    code->Time = schema.Time;
    code->Layouts = std::move(schema.Layouts);
    code->Slide = slide;
    code->Size = size;
    code->Offset = offset;
    return code;
}

} // namespace

std::expected<std::shared_ptr<const THopCode>, NQumir::TError> MakeHopCode(
    TKernelCompiler::THopDispatch kernels,
    const NQumir::NAst::TStructType& inputType,
    const std::string& timeColumn,
    uint64_t slide,
    uint64_t size,
    uint64_t offset)
{
    auto schema = HopSchema(inputType, timeColumn, slide, size);
    if (!schema) {
        return std::unexpected(schema.error());
    }
    return BindHopCode(std::move(kernels), std::move(*schema), slide, size, offset);
}

std::expected<std::shared_ptr<const THopCode>, NQumir::TError> CompileHopCode(
    TKernelCompiler& compiler,
    const NQumir::NAst::TStructType& inputType,
    const std::string& timeColumn,
    uint64_t slide,
    uint64_t size,
    uint64_t offset)
{
    // Before the kernel: a refused column is named here, not by the kernel generator.
    auto schema = HopSchema(inputType, timeColumn, slide, size);
    if (!schema) {
        return std::unexpected(schema.error());
    }
    TKernelCompiler::THopDispatch kernels;
    try {
        kernels = compiler.CompileHop(inputType, static_cast<int32_t>(schema->TimeColumn));
    } catch (const NQumir::TError& error) {
        return std::unexpected(error);
    }
    return BindHopCode(std::move(kernels), std::move(*schema), slide, size, offset);
}

THopTask::THopTask(std::shared_ptr<const THopCode> code, TInputPort input, TOutputPort output)
    : Code_(std::move(code))
    , Input_(input)
    , Output_(output)
{}

THopTask::~THopTask() {
    if (HasPending_) {
        Release(&Pending_);
    }
}

ETaskResult THopTask::Execute() {
    if (OutputFinished_) {
        return ETaskResult::FINISHED;
    }
    // Before any work: a window made while the output is blocked would wait there
    // with its column, and a batch fetched for it would wait with it.
    if (!Output_.CanPush()) {
        return ETaskResult::BLOCKED_OUTPUT;
    }
    if (!HasPending_) {
        // A batch without a window costs no trip through the ready queue.
        while (!NextWindow(Pending_)) {
            TRowSet batch = {};
            const auto fetch = Input_.Fetch(batch);
            if (fetch == EFetchResult::NO_DATA) {
                return ETaskResult::NEED_DATA;
            }
            if (fetch == EFetchResult::FINISHED) {
                OutputFinished_ = true;
                Output_.Finish();
                return ETaskResult::FINISHED;
            }
            OpenBatch(batch);
        }
        HasPending_ = true;
    }
    if (!Output_.Push(std::move(Pending_))) {
        return ETaskResult::BLOCKED_OUTPUT;
    }
    Pending_ = {};
    HasPending_ = false;
    return ETaskResult::OK;
}

void THopTask::OpenBatch(TRowSet& batch) {
    const auto& code = *Code_;
    // Owned from the first line, so every early return and throw releases it.
    std::shared_ptr<TRowSet> dense(new TRowSet(std::exchange(batch, {})), DestroySharedBatch);
    if (dense->RowCount <= 0) {
        return;
    }
    CheckBatchLayout(code, *dense);

    // The time of an unselected row and of a NULL is undefined, so a search over
    // such a batch would be wrong: its rows are gathered into a batch without them.
    if (dense->Selection || dense->Columns[code.TimeColumn].Mask) {
        TRowSet compacted = {};
        int64_t kept = 0;
        try {
            kept = code.Compact(dense.get(), &compacted);
        } catch (...) {
            DestroyKernelOwnedRowSet(&compacted);
            throw;
        }
        // Left untouched when nothing is dropped: the batch is windowed as it is.
        if (compacted.Private) {
            // The windows outlive the task and are released on other workers.
            AdoptKernelOwnedRowSet(compacted);
            Release(dense.get());
            *dense = compacted;
        }
        if (kept == 0) {
            return;
        }
        if (kept != dense->RowCount) {
            throw std::logic_error("hop: the compaction kept " + std::to_string(kept)
                + " rows and left " + std::to_string(dense->RowCount));
        }
    }

    const char* times = dense->Columns[code.TimeColumn].Data;
    const int64_t last = dense->RowCount - 1;
    // Sorted: when the last row is before the first window, every row is.
    if (TimeBefore(times, code.Time, last, code.Offset)) {
        return;
    }
    const uint64_t lastWindow = (TimeAt(times, code.Time, last) - code.Offset) / code.Slide;
    const uint64_t firstWindow = TimeBefore(times, code.Time, 0, code.Offset)
        ? 0
        : FirstWindowOf(code, TimeAt(times, code.Time, 0));
    // A window shorter than the slide leaves gaps: the first row can lie past every
    // window that starts no later than the last row.
    if (firstWindow > lastWindow) {
        return;
    }
    Times_ = times;
    Rows_ = dense->RowCount;
    Window_ = firstWindow;
    LastWindow_ = lastWindow;
    Begin_ = 0;
    End_ = 0;
    Batch_ = std::move(dense);
}

void THopTask::CloseBatch() {
    Batch_.reset();
    Times_ = nullptr;
    Rows_ = 0;
}

int64_t THopTask::LowerBound(int64_t from, uint64_t bound) const {
    int64_t lo = from;
    int64_t hi = Rows_;
    while (lo < hi) {
        const int64_t mid = lo + (hi - lo) / 2;
        if (TimeBefore(Times_, Code_->Time, mid, bound)) {
            lo = mid + 1;
        } else {
            hi = mid;
        }
    }
    return lo;
}

bool THopTask::NextWindow(TRowSet& window) {
    const auto& code = *Code_;
    while (Batch_) {
        // Not past the last time of the batch, as Window_ <= LastWindow_: no overflow.
        const uint64_t start = code.Offset + Window_ * code.Slide;
        // Windows start later and later, so the search goes on from the last bounds.
        const int64_t begin = LowerBound(Begin_, start);
        if (begin == Rows_) {
            // Only an unsorted batch gets here; its rows must not be read past the end.
            CloseBatch();
            continue;
        }
        Begin_ = begin;
        const uint64_t first = TimeAt(Times_, code.Time, begin);
        if (first - start >= code.Size) {
            // A gap in time: go on from the first window of the next row, not through
            // every empty window before it. It is past this one, as the row is.
            Window_ = FirstWindowOf(code, first);
            if (Window_ > LastWindow_) {
                CloseBatch();
            }
            continue;
        }
        // The end of a window that holds rows must be a time: $window_end is
        // $window_start + size in the time type, and a wrapped end would put the
        // rows into a window that does not hold them.
        if (code.Size > MaxTime(code.Time) - start) {
            throw NQumir::TError("HOP window starting at " + std::to_string(start) + " of size "
                + std::to_string(code.Size) + " ends past the range of the time column");
        }
        const int64_t end = LowerBound(std::max(begin + 1, End_), start + code.Size);
        End_ = end;
        window = MakeWindow(begin, end, start);
        if (Window_ == LastWindow_) {
            CloseBatch();
        } else {
            ++Window_;
        }
        return true;
    }
    return false;
}

TRowSet THopTask::MakeWindow(int64_t begin, int64_t end, uint64_t start) const {
    const auto& code = *Code_;
    const TRowSet& batch = *Batch_;
    const int64_t rows = end - begin;
    const size_t columns = code.Layouts.size();

    // A row of a string column is read as Data + Offsets[r] - Offsets[0] by kernels
    // and as Data + Offsets[r] by host code, which relies on the offsets of a batch
    // that leaves a task starting at 0. Offsets shared from row `begin` on start
    // past 0 and satisfy only the first reading, so such a window gets its own.
    const size_t windowStartBytes = Padded(static_cast<size_t>(rows) * code.Time.Width);
    size_t bytes = windowStartBytes;
    for (size_t c = 0; c < columns; ++c) {
        const auto& column = batch.Columns[c];
        if (code.Layouts[c].IsString() && OffsetAt(column, begin) != 0) {
            bytes += Padded(static_cast<size_t>(rows + 1) * column.OffsetWidth);
        }
    }

    auto data = std::make_unique<THopWindowData>();
    data->Batch = Batch_;
    data->Columns = std::make_unique_for_overwrite<TColumn[]>(columns + 1);
    data->Buffers = std::make_unique_for_overwrite<char[]>(bytes);

    char* buffer = data->Buffers.get();
    code.FillWindowStart(buffer, rows, start);
    data->Columns[columns] = TColumn{
        .Data = buffer,
        .Mask = nullptr,
        .Offsets = nullptr,
        .OffsetWidth = 0,
    };
    buffer += windowStartBytes;

    for (size_t c = 0; c < columns; ++c) {
        TColumn column = batch.Columns[c];
        if (!code.Layouts[c].IsString()) {
            column.Data += begin * code.Layouts[c].Width;
        } else if (const int64_t first = OffsetAt(column, begin); first != 0) {
            column.Data += first - OffsetAt(column, 0);
            const char* offsets = static_cast<const char*>(column.Offsets) + begin * column.OffsetWidth;
            code.RebaseStringOffsets(offsets, column.OffsetWidth, rows, buffer);
            column.Offsets = buffer;
            buffer += Padded(static_cast<size_t>(rows + 1) * column.OffsetWidth);
        } else {
            // Offsets are not negative, so the rows before the window are empty
            // strings from 0 and the window shares the offsets too.
            column.Offsets = static_cast<char*>(column.Offsets) + begin * column.OffsetWidth;
        }
        if (column.Mask) {
            column.MaskBitOffset += static_cast<int32_t>(begin);
        }
        data->Columns[c] = column;
    }

    TRowSet window{
        .Columns = data->Columns.get(),
        .ColumnCount = static_cast<int64_t>(columns + 1),
        .RowCount = rows,
        // A windowed batch has no unselected row, even if it came with a Selection
        // that selects them all.
        .Selection = nullptr,
        // Dropping a hash is always valid; a view of the batch's would need its key known.
        .Hash = nullptr,
        .Destroy = DestroyHopWindow,
        .Private = data.release(),
        .RefCount = 1,
    };
    return window;
}

void THopTask::ConfigureInstrumentation(TTaskInstrumentationSetup& setup) {
    setup.Input(Input_);
    setup.Output(Output_);
}

bool THopTask::RebindPort(const TPortRebind& rebind) {
    return rebind.Apply(Input_) || rebind.Apply(Output_);
}

} // namespace NScheduler
} // namespace NQdb
