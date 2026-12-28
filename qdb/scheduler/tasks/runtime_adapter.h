#pragma once

#include <qdb/exec/runtime_filter.h>
#include <qdb/exec/instrumentation/operator.h>
#include <qdb/io/io.h>
#include <qdb/io/rowset_ops.h>
#include <qdb/kernel/abi.h>
#include <qdb/kernel/execution_context.h>
#include <qdb/kernel/generated_fwd.h>
#include <qdb/kernel/kept_inputs.h>
#include <qdb/modules/qumirdb_runtime.h>
#include <qdb/scheduler/port.h>
#include <qdb/scheduler/slot.h>
#include <qdb/scheduler/task.h>
#include <qdb/scheduler/tasks/task_state.h>

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <vector>

namespace NQdb {
namespace NScheduler {

struct TTaskNode;

enum class EAuxInputStatus { Ready, NeedProducer, Waiting, Failed };

// The producers behind the dependency edges into `consumer`: NeedProducer while
// one is idle, Ready once all finished (also when there are none), else Waiting.
EAuxInputStatus PollDependencies(const TTaskNode& consumer);

// Query-local auxiliary input. It carries filter publication state rather
// than rowsets; dependency edges supply demand and wakeups.
class TAuxInput {
public:
    void AddFilter(std::shared_ptr<IRuntimeFilterProbe> filter);
    // The producers are the sources of the consumer's dependency edges.
    void SetConsumer(const TTaskNode& consumer);
    bool Ready() const;
    EAuxInputStatus Poll() const;

private:
    std::vector<std::shared_ptr<IRuntimeFilterProbe>> Filters_;
    const TTaskNode* Consumer_ = nullptr;
};

struct TSourceCode {
    // OK: rowSet is produced; with no rows when the source only passed over data, and
    // the task reads on. WAITING: no data yet; may be returned again at
    // any time, so Next must tolerate a call before the external wake.
    // FINISHED: no more data.
    using TNext = std::function<ETaskResult(void*, TRowSet&)>;
    // Optional; gives the state's source the wake of its task.
    using TBindWake = std::function<void(void*, TSourceWake)>;
    // Optional: the event-time watermark of the rows handed out so far, of time 0 for none; an
    // idle mark while the source has no rows for now (ISource::Idle).
    using TGetWatermark = std::function<TWatermark(void*)>;
    // Optional: the late and the duplicate rows its source dropped (ISource::DroppedRows); any
    // thread may call it.
    using TGetDroppedRows = std::function<TDroppedRows(void*)>;

    explicit TSourceCode(TNext next, TNext nextWindowed = nullptr, TBindWake bindWake = {});

    TNext Next;
    // Next for the pipeline that reads the source in its own task (TKernelTask): a batch
    // whose windows the source decodes as the pipeline reads them (ISource::NextWindowed).
    TNext NextWindowed;
    TBindWake BindWake;
    TGetWatermark Watermark;
    TGetDroppedRows DroppedRows;
};

struct TUnaryCode {
    using TProcess = std::function<void(void*, TRowSet&)>;

    explicit TUnaryCode(TProcess process);

    TProcess Process;
};

struct TSinkCode {
    // OK: written. WAITING: not written, the same rowSet is passed again, maybe
    // before the external wake; Write must be idempotent for a rejected rowSet.
    using TWrite = std::function<ETaskResult(void*, const TRowSet&)>;
    // Optional; called after the last Write. OK: the task finishes. WAITING:
    // called again, maybe before the external wake, so it must be idempotent.
    using TFinish = std::function<ETaskResult(void*)>;
    // Optional: takes a watermark of the input in order with the row sets, OK or
    // WAITING as Write. Without it a watermark on the input is a bug.
    using TWriteWatermark = std::function<ETaskResult(void*, TWatermark)>;

    explicit TSinkCode(TWrite write, TFinish finish = {});

    TWrite Write;
    TFinish Finish;
    TWriteWatermark WriteWatermark;
};

struct TBlockingCode {
    using TProcess = std::function<ETaskResult(ITaskState&, TInputPort&, TRowSet&)>;

    explicit TBlockingCode(TProcess process);

    TProcess Process;
};

struct THashShuffleCode {
    using THash = std::function<bool(TRowSet*, uint64_t*)>;

    explicit THashShuffleCode(THash hash);
    THashShuffleCode(THash hash,
        std::vector<TValueLayout> inputLayouts,
        size_t targetOutputBatchRows,
        size_t maxOutputBatchRows,
        size_t targetOutputBatchBytes);

    THash Hash;
    // One per input column; without them the task forwards views of its input.
    std::vector<TValueLayout> InputLayouts;
    // An output rowset goes downstream once it reaches one of these.
    size_t TargetOutputBatchRows = 0;
    size_t MaxOutputBatchRows = 0;
    size_t TargetOutputBatchBytes = 0;
    // Reuse hashes produced by a preceding runtime-filter task for this key.
    bool UseInputHash = false;
    // A stream may never end or fill a batch: the open rowsets go on whenever it has no data.
    bool StreamInput = false;
    // Partition p = hash mod Routes.size() goes to output Routes[p]; without
    // Routes, partition p = hash mod outputs goes to output p.
    std::vector<uint32_t> Routes;
};

// A task with several inputs and outputs. Process returns OK with one action
// in `emit`: push RowSet to Outputs[Output], or finish that output; NEED_DATA
// when the input it reads has no data; FINISHED when it is done, which finishes
// the outputs still open.
struct TFanOutCode {
    struct TEmit {
        size_t Output = 0;
        TRowSet RowSet = {};
        bool Finish = false;
    };
    using TProcess = std::function<ETaskResult(ITaskState&, std::span<TInputPort>, TEmit&)>;
    // The input Process reads next; empty means any. Gates WantsInput.
    using TRequiredInput = std::function<std::optional<size_t>(ITaskState&)>;

    explicit TFanOutCode(TProcess process, TRequiredInput requiredInput = {});

    TProcess Process;
    TRequiredInput RequiredInput;
};

// The runtime filters a scan probes in plan order once it decodes their keys
// (IScanFilter), or the one of a runtime filter task; the rows go on with the
// hashes of the last one. Its task waits until every filter is published.
class TScanFilter final : public IScanFilter {
public:
    struct TStage {
        // The probe side of a join hash over KeyColumns of the scan's rows.
        THashShuffleCode::THash Hash;
        std::vector<int64_t> KeyColumns;
        std::shared_ptr<IRuntimeFilterProbe> Probe;
    };

    explicit TScanFilter(size_t stages);
    // Binds stage `index` of the scan task `consumer`.
    void Bind(size_t index, TStage stage, const TTaskNode& consumer);
    const TAuxInput& AuxInput() const;

    std::span<const int64_t> Columns() const override;
    bool Begin(size_t rows, const uint8_t* selection = nullptr) override;
    size_t Filter(TRowSet& batch) override;
    const uint8_t* Selection() const override;
    const uint64_t* Hashes() const override;
    void Attach(TRowSet& batch) override;

private:
    struct TBoundStage : TStage {
        std::shared_ptr<TRuntimeFilterProbeState> State;
        ERuntimeFilterBatch Batch = ERuntimeFilterBatch::Skip;
        bool Active = false;
    };

    std::vector<TBoundStage> Stages_;
    std::vector<int64_t> Columns_;
    std::shared_ptr<TAuxInput> AuxInput_;
    // The batch's selection and the last stage's hashes, for Capacity_ rows; the windows of a
    // batch (IBatchWindows) reuse them, a batch Attach gives them to takes them.
    std::unique_ptr<uint8_t[]> Selection_;
    std::unique_ptr<uint64_t[]> Hashes_;
    size_t Capacity_ = 0;
    size_t Last_ = 0;
    // The hashes and selections of the stages before the last.
    std::vector<uint64_t> StageHashes_;
    std::vector<uint8_t> StageMasks_[2];
};

struct TRuntimeFilterBuildCode {
    THashShuffleCode::THash Hash;
    // Build lanes share a producer binding; each publishes one partial.
    std::shared_ptr<IRuntimeFilterProducer> Producer;
    // When set: widens the partial's KeyRangeKeys key ranges by each batch, for
    // the scans the filter's probe side reads.
    std::function<bool(TRowSet*, int64_t*)> KeyRange;
    size_t KeyRangeKeys = 0;
};

struct TRuntimeFilterSinkCode {
    // Takes the partial; called once.
    using TSend = std::function<void(void*, TRuntimeFilterPartial&&)>;

    explicit TRuntimeFilterSinkCode(TSend send);

    TSend Send;
};

struct TRuntimeFilterSourceCode {
    // True once the partial is there, which it then moves out. May be called
    // before the external wake.
    using TTake = std::function<bool(void*, TRuntimeFilterPartial&)>;

    explicit TRuntimeFilterSourceCode(TTake take);

    TTake Take;
};

struct TMergeCode {
    using TProcess = std::function<ETaskResult(
        ITaskState&,
        std::vector<TInputPort>&,
        TRowSet&)>;

    explicit TMergeCode(TProcess process);

    TProcess Process;
};

class TSourceTask final : public ITask {
public:
    // A scan with `filter`, which its state passes to its source, waits for the filter.
    TSourceTask(
        std::shared_ptr<const TSourceCode> code,
        std::shared_ptr<void> state,
        TOutputPort output,
        std::shared_ptr<TScanFilter> filter = nullptr);

    ETaskResult Execute() override;
    void ConfigureInstrumentation(TTaskInstrumentationSetup& setup) override;
    bool RebindPort(const TPortRebind& rebind) override;
    bool WantsInput(const TTaskEdge& edge) const noexcept override;
    bool TryNotifyDependency() noexcept override;

    // Only for a task built with empty code (a remote source), before it is scheduled.
    void BindCode(std::shared_ptr<const TSourceCode> code, std::shared_ptr<void> state);
    // Before the task is scheduled; a no-op for code that cannot wait.
    void BindWake(TSourceWake wake);
    const std::shared_ptr<const TSourceCode>& Code() const;
    TScanFilter* Filter() const;

    // For the kernel task that runs the scan's pipeline instead (TKernelTask): the next batch
    // of TSourceCode::NextWindowed. OK, NEED_DATA while the filter waits, WAITING or FINISHED.
    ETaskResult ReadWindowed(TRowSet& rowSet);
    // For that task too: the source's watermark once it rose above the last one taken or turned
    // idle or back, else none.
    std::optional<TWatermark> TakeWatermark();
    // TSourceCode::DroppedRows, none without it.
    TDroppedRows DroppedRows() const;

private:
    // The next batch of `next` with rows.
    ETaskResult Read(const TSourceCode::TNext& next, TRowSet& rowSet);
    // The source's watermark if it rose above the last one sent or turned idle or back, else none.
    std::optional<TWatermark> RisenWatermark() const;
    // Pushes RisenWatermark; false while the output is full.
    bool PushWatermark();

    std::shared_ptr<const TSourceCode> Code_;
    std::shared_ptr<void> State_;
    TOutputPort Output_;
    std::shared_ptr<TScanFilter> Filter_;
    // The last mark sent; none after rows that followed an idle mark, which may or may not have
    // ended the idleness at the consumer (a fused kernel may emit nothing), so the next mark goes
    // out even at the same time.
    std::optional<TWatermark> SentWatermark_ = TWatermark{};
    bool Finished_ = false;
    std::atomic<bool> DependencyNotified_ = false;
};

class TRuntimeFilterTask final : public ITask {
public:
    TRuntimeFilterTask(TInputPort input, TOutputPort output);
    ~TRuntimeFilterTask() override;

    ETaskResult Execute() override;
    void ConfigureInstrumentation(TTaskInstrumentationSetup& setup) override;
    bool RebindPort(const TPortRebind& rebind) override;
    bool WantsInput(const TTaskEdge& edge) const noexcept override;
    bool TryNotifyDependency() noexcept override;

    // Its one stage is bound before the task is scheduled.
    TScanFilter& Filter();

private:
    TScanFilter Filter_{1};
    TInputPort Input_;
    TOutputPort Output_;
    TPendingWatermark Watermark_;
    TRowSet CurrentInput_ = {};
    bool HasInput_ = false;
    bool Prepared_ = false;
    bool InputFinished_ = false;
    bool OutputFinished_ = false;
    std::atomic<bool> DependencyNotified_ = false;
};

// A build lane of a runtime filter: adds the key hashes of its rows to the
// filter, passes the rows on with those hashes and publishes its partial when
// its input ends.
class TRuntimeFilterBuildTask final : public ITask {
public:
    TRuntimeFilterBuildTask(
        std::shared_ptr<const TRuntimeFilterBuildCode> code,
        TInputPort input,
        TOutputPort output);
    ~TRuntimeFilterBuildTask() override;

    ETaskResult Execute() override;
    void ConfigureInstrumentation(TTaskInstrumentationSetup& setup) override;
    bool RebindPort(const TPortRebind& rebind) override;
    const IRuntimeFilterProducer* Producer() const;

private:
    TRuntimeFilterBuilder MakeBuilder() const;

    std::shared_ptr<const TRuntimeFilterBuildCode> Code_;
    TInputPort Input_;
    TOutputPort Output_;
    std::optional<TRuntimeFilterBuilder> Builder_;
    TRowSet CurrentInput_ = {};
    bool HasInput_ = false;
    bool OutputFinished_ = false;
};

// Sends the merged partial of one filter's build lanes in this graph, the
// producers of its dependency edges, once they all reached their input end:
// their partials are final then, while their output may still drain. If a lane
// is abandoned first, it sends a partial that passes every key.
class TRuntimeFilterSinkTask final : public ITask {
public:
    // Without a filter, a placeholder that never runs.
    explicit TRuntimeFilterSinkTask(std::shared_ptr<const TRuntimeFilterExport> filter = nullptr);

    ETaskResult Execute() override;
    bool WantsInput(const TTaskEdge& edge) const noexcept override;
    bool TryNotifyDependency() noexcept override;

    // Before it is scheduled: the graph node that holds the task.
    void BindNode(const TTaskNode& node);
    // Only for a task built with empty code, before it is scheduled.
    void BindCode(std::shared_ptr<const TRuntimeFilterSinkCode> code, std::shared_ptr<void> state);
    const std::shared_ptr<const TRuntimeFilterSinkCode>& Code() const;

private:
    bool LaneAbandoned() noexcept;

    std::shared_ptr<const TRuntimeFilterExport> Filter_;
    const TTaskNode* Node_ = nullptr;
    std::shared_ptr<const TRuntimeFilterSinkCode> Code_;
    std::shared_ptr<void> State_;
    bool Sent_ = false;
    std::atomic<bool> DependencyNotified_ = false;
    std::atomic<bool> Abandoned_ = false;
};

// Hands the partial its code receives to a filter as one producer and
// finishes, which wakes the filter tasks behind its dependency edges.
class TRuntimeFilterSourceTask final : public ITask {
public:
    // Without a filter, a placeholder that never runs.
    explicit TRuntimeFilterSourceTask(std::shared_ptr<IRuntimeFilterProducer> filter = nullptr);

    ETaskResult Execute() override;

    // Only for a task built with empty code, before it is scheduled.
    void BindCode(std::shared_ptr<const TRuntimeFilterSourceCode> code, std::shared_ptr<void> state);
    const std::shared_ptr<const TRuntimeFilterSourceCode>& Code() const;

private:
    std::shared_ptr<IRuntimeFilterProducer> Filter_;
    std::shared_ptr<const TRuntimeFilterSourceCode> Code_;
    std::shared_ptr<void> State_;
    bool Finished_ = false;
};

class TUnaryTask final : public ITask {
public:
    TUnaryTask(
        std::shared_ptr<const TUnaryCode> code,
        std::shared_ptr<void> state,
        TInputPort input,
        TOutputPort output);
    ~TUnaryTask() override;

    ETaskResult Execute() override;
    void ConfigureInstrumentation(TTaskInstrumentationSetup& setup) override;
    bool RebindPort(const TPortRebind& rebind) override;

    const std::shared_ptr<const TUnaryCode>& Code() const;
    const std::shared_ptr<void>& State() const;

private:
    std::shared_ptr<const TUnaryCode> Code_;
    std::shared_ptr<void> State_;
    TInputPort Input_;
    TOutputPort Output_;
    TPendingWatermark Watermark_;
    TRowSet CurrentInput_ = {};
    bool HasInput_ = false;
    bool InputFinished_ = false;
    bool OutputFinished_ = false;
};

// A stage kernel of the create/execute ABI (TKernelCreateFn, TKernelExecuteFn)
// and its words; the task adds its string arena and counters (TKernelParams).
struct TKernelCode {
    std::shared_ptr<TKernelSlot> Slot;
    // Owns the query's regex handles; null when the query has none.
    std::shared_ptr<TRuntimeContext> Runtime;
    std::vector<int64_t> Words;
};

// Drives a stage kernel with input ports 0..n-1 and one output: feeds it the
// next batch of the port it asks for (of any open port if it only prefers one),
// or null at that port's end, calls it without input while it has output, and
// pushes each output batch it fills. A watermark of a port it reads goes to the
// kernel's flush (EKernelFlush), which passes it on, takes it or holds it.
// It wakes the producers whose lane it has emptied, asked for or not: waking only
// the asked port's would run the two pipelines of a symmetric join one after the
// other. A producer blocked on an unread batch would wake the task back, and the
// two would spin until the asked port has data (#320).
class TKernelTask final : public ITask {
public:
    // Input port p of the kernel is inputs[p].
    TKernelTask(std::shared_ptr<const TKernelCode> code, std::vector<TInputPort> inputs, TOutputPort output);
    // A pipeline whose input port 0 is `scan`, read in this task a window at a time, so a window
    // stays in cache from its decode to the pipeline's sink (TSourceTask::ReadWindowed).
    TKernelTask(std::shared_ptr<const TKernelCode> code, std::unique_ptr<TSourceTask> scan, TOutputPort output);
    ~TKernelTask() override;

    ETaskResult Execute() override;
    bool WantsInput(const TTaskEdge& edge) const noexcept override;
    bool TryNotifyDependency() noexcept override;
    void ConfigureInstrumentation(TTaskInstrumentationSetup& setup) override;
    bool RebindPort(const TPortRebind& rebind) override;

    TSourceTask* Scan() const;
    // The late window rows its kernel dropped (TKernelCounters); any thread may call it.
    uint64_t LateWindowRows() const;
    // Before the task is scheduled: from then on it keeps the windows its kernel closes on watermarks
    // (qdb_kernel_window_closed) until TakeClosedWindows. Off by default, as a local run takes none.
    void RecordClosedWindows();
    // The windows closed since the last call, with when; any thread may call it.
    std::vector<TClosedWindows::TWindow> TakeClosedWindows();

private:
    // Fetches what Status_ asks for; port gets the input that answered. Every call
    // tries a preferred input first, so the others do not starve it.
    EFetchResult FetchInput(TRowSet& input, int64_t& port, TWatermark& watermark);
    // Calls the kernel's flush with the time of `watermark` of `port` as its bound and acts on its
    // answer; an idle mark goes on as such where the bound would.
    void Flush(int64_t port, TWatermark watermark);
    // Flushes the held bounds again, after an execute that asked for input.
    void RetryHeld();

    std::shared_ptr<const TKernelCode> Code_;
    TStringArena Strings_;
    // Its kernel writes them in its calls; the task publishes them for other threads after each.
    TKernelCounters Counters_;
    TKernelParams Params_;
    // The inputs the kernel keeps (qdb_kernel_keep), released here if the task
    // goes first.
    TKeptInputs Kept_;
    // Counters_.LateWindowRows as of the last execute.
    std::atomic<uint64_t> LateWindowRows_ = 0;
    // Null unless RecordClosedWindows.
    std::unique_ptr<TClosedWindows> ClosedWindows_;
    // Opaque: the kernel's create made it.
    void* State_ = nullptr;
    // What the last execute asked for. The first call has no input, as after
    // HAS_OUTPUT: the kernel names the port it reads first.
    int64_t Status_ = KernelHasOutput;
    std::vector<TInputPort> Inputs_;
    std::unique_ptr<TSourceTask> Scan_;
    std::vector<bool> InputEnded_;
    // Per input port, the watermark whose bound the kernel holds (KernelFlushHeld): flushed again
    // after each execute that asks for input, dropped at the port's end.
    std::vector<std::optional<TWatermark>> Held_;
    bool RetryHeld_ = false;
    // A flush that filled an output, called again once the output is out.
    int64_t FlushPort_ = KernelNoInput;
    TWatermark FlushWatermark_;
    TOutputPort Output_;
    // The last call's output until it is pushed.
    TRowSet Pending_ = {};
    bool HasPending_ = false;
    // A bound the kernel passed, pushed after Pending_.
    TPendingWatermark Watermark_;
    bool Finished_ = false;
};

class TSinkTask final : public ITask {
public:
    TSinkTask(
        std::shared_ptr<const TSinkCode> code,
        std::shared_ptr<void> state,
        TInputPort input);
    ~TSinkTask() override;

    ETaskResult Execute() override;
    void ConfigureInstrumentation(TTaskInstrumentationSetup& setup) override;
    bool RebindPort(const TPortRebind& rebind) override;

    // Only for a task built with empty code (a remote sink), before it is scheduled.
    void BindCode(std::shared_ptr<const TSinkCode> code, std::shared_ptr<void> state);
    const std::shared_ptr<const TSinkCode>& Code() const;
    const IConnection* InputConnection() const;

private:
    std::shared_ptr<const TSinkCode> Code_;
    std::shared_ptr<void> State_;
    TInputPort Input_;
    // An item the code refused, written again first.
    TSlot Pending_{};
    bool HasPending_ = false;
    bool InputFinished_ = false;
    bool Finished_ = false;
};

class TBlockingTask final : public ITask {
public:
    TBlockingTask(
        std::shared_ptr<const TBlockingCode> code,
        std::shared_ptr<ITaskState> state,
        TInputPort input,
        TOutputPort output);
    ~TBlockingTask() override;

    ETaskResult Execute() override;
    void ConfigureInstrumentation(TTaskInstrumentationSetup& setup) override;
    bool RebindPort(const TPortRebind& rebind) override;

private:
    std::shared_ptr<const TBlockingCode> Code_;
    std::shared_ptr<ITaskState> State_;
    TInputPort Input_;
    TOutputPort Output_;
    TRowSet CurrentOutput_ = {};
    bool HasOutput_ = false;
    bool OutputFinished_ = false;
};

// N-input blocking task: reads several sorted runs and emits one stream.
class TMergeTask final : public ITask {
public:
    TMergeTask(
        std::shared_ptr<const TMergeCode> code,
        std::shared_ptr<ITaskState> state,
        std::vector<TInputPort> inputs,
        TOutputPort output);
    ~TMergeTask() override;

    ETaskResult Execute() override;
    void ConfigureInstrumentation(TTaskInstrumentationSetup& setup) override;
    bool RebindPort(const TPortRebind& rebind) override;

private:
    std::shared_ptr<const TMergeCode> Code_;
    std::shared_ptr<ITaskState> State_;
    std::vector<TInputPort> Inputs_;
    TOutputPort Output_;
    TRowSet CurrentOutput_ = {};
    bool HasOutput_ = false;
    bool OutputFinished_ = false;
};

class TFanOutTask final : public ITask {
public:
    TFanOutTask(
        std::shared_ptr<const TFanOutCode> code,
        std::shared_ptr<ITaskState> state,
        std::vector<TInputPort> inputs,
        std::vector<TOutputPort> outputs);
    ~TFanOutTask() override;

    ETaskResult Execute() override;
    void ConfigureInstrumentation(TTaskInstrumentationSetup& setup) override;
    bool RebindPort(const TPortRebind& rebind) override;
    bool WantsInput(const TTaskEdge& edge) const noexcept override;

private:
    std::shared_ptr<const TFanOutCode> Code_;
    std::shared_ptr<ITaskState> State_;
    std::vector<TInputPort> Inputs_;
    std::vector<TOutputPort> Outputs_;
    std::vector<bool> OutputFinished_;
    TFanOutCode::TEmit Pending_;
    bool HasPending_ = false;
    bool Finished_ = false;
};

// Routes each row by its key hash to the output of its partition. A watermark goes
// after the open rowsets to each distinct lane of the outputs.
class THashShuffleTask final : public ITask {
public:
    THashShuffleTask(
        std::shared_ptr<const THashShuffleCode> code,
        TInputPort input,
        std::vector<TOutputPort> outputs);
    ~THashShuffleTask() override;

    ETaskResult Execute() override;
    void ConfigureInstrumentation(TTaskInstrumentationSetup& setup) override;
    bool RebindPort(const TPortRebind& rebind) override;

private:
    struct TOpenOutput;
    struct TPendingOutput;
    struct TInstrumentationState;
    struct TRouter;

    bool BatchingEnabled() const;
    bool ManyToOne() const;
    void Prepare();
    // Calls fn(row, output) for each selected row, in row order; `hashes` are
    // those of the rows from firstRow on.
    template <typename TFn>
    void RouteRows(const TRowSet& input, size_t firstRow, std::span<const uint64_t> hashes, TFn&& fn);
    std::shared_ptr<uint64_t> ComputeHashes(const std::shared_ptr<TRowSet>& input);
    void Scatter(TRowSet& rowSet);
    void ScatterCopies(const std::shared_ptr<TRowSet>& input);
    void ScatterViews(const std::shared_ptr<TRowSet>& input);
    void ForwardInput(const std::shared_ptr<TRowSet>& input);
    void GatherRows(const TRowSet& input, const uint64_t* hashes);
    void ReserveOutput(size_t dst, const TRowSet& input, std::span<const int32_t> rows, bool hashed);
    void AppendRows(size_t dst, const TRowSet& input, std::span<const int32_t> rows,
        const uint64_t* hashes);
    void EmitOutput(size_t dst, bool shrink = false);
    void EmitOpenOutputs();
    void QueueWatermark(TWatermark watermark);
    ETaskResult PushPending();
    void ClearPending();
    void ObserveInstrumentation();

private:
    std::shared_ptr<const THashShuffleCode> Code_;
    TInputPort Input_;
    std::vector<TOutputPort> Outputs_;
    std::unique_ptr<TRouter> Router_;
    std::unique_ptr<TInstrumentationState> ResourceInstrumentation_;
    std::vector<TOpenOutput> Open_;
    size_t FixedRowBytes_ = 1;
    size_t RowsPerOutput_ = 1;
    // Scratch: the routed rows of each output, not gathered yet; computed hashes.
    std::vector<std::vector<int32_t>> Rows_;
    std::vector<uint64_t> Hashes_;
    std::vector<TPendingOutput> Pending_;
    size_t PendingIndex_ = 0;
    bool InputFinished_ = false;
    bool OutputFinished_ = false;
};

} // namespace NScheduler
} // namespace NQdb
