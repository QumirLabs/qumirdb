#pragma once

#include <qdb/exec/plan_data.h>
#include <qdb/io/rowset.h>
#include <qdb/kernel/compiler.h>
#include <qdb/scheduler/port.h>
#include <qdb/scheduler/task.h>

#include <qumir/error.h>
#include <qumir/parser/type.h>

#include <cstdint>
#include <expected>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace NQdb {
namespace NScheduler {

// The prepared code of a HOP operator, shared by its tasks. The grid of its windows
// is absolute, so the windows of every batch and of every lane agree.
struct THopCode {
    using TFillWindowStart = std::function<void(char* out, int64_t rows, uint64_t start)>;
    using TSort = std::function<int64_t(TRowSet* input, TRowSet* output)>;
    using TRebaseStringOffsets = std::function<void(const void* offsets, int64_t width, int64_t rows, char* out)>;

    TFillWindowStart FillWindowStart;
    TSort Sort;
    TRebaseStringOffsets RebaseStringOffsets;
    THopPlanData Plan;
};

// Checks that HOP can window rows of `inputType` by `timeColumn`, whose windows carry
// the input columns named in `outputs` and then $window_start when `windowStart`; the
// plan's Kernel is left 0. The time must be an integer, a DATE or a TIMESTAMP, slide and size
// positive.
// A window shares the buffers of its batch from its first row on, so every column needs
// a layout whose rows start at a byte: a bool column (bit-packed) and a DictString column
// are refused here.
std::expected<THopPlanData, NQumir::TError> PlanHop(
    const NQumir::NAst::TStructType& inputType,
    const std::string& timeColumn,
    const std::vector<std::string>& outputs,
    bool windowStart,
    uint64_t slide,
    uint64_t size,
    uint64_t offset);

// PlanHop, then compiles its program: the plan's Kernel is the program's index in the
// compiler's sink.
std::expected<THopPlanData, NQumir::TError> CompileHopPlan(
    TKernelCompiler& compiler,
    const NQumir::NAst::TStructType& inputType,
    const std::string& timeColumn,
    const std::vector<std::string>& outputs,
    bool windowStart,
    uint64_t slide,
    uint64_t size,
    uint64_t offset);

// Binds `kernels`, the program of the plan's rows and time column, to `plan`.
std::shared_ptr<const THopCode> MakeHopCode(TKernelCompiler::THopDispatch kernels, THopPlanData plan);

// One lane of HOP: repeats every row of its input once per window that holds it.
// The output has the input columns of the plan's Outputs and then, when the plan says
// so, $window_start, the start of the row's window.
//
// Input batches may come in any time order. A batch whose rows are all selected and
// have a time, in time order, is windowed as it is; any other is first gathered into
// a copy of its selected rows with a time, stably sorted by time (hop_sort).
//
// A window is a view of its batch: it copies no value and writes only its own
// $window_start and, past the first row of the batch, its string offsets. Each
// Execute pushes at most one window, so the windows of a batch never hold their
// buffers all at once.
// A window that spans batches comes out as one piece per batch; the task carries
// nothing from one batch to the next. Rows with a NULL time and unselected rows
// are in no window.
//
// A watermark W of the input becomes W', the start of the first window that holds W,
// sent when it rises. It bounds the window grid, not an output column: every later row
// belongs to windows that start at or after W', so its time is >= W' too. An idle mark,
// and the watermark that ends it, go on at once with the W' of their time; after rows, the
// next mark goes on even when W' has not moved.
class THopTask final : public ITask {
public:
    THopTask(std::shared_ptr<const THopCode> code, TInputPort input, TOutputPort output);
    ~THopTask() override;

    ETaskResult Execute() override;
    void ConfigureInstrumentation(TTaskInstrumentationSetup& setup) override;
    bool RebindPort(const TPortRebind& rebind) override;

private:
    // Takes the reference of `batch`.
    void OpenBatch(TRowSet& batch);
    void CloseBatch();
    bool NextWindow(TRowSet& window);
    TRowSet MakeWindow(int64_t begin, int64_t end, uint64_t start) const;
    int64_t LowerBound(int64_t from, uint64_t bound) const;

    std::shared_ptr<const THopCode> Code_;
    TInputPort Input_;
    TOutputPort Output_;

    // The open batch, which its windows share: the last of them releases it.
    std::shared_ptr<TRowSet> Batch_;
    const char* Times_ = nullptr;
    int64_t Rows_ = 0;
    uint64_t Window_ = 0;
    uint64_t LastWindow_ = 0;
    // The bounds of the previous window: those of the next are not before them.
    int64_t Begin_ = 0;
    int64_t End_ = 0;

    // A window whose push was refused.
    TRowSet Pending_ = {};
    bool HasPending_ = false;
    TPendingWatermark Watermark_;
    // As TSourceTask::SentWatermark_: none after a batch that followed an idle mark.
    std::optional<TWatermark> SentBound_ = TWatermark{};
    bool OutputFinished_ = false;
};

} // namespace NScheduler
} // namespace NQdb
