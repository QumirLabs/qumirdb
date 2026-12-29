#include <qdb/scheduler/tasks/runtime_adapter.h>

#include <qdb/exec/kernel_rowset.h>
#include <qdb/exec/runtime_context.h>
#include <qdb/io/value_type.h>
#include <qdb/kernel/generated.h>
#include <qdb/plan/types/date.h>

#include <qdb/scheduler/graph.h>
#include <qdb/scheduler/instrumentation/task.h>
#include <qdb/scheduler/pipeline_window.h>
#include <qdb/scheduler/slot.h>

#include <qumir/error.h>

#include <algorithm>
#include <bit>
#include <cassert>
#include <cstring>
#include <format>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <utility>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace NQdb {
namespace NScheduler {
namespace {

// Flush a blocking task's buffered output rowset. Returns the result to return
// immediately (OK once pushed, BLOCKED_OUTPUT if the queue is full), or nullopt
// when nothing is pending so the caller proceeds to produce the next output.
std::optional<ETaskResult> FlushPendingOutput(
    bool& hasOutput,
    TOutputPort& output,
    TRowSet& current)
{
    if (!hasOutput) {
        return std::nullopt;
    }
    if (!output.CanPush()) {
        return ETaskResult::BLOCKED_OUTPUT;
    }
    if (!output.Push(std::move(current))) {
        return ETaskResult::BLOCKED_OUTPUT;
    }
    current = {};
    hasOutput = false;
    return ETaskResult::OK;
}

// A gather has a fixed cost per output and column; with fewer rows than this per
// output it is no longer small next to the cost of copying them.
constexpr size_t MinRowsPerGather = 32;

struct THashShuffleRowSetData {
    std::shared_ptr<TRowSet> Input;
    std::vector<uint8_t> Selection;
    std::shared_ptr<uint64_t> Hashes; // nullptr if not computed for this batch
};

// One column of an output rowset being filled.
struct TShuffleColumnData {
    // Values, bits or string payload.
    std::unique_ptr<char[]> Data;
    std::unique_ptr<int64_t[]> Offsets;
    // Allocated when a nullable input arrives, all valid.
    std::unique_ptr<uint8_t[]> Mask;
    size_t PayloadCapacity = 0;
    bool AnyNull = false;
};

struct TMaterializedShuffleRowSetData {
    std::vector<TShuffleColumnData> Gathered;
    std::vector<TColumn> Columns;
    std::unique_ptr<uint64_t[]> Hashes;
};

void DestroyHashShuffleRowSet(TRowSet* rowSet) {
    auto* data = static_cast<THashShuffleRowSetData*>(rowSet->Private);
    delete data;
}

void DestroyMaterializedShuffleRowSet(TRowSet* rowSet) {
    delete static_cast<TMaterializedShuffleRowSetData*>(rowSet->Private);
}

void DestroySharedRowSet(TRowSet* rowSet) {
    Release(rowSet);
    delete rowSet;
}

bool RowSelected(const TRowSet& rowSet, int64_t row) {
    return !rowSet.Selection || rowSet.Selection[row] != 0;
}

bool SourceValid(const TColumn& col, int32_t row) {
    if (!col.Mask) {
        return true;
    }
    const int32_t bit = col.MaskBitOffset + row;
    return ((col.Mask[bit / 8] >> (bit % 8)) & 1) != 0;
}

int64_t OffsetAt(const TColumn& col, int32_t i) {
    if (col.OffsetWidth == 8) {
        return static_cast<const int64_t*>(col.Offsets)[i];
    }
    return static_cast<const int32_t*>(col.Offsets)[i];
}

bool BoolAt(const TColumn& col, int32_t row) {
    const auto* bits = reinterpret_cast<const uint8_t*>(col.Data);
    const int32_t bit = col.DataBitOffset + row;
    return ((bits[bit / 8] >> (bit % 8)) & 1) != 0;
}

void ClearBit(uint8_t* mask, size_t i) {
    mask[i / 8] &= ~(uint8_t(1) << (i % 8));
}

// A constant width makes each copy one load and store. memcpy with a runtime
// width is a libc call per value.
template <size_t Width>
char* GatherValues(char* dst, const char* src, std::span<const int32_t> rows) {
    for (const int32_t row : rows) {
        std::memcpy(dst, src + static_cast<size_t>(row) * Width, Width);
        dst += Width;
    }
    return dst;
}

char* GatherValues(char* dst, const char* src, std::span<const int32_t> rows, size_t width) {
    switch (width) {
    case 1:
        return GatherValues<1>(dst, src, rows);
    case 2:
        return GatherValues<2>(dst, src, rows);
    case 4:
        return GatherValues<4>(dst, src, rows);
    case 8:
        return GatherValues<8>(dst, src, rows);
    case 16:
        return GatherValues<16>(dst, src, rows);
    default:
        break;
    }
    for (const int32_t row : rows) {
        std::memcpy(dst, src + static_cast<size_t>(row) * width, width);
        dst += width;
    }
    return dst;
}

// offsets[i + 1] = offsets[i] + the length of string rows[i]; a null has none.
template <typename TOffset>
void GatherStringOffsets(const TColumn& col, std::span<const int32_t> rows, int64_t* offsets) {
    const auto* src = static_cast<const TOffset*>(col.Offsets);
    int64_t end = offsets[0];
    for (size_t i = 0; i < rows.size(); ++i) {
        const int32_t row = rows[i];
        if (SourceValid(col, row)) {
            end += static_cast<int64_t>(src[row + 1]) - static_cast<int64_t>(src[row]);
        }
        offsets[i + 1] = end;
    }
}

// The string bytes of the given rows; a null has none.
size_t StringBytes(const TColumn& col, std::span<const int32_t> rows) {
    size_t total = 0;
    for (const int32_t row : rows) {
        if (SourceValid(col, row)) {
            total += static_cast<size_t>(OffsetAt(col, row + 1) - OffsetAt(col, row));
        }
    }
    return total;
}

// Grows a string payload holding `used` bytes to at least `bytes`.
void ReservePayload(TShuffleColumnData& column, size_t used, size_t bytes) {
    if (bytes <= column.PayloadCapacity) {
        return;
    }
    const size_t capacity = std::max(bytes, 2 * column.PayloadCapacity);
    auto payload = std::make_unique_for_overwrite<char[]>(capacity);
    if (used > 0) {
        std::memcpy(payload.get(), column.Data.get(), used);
    }
    column.Data = std::move(payload);
    column.PayloadCapacity = capacity;
}

// Moves the first `count` elements of a buffer into one of exactly that size.
template <typename T>
void ShrinkBuffer(std::unique_ptr<T[]>& buffer, size_t count) {
    if (!buffer) {
        return;
    }
    auto exact = std::make_unique_for_overwrite<T[]>(count);
    if (count > 0) {
        std::memcpy(exact.get(), buffer.get(), count * sizeof(T));
    }
    buffer = std::move(exact);
}

void ShrinkOutput(TMaterializedShuffleRowSetData& data, std::span<const TValueLayout> layouts,
    size_t rows)
{
    for (size_t colIdx = 0; colIdx < layouts.size(); ++colIdx) {
        const auto& layout = layouts[colIdx];
        auto& column = data.Gathered[colIdx];
        if (layout.IsString()) {
            ShrinkBuffer(column.Data, static_cast<size_t>(column.Offsets[rows]));
            ShrinkBuffer(column.Offsets, rows + 1);
        } else if (layout.Bitmap) {
            ShrinkBuffer(column.Data, (rows + 7) / 8);
        } else {
            ShrinkBuffer(column.Data, rows * static_cast<size_t>(layout.Width));
        }
        ShrinkBuffer(column.Mask, (rows + 7) / 8);
    }
    ShrinkBuffer(data.Hashes, rows);
}

// The bytes of a row outside string payload; a bitmap counts as one byte.
size_t FixedRowBytes(std::span<const TValueLayout> layouts) {
    size_t total = 0;
    for (const auto& layout : layouts) {
        if (layout.IsString()) {
            total += sizeof(int64_t);
        } else if (layout.Bitmap) {
            total += 1;
        } else {
            total += static_cast<size_t>(layout.Width);
        }
    }
    return std::max<size_t>(total, 1);
}

size_t StringPayloadBytes(const TRowSet& rowSet, std::span<const TValueLayout> layouts) {
    size_t total = 0;
    for (size_t index = 0; index < layouts.size(); ++index) {
        if (layouts[index].IsString()) {
            const auto& column = rowSet.Columns[index];
            total += static_cast<size_t>(OffsetAt(column, static_cast<int32_t>(rowSet.RowCount))
                - OffsetAt(column, 0));
        }
    }
    return total;
}

} // namespace

EAuxInputStatus PollDependencies(const TTaskNode& consumer) {
    bool finished = true;
    for (const auto* edge : consumer.Inbound) {
        if (edge->Kind != ETaskEdgeKind::Dependency) {
            continue;
        }
        const auto state = edge->Src->State.load(std::memory_order_acquire);
        if (state == ETaskState::Idle) {
            return EAuxInputStatus::NeedProducer;
        }
        finished &= state == ETaskState::Finished;
    }
    return finished ? EAuxInputStatus::Ready : EAuxInputStatus::Waiting;
}

void TAuxInput::AddFilter(std::shared_ptr<IRuntimeFilterProbe> filter) {
    Filters_.push_back(std::move(filter));
}

void TAuxInput::SetConsumer(const TTaskNode& consumer) {
    Consumer_ = &consumer;
}

bool TAuxInput::Ready() const {
    return std::all_of(Filters_.begin(), Filters_.end(),
        [](const auto& filter) { return filter->Ready(); });
}

EAuxInputStatus TAuxInput::Poll() const {
    if (Ready()) {
        return EAuxInputStatus::Ready;
    }
    if (!Consumer_) {
        return EAuxInputStatus::Failed;
    }
    const auto producers = PollDependencies(*Consumer_);
    if (producers == EAuxInputStatus::Ready) {
        // Publication and task completion are separate atomic operations.
        return Ready() ? EAuxInputStatus::Ready : EAuxInputStatus::Failed;
    }
    return producers;
}

TSourceCode::TSourceCode(TNext next, TNext nextWindowed, TBindWake bindWake)
    : Next(std::move(next))
    , NextWindowed(std::move(nextWindowed))
    , BindWake(std::move(bindWake))
{}

TUnaryCode::TUnaryCode(TProcess process)
    : Process(std::move(process))
{}

TSinkCode::TSinkCode(TWrite write, TFinish finish)
    : Write(std::move(write))
    , Finish(std::move(finish))
{}

TRuntimeFilterSinkCode::TRuntimeFilterSinkCode(TSend send)
    : Send(std::move(send))
{}

TRuntimeFilterSourceCode::TRuntimeFilterSourceCode(TTake take)
    : Take(std::move(take))
{}

TBlockingCode::TBlockingCode(TProcess process)
    : Process(std::move(process))
{}

TFanOutCode::TFanOutCode(TProcess process, TRequiredInput requiredInput)
    : Process(std::move(process))
    , RequiredInput(std::move(requiredInput))
{}

TMergeCode::TMergeCode(TProcess process)
    : Process(std::move(process))
{}

THashShuffleCode::THashShuffleCode(THash hash)
    : Hash(std::move(hash))
{}

THashShuffleCode::THashShuffleCode(THash hash,
    std::vector<TValueLayout> inputLayouts,
    size_t targetOutputBatchRows,
    size_t maxOutputBatchRows,
    size_t targetOutputBatchBytes)
    : Hash(std::move(hash))
    , InputLayouts(std::move(inputLayouts))
    , TargetOutputBatchRows(targetOutputBatchRows)
    , MaxOutputBatchRows(maxOutputBatchRows)
    , TargetOutputBatchBytes(targetOutputBatchBytes)
{}

namespace {

// A consumer of `input` waits for it: NEED_DATA until it is published.
bool AuxInputPending(const TAuxInput& input) {
    switch (input.Poll()) {
        case EAuxInputStatus::Ready: return false;
        case EAuxInputStatus::NeedProducer:
        case EAuxInputStatus::Waiting: return true;
        case EAuxInputStatus::Failed:
            throw std::logic_error(
                "auxiliary producers finished without publishing input");
    }
    return true;
}

// The dependency producers while `input` needs them, then the rowset inputs.
bool WantsAuxInput(const TAuxInput& input, const TTaskEdge& edge) noexcept {
    switch (input.Poll()) {
        case EAuxInputStatus::Ready:
            return edge.Kind == ETaskEdgeKind::Rowset;
        case EAuxInputStatus::NeedProducer:
            return edge.Kind == ETaskEdgeKind::Dependency;
        case EAuxInputStatus::Waiting:
        case EAuxInputStatus::Failed:
            return false;
    }
    return false;
}

// Wakes the consumer once, when `input` is published or has failed.
bool NotifyAuxDependency(const TAuxInput& input, std::atomic<bool>& notified) noexcept {
    const auto status = input.Poll();
    if (status != EAuxInputStatus::Ready
        && status != EAuxInputStatus::Failed) {
        return false;
    }
    bool expected = false;
    return notified.compare_exchange_strong(expected, true,
        std::memory_order_acq_rel);
}

} // namespace

TSourceTask::TSourceTask(
    std::shared_ptr<const TSourceCode> code,
    std::shared_ptr<void> state,
    TOutputPort output,
    std::shared_ptr<TScanFilter> filter)
    : Code_(std::move(code))
    , State_(std::move(state))
    , Output_(output)
    , Filter_(std::move(filter))
{}

TScanFilter* TSourceTask::Filter() const {
    return Filter_.get();
}

ETaskResult TSourceTask::Read(const TSourceCode::TNext& next, TRowSet& rowSet) {
    auto result = next(State_.get(), rowSet);
    // A run answers OK only when it hands on a batch, so it reads on past the empty ones.
    while (result == ETaskResult::OK && !rowSet.RowCount) {
        Release(&rowSet);
        rowSet = TRowSet{};
        result = next(State_.get(), rowSet);
    }
    if (result == ETaskResult::OK && SentWatermark_ && SentWatermark_->Idle()) {
        SentWatermark_.reset();
    }
    Finished_ = result == ETaskResult::FINISHED;
    return result;
}

ETaskResult TSourceTask::ReadWindowed(TRowSet& rowSet) {
    if (Finished_) {
        return ETaskResult::FINISHED;
    }
    if (Filter_ && AuxInputPending(Filter_->AuxInput())) {
        return ETaskResult::NEED_DATA;
    }
    return Read(Code_->NextWindowed, rowSet);
}

bool TSourceTask::WantsInput(const TTaskEdge& edge) const noexcept {
    return !Filter_ || WantsAuxInput(Filter_->AuxInput(), edge);
}

bool TSourceTask::TryNotifyDependency() noexcept {
    return !Filter_ || NotifyAuxDependency(Filter_->AuxInput(), DependencyNotified_);
}

void TSourceTask::BindCode(std::shared_ptr<const TSourceCode> code, std::shared_ptr<void> state) {
    assert(!Code_);
    Code_ = std::move(code);
    State_ = std::move(state);
}

void TSourceTask::BindWake(TSourceWake wake) {
    if (Code_->BindWake) {
        Code_->BindWake(State_.get(), std::move(wake));
    }
}

const std::shared_ptr<const TSourceCode>& TSourceTask::Code() const {
    return Code_;
}

std::optional<TWatermark> TSourceTask::RisenWatermark() const {
    if (!Code_->Watermark) {
        return std::nullopt;
    }
    const auto watermark = Code_->Watermark(State_.get());
    if (!SentWatermark_ || watermark.Time > SentWatermark_->Time || watermark.Idle() != SentWatermark_->Idle()) {
        return watermark;
    }
    return std::nullopt;
}

std::optional<TWatermark> TSourceTask::TakeWatermark() {
    const auto watermark = RisenWatermark();
    if (watermark) {
        SentWatermark_ = *watermark;
    }
    return watermark;
}

TDroppedRows TSourceTask::DroppedRows() const {
    return Code_->DroppedRows ? Code_->DroppedRows(State_.get()) : TDroppedRows{};
}

bool TSourceTask::PushWatermark() {
    const auto watermark = RisenWatermark();
    if (!watermark) {
        return true;
    }
    if (!Output_.PushWatermark(*watermark)) {
        return false;
    }
    SentWatermark_ = *watermark;
    return true;
}

ETaskResult TSourceTask::Execute() {
    if (Finished_) {
        return ETaskResult::FINISHED;
    }
    if (Filter_ && AuxInputPending(Filter_->AuxInput())) {
        return ETaskResult::NEED_DATA;
    }
    // The watermark of the rows pushed so far goes before the task reads on.
    const auto sent = SentWatermark_;
    if (!PushWatermark() || !Output_.CanPush()) {
        return ETaskResult::BLOCKED_OUTPUT;
    }

    TRowSet rowSet{};
    const auto next = Read(Code_->Next, rowSet);
    if (next == ETaskResult::WAITING) {
        // Windows close while the source waits. OK wakes the consumer of a watermark
        // pushed in this run, WAITING would not; the next run waits.
        if (!PushWatermark()) {
            return ETaskResult::BLOCKED_OUTPUT;
        }
        return SentWatermark_ == sent ? ETaskResult::WAITING : ETaskResult::OK;
    }
    if (next == ETaskResult::FINISHED) {
        Output_.Finish();
        return ETaskResult::FINISHED;
    }

    if (!Output_.Push(std::move(rowSet))) {
        Release(&rowSet);
        return ETaskResult::BLOCKED_OUTPUT;
    }
    return ETaskResult::OK;
}

namespace {

// The hash kernel writes the hashes of selected rows only, and the probe writes
// every mask byte, so neither buffer is zeroed.
struct TRuntimeFilterRowSetData {
    TRowSet Input;
    std::unique_ptr<uint8_t[]> Selection;
    std::unique_ptr<uint64_t[]> Hashes;
};

void DestroyRuntimeFilterRowSet(TRowSet* rowSet) {
    auto* data = static_cast<TRuntimeFilterRowSetData*>(rowSet->Private);
    Release(&data->Input);
    delete data;
}

} // namespace

TScanFilter::TScanFilter(size_t stages)
    : Stages_(stages)
    , AuxInput_(std::make_shared<TAuxInput>())
{}

void TScanFilter::Bind(size_t index, TStage stage, const TTaskNode& consumer) {
    AuxInput_->AddFilter(stage.Probe);
    AuxInput_->SetConsumer(consumer);
    Columns_.insert(Columns_.end(), stage.KeyColumns.begin(), stage.KeyColumns.end());
    std::ranges::sort(Columns_);
    Columns_.erase(std::unique(Columns_.begin(), Columns_.end()), Columns_.end());
    static_cast<TStage&>(Stages_.at(index)) = std::move(stage);
}

const TAuxInput& TScanFilter::AuxInput() const {
    return *AuxInput_;
}

std::span<const int64_t> TScanFilter::Columns() const {
    return Columns_;
}

bool TScanFilter::Begin(size_t rows, const uint8_t* selection) {
    const auto selected = SelectedRows(rows, selection);
    if (!selected) {
        return false;
    }
    bool active = false;
    for (size_t i = 0; i < Stages_.size(); ++i) {
        auto& stage = Stages_[i];
        if (!stage.State) {
            stage.State = stage.Probe->CreateProbeState();
        }
        // Filter takes the batch at a stage only if the stages before it keep rows.
        stage.Batch = stage.Probe->NextBatch(*stage.State);
        stage.Active = stage.Batch == ERuntimeFilterBatch::Probe;
        if (stage.Active) {
            active = true;
            Last_ = i;
        }
    }
    if (!active) {
        for (auto& stage : Stages_) {
            stage.Probe->CountBatch(*stage.State, selected, stage.Batch);
        }
        return false;
    }
    if (Capacity_ < rows) {
        Selection_ = std::make_unique_for_overwrite<uint8_t[]>(rows);
        Hashes_.reset();
        Capacity_ = rows;
    }
    if (Stages_.back().Active && !Hashes_) {
        Hashes_ = std::make_unique_for_overwrite<uint64_t[]>(Capacity_);
    }
    return true;
}

size_t TScanFilter::Filter(TRowSet& batch) {
    const auto rows = static_cast<size_t>(batch.RowCount);
    if (Stages_.size() > 1 && StageHashes_.size() < rows) {
        StageHashes_.resize(rows);
        StageMasks_[0].resize(rows);
        StageMasks_[1].resize(rows);
    }
    // A batch of a source that does not decode its columns may come selected.
    uint8_t* const input = batch.Selection;
    uint8_t* selection = input;
    size_t selected = SelectedRows(rows, input);
    for (size_t i = 0; i < Stages_.size() && selected; ++i) {
        auto& stage = Stages_[i];
        stage.Probe->CountBatch(*stage.State, selected, stage.Batch);
        if (!stage.Active) {
            continue;
        }
        uint64_t* hashes = i + 1 == Stages_.size() ? Hashes_.get() : StageHashes_.data();
        batch.Selection = selection;
        if (!stage.Hash(&batch, hashes)) {
            throw std::runtime_error("runtime filter hash kernel failed");
        }
        uint8_t* output = i == Last_ ? Selection_.get()
            : selection == StageMasks_[0].data() ? StageMasks_[1].data() : StageMasks_[0].data();
        const size_t accepted = stage.Probe->MayContainBatch(
            std::span<const uint64_t>(hashes, rows), std::span<uint8_t>(output, rows), *stage.State, selected,
            selection ? std::span<const uint8_t>(selection, rows) : std::span<const uint8_t>{});
        selection = output;
        selected = accepted;
    }
    batch.Selection = input;
    // A stage the stages before it left no row has not taken the batch, and the batch drops.
    return selected;
}

const uint8_t* TScanFilter::Selection() const {
    return Selection_.get();
}

// A previous filter may have hashed a different key: only the last one's hashes go on.
const uint64_t* TScanFilter::Hashes() const {
    return Stages_.back().Active ? Hashes_.get() : nullptr;
}

void TScanFilter::Attach(TRowSet& batch) {
    auto data = std::make_unique<TRuntimeFilterRowSetData>();
    data->Input = batch;
    batch.Selection = Selection_.get();
    batch.Hash = const_cast<uint64_t*>(Hashes());
    data->Selection = std::move(Selection_);
    data->Hashes = std::move(Hashes_);
    Capacity_ = 0;
    batch.Destroy = DestroyRuntimeFilterRowSet;
    batch.Private = data.release();
    batch.RefCount = 1;
}

TRuntimeFilterTask::TRuntimeFilterTask(TInputPort input, TOutputPort output)
    : Input_(input)
    , Output_(output)
{}

TRuntimeFilterTask::~TRuntimeFilterTask() {
    if (HasInput_) {
        Release(&CurrentInput_);
    }
}

TScanFilter& TRuntimeFilterTask::Filter() {
    return Filter_;
}

// The input runs while the filter is built, as the task tests only what comes out of it. The lane
// bounds the rows that wait.
bool TRuntimeFilterTask::WantsInput(const TTaskEdge& edge) const noexcept {
    if (edge.Kind == ETaskEdgeKind::Rowset) {
        return !edge.Connection->Readable(edge.SrcLane, edge.DstLane);
    }
    return WantsAuxInput(Filter_.AuxInput(), edge);
}

bool TRuntimeFilterTask::TryNotifyDependency() noexcept {
    return NotifyAuxDependency(Filter_.AuxInput(), DependencyNotified_);
}

ETaskResult TRuntimeFilterTask::Execute() {
    if (OutputFinished_) {
        return ETaskResult::FINISHED;
    }
    if (AuxInputPending(Filter_.AuxInput())) {
        return ETaskResult::NEED_DATA;
    }

    if (Watermark_.Mark) {
        return Watermark_.Push(Output_);
    }
    if (!HasInput_ && !InputFinished_) {
        TWatermark watermark;
        auto fetch = Input_.Fetch(CurrentInput_, watermark);
        if (fetch == EFetchResult::OK) {
            HasInput_ = true;
        } else if (fetch == EFetchResult::WATERMARK) {
            Watermark_.Mark = watermark;
            return Watermark_.Push(Output_);
        } else if (fetch == EFetchResult::FINISHED) {
            InputFinished_ = true;
        } else {
            return ETaskResult::NEED_DATA;
        }
    }
    if (!HasInput_) {
        OutputFinished_ = true;
        Output_.Finish();
        return ETaskResult::FINISHED;
    }
    if (!Output_.CanPush()) {
        return ETaskResult::BLOCKED_OUTPUT;
    }

    if (!Prepared_) {
        // A previous filter may have hashed a different key.
        CurrentInput_.Hash = nullptr;
        FilterBatch(CurrentInput_, Filter_);
        if (!CurrentInput_.RowCount) {
            Release(&CurrentInput_);
            CurrentInput_ = {};
            HasInput_ = false;
            return ETaskResult::OK;
        }
        Prepared_ = true;
    }
    if (!Output_.Push(std::move(CurrentInput_))) {
        return ETaskResult::BLOCKED_OUTPUT;
    }
    CurrentInput_ = {};
    HasInput_ = false;
    Prepared_ = false;
    return ETaskResult::OK;
}

TRuntimeFilterBuildTask::TRuntimeFilterBuildTask(
    std::shared_ptr<const TRuntimeFilterBuildCode> code,
    TInputPort input,
    TOutputPort output)
    : Code_(std::move(code))
    , Input_(input)
    , Output_(output)
{}

TRuntimeFilterBuildTask::~TRuntimeFilterBuildTask() {
    if (HasInput_) {
        Release(&CurrentInput_);
    }
}

const IRuntimeFilterProducer* TRuntimeFilterBuildTask::Producer() const {
    return Code_->Producer.get();
}

TRuntimeFilterBuilder TRuntimeFilterBuildTask::MakeBuilder() const
{
    auto builder = Code_->Producer->MakeBuilder();
    // A lane without rows still sizes its ranges: no ranges would leave the
    // merged filter without any.
    builder.KeyRanges().resize(Code_->KeyRangeKeys);
    return builder;
}

ETaskResult TRuntimeFilterBuildTask::Execute() {
    if (OutputFinished_) {
        return ETaskResult::FINISHED;
    }
    if (!HasInput_) {
        TRowSet input{};
        const auto fetch = Input_.Fetch(input);
        if (fetch == EFetchResult::NO_DATA) {
            return ETaskResult::NEED_DATA;
        }
        if (fetch == EFetchResult::FINISHED) {
            auto builder = Builder_ ? std::move(*Builder_) : MakeBuilder();
            Code_->Producer->FinishProducer(std::move(builder).TakePartial());
            Builder_.reset();
            OutputFinished_ = true;
            Output_.Finish();
            return ETaskResult::FINISHED;
        }
        const size_t rows = static_cast<size_t>(input.RowCount);
        auto data = std::make_unique<TRuntimeFilterRowSetData>();
        data->Hashes = std::make_unique_for_overwrite<uint64_t[]>(rows);
        if (!Code_->Hash(&input, data->Hashes.get())) {
            throw std::runtime_error("runtime filter build hash kernel failed");
        }
        if (!Builder_) {
            Builder_.emplace(MakeBuilder());
        }
        Builder_->Add(std::span<const uint64_t>(data->Hashes.get(), rows), input.Selection
            ? std::span<const uint8_t>(input.Selection, rows)
            : std::span<const uint8_t>{});
        static_assert(sizeof(TRuntimeFilterKeyRange) == 2 * sizeof(int64_t));
        if (Code_->KeyRange
            && !Code_->KeyRange(&input, reinterpret_cast<int64_t*>(Builder_->KeyRanges().data())))
        {
            throw std::runtime_error("runtime filter build key-range kernel failed");
        }
        data->Input = input;
        CurrentInput_ = input;
        CurrentInput_.Hash = data->Hashes.get();
        CurrentInput_.Destroy = DestroyRuntimeFilterRowSet;
        CurrentInput_.Private = data.release();
        CurrentInput_.RefCount = 1;
        HasInput_ = true;
    }
    if (!Output_.Push(std::move(CurrentInput_))) {
        return ETaskResult::BLOCKED_OUTPUT;
    }
    CurrentInput_ = {};
    HasInput_ = false;
    return ETaskResult::OK;
}

namespace {

// A lane retired without finishing was abandoned (see Retire), maybe before it
// delivered its partial.
bool AnyLaneAbandoned(const TTaskNode& sink) {
    return std::ranges::any_of(sink.Inbound, [](const TTaskEdge* edge) {
        return edge->Kind == ETaskEdgeKind::Dependency
            && edge->Src->Retired.load(std::memory_order_acquire)
            && edge->Src->State.load(std::memory_order_acquire) != ETaskState::Finished;
    });
}

} // namespace

TRuntimeFilterSinkTask::TRuntimeFilterSinkTask(std::shared_ptr<const TRuntimeFilterExport> filter)
    : Filter_(std::move(filter))
{}

void TRuntimeFilterSinkTask::BindNode(const TTaskNode& node) {
    Node_ = &node;
}

void TRuntimeFilterSinkTask::BindCode(
    std::shared_ptr<const TRuntimeFilterSinkCode> code, std::shared_ptr<void> state) {
    assert(!Code_);
    Code_ = std::move(code);
    State_ = std::move(state);
}

const std::shared_ptr<const TRuntimeFilterSinkCode>& TRuntimeFilterSinkTask::Code() const {
    return Code_;
}

bool TRuntimeFilterSinkTask::WantsInput(const TTaskEdge& edge) const noexcept {
    return edge.Kind == ETaskEdgeKind::Dependency && !Filter_->Complete()
        && PollDependencies(*Node_) == EAuxInputStatus::NeedProducer;
}

// A lane wakes its dependency consumers after every run that may push output,
// so also after the run that finished its partial, and when it is abandoned.
bool TRuntimeFilterSinkTask::TryNotifyDependency() noexcept {
    return (Filter_->Complete() || LaneAbandoned())
        && !DependencyNotified_.exchange(true, std::memory_order_acq_rel);
}

// Latched: a lane abandoned while it runs may still finish, and the one-shot
// wake must not be spent on a state that turns back.
bool TRuntimeFilterSinkTask::LaneAbandoned() noexcept {
    if (!Abandoned_.load(std::memory_order_acquire) && AnyLaneAbandoned(*Node_)) {
        Abandoned_.store(true, std::memory_order_release);
    }
    return Abandoned_.load(std::memory_order_acquire);
}

ETaskResult TRuntimeFilterSinkTask::Execute() {
    if (!Sent_) {
        if (Filter_->Complete()) {
            Code_->Send(State_.get(), Filter_->Merged());
        } else if (LaneAbandoned()) {
            // The export may never complete; passing every key is always correct.
            Code_->Send(State_.get(), Filter_->PassAll());
        } else {
            return ETaskResult::NEED_DATA;
        }
        Sent_ = true;
    }
    return ETaskResult::FINISHED;
}

TRuntimeFilterSourceTask::TRuntimeFilterSourceTask(std::shared_ptr<IRuntimeFilterProducer> filter)
    : Filter_(std::move(filter))
{}

void TRuntimeFilterSourceTask::BindCode(
    std::shared_ptr<const TRuntimeFilterSourceCode> code, std::shared_ptr<void> state) {
    assert(!Code_);
    Code_ = std::move(code);
    State_ = std::move(state);
}

const std::shared_ptr<const TRuntimeFilterSourceCode>& TRuntimeFilterSourceTask::Code() const {
    return Code_;
}

ETaskResult TRuntimeFilterSourceTask::Execute() {
    if (!Finished_) {
        TRuntimeFilterPartial partial;
        if (!Code_->Take(State_.get(), partial)) {
            return ETaskResult::WAITING;
        }
        Filter_->FinishProducer(std::move(partial));
        Finished_ = true;
    }
    return ETaskResult::FINISHED;
}

TUnaryTask::TUnaryTask(
    std::shared_ptr<const TUnaryCode> code,
    std::shared_ptr<void> state,
    TInputPort input,
    TOutputPort output)
    : Code_(std::move(code))
    , State_(std::move(state))
    , Input_(input)
    , Output_(output)
{}

TUnaryTask::~TUnaryTask() {
    if (HasInput_) {
        Release(&CurrentInput_);
    }
}

ETaskResult TUnaryTask::Execute() {
    if (OutputFinished_) {
        return ETaskResult::FINISHED;
    }
    if (Watermark_.Mark) {
        return Watermark_.Push(Output_);
    }

    if (!HasInput_ && !InputFinished_) {
        TWatermark watermark;
        auto fetch = Input_.Fetch(CurrentInput_, watermark);
        if (fetch == EFetchResult::OK) {
            HasInput_ = true;
        } else if (fetch == EFetchResult::WATERMARK) {
            Watermark_.Mark = watermark;
            return Watermark_.Push(Output_);
        } else if (fetch == EFetchResult::FINISHED) {
            InputFinished_ = true;
        } else {
            return ETaskResult::NEED_DATA;
        }
    }

    if (!HasInput_) {
        OutputFinished_ = true;
        Output_.Finish();
        return ETaskResult::FINISHED;
    }

    if (!Output_.CanPush()) {
        return ETaskResult::BLOCKED_OUTPUT;
    }

    Code_->Process(State_.get(), CurrentInput_);
    if (!Output_.Push(std::move(CurrentInput_))) {
        return ETaskResult::BLOCKED_OUTPUT;
    }
    CurrentInput_ = {};
    HasInput_ = false;
    return ETaskResult::OK;
}

const std::shared_ptr<const TUnaryCode>& TUnaryTask::Code() const {
    return Code_;
}

const std::shared_ptr<void>& TUnaryTask::State() const {
    return State_;
}

namespace {

// The input port that a NEED_INPUT or a PREFER_INPUT status names.
int64_t AskedPort(int64_t status) {
    return status >= KernelNeedInput ? status - KernelNeedInput : KernelPreferInput - status;
}

// The query error that a kernel stopped on.
[[noreturn]] void ThrowKernelFailure(const TKernelCounters& counters) {
    if (counters.Failure == KernelFailureLateWindowRow) {
        throw NQumir::TError("windowed aggregate: a row of a closed window: a partition that was idle came back "
            "below the watermark; late = fail of its table fails the query on a late row");
    }
    // The bound as the dedup error prints W_p: a time as its column holds it, never negative.
    const auto kind = static_cast<EValueKind>(counters.Time);
    const auto key = static_cast<int64_t>(counters.Bound);
    const auto at = counters.Bound == 0 ? std::string("before the first window bound")
        : "at window bound W'=" + (kind == EValueKind::Timestamp ? FormatTimestamp(key)
            : kind == EValueKind::Date ? FormatDate(key) : std::to_string(counters.Bound));
    throw NQumir::TError(std::format("windowed aggregate: {} open groups exceed stream:max_window_groups ({}) {}; "
        "event time stalls, the windows are too wide, or one batch spans too many windows",
        counters.Groups, counters.MaxGroups, at));
}

} // namespace

TKernelTask::TKernelTask(
    std::shared_ptr<const TKernelCode> code, std::vector<TInputPort> inputs, TOutputPort output)
    : Code_(std::move(code))
    , Params_{
          .Strings = &Strings_,
          .Words = Code_->Words.data(),
          .Counters = &Counters_,
      }
    , Inputs_(std::move(inputs))
    , InputEnded_(Inputs_.size(), false)
    , Held_(Inputs_.size())
    , Output_(output)
{}

TKernelTask::TKernelTask(
    std::shared_ptr<const TKernelCode> code, std::unique_ptr<TSourceTask> scan, TOutputPort output)
    : TKernelTask(std::move(code), std::vector<TInputPort>{}, output)
{
    Scan_ = std::move(scan);
    InputEnded_.assign(1, false);
    Held_.assign(1, std::nullopt);
}

TSourceTask* TKernelTask::Scan() const {
    return Scan_.get();
}

TKernelTask::~TKernelTask() {
    if (HasPending_) {
        Release(&Pending_);
    }
}

bool TKernelTask::WantsInput(const TTaskEdge& edge) const noexcept {
    if (Scan_) {
        return Scan_->WantsInput(edge);
    }
    return edge.Kind == ETaskEdgeKind::Dependency
        || !edge.Connection->Readable(edge.SrcLane, edge.DstLane);
}

bool TKernelTask::TryNotifyDependency() noexcept {
    return !Scan_ || Scan_->TryNotifyDependency();
}

EFetchResult TKernelTask::FetchInput(TRowSet& input, int64_t& port, TWatermark& watermark) {
    const size_t candidates = Status_ <= KernelPreferInput ? Inputs_.size() : 1;
    for (size_t i = 0; i < candidates; ++i) {
        port = (AskedPort(Status_) + i) % Inputs_.size();
        if (InputEnded_[port]) {
            continue;
        }
        const auto fetch = Inputs_[port].Fetch(input, watermark);
        if (fetch != EFetchResult::NO_DATA) {
            return fetch;
        }
    }
    return EFetchResult::NO_DATA;
}

ETaskResult TKernelTask::Execute() {
    if (Finished_ && !HasPending_) {
        return ETaskResult::FINISHED;
    }
    if (!Output_.CanPush()) {
        return ETaskResult::BLOCKED_OUTPUT;
    }
    // Reads on until there is output: a run per batch costs a trip through the
    // ready queue for each and keeps its producers' buffers longer. A batch of the
    // scan is a run of its own, as the scan task's push was: the task does not
    // hold a worker for the whole scan.
    for (bool scanned = false; !HasPending_ && !Finished_;) {
        // A passed bound goes out alone, after the outputs before it (TPendingWatermark).
        if (Watermark_.Mark) {
            return Watermark_.Push(Output_);
        }
        if (FlushPort_ != KernelNoInput) {
            Flush(FlushPort_, FlushWatermark_);
            continue;
        }
        if (RetryHeld_) {
            RetryHeld();
            continue;
        }
        TRowSet input = {};
        // The input is lent for the call: a kernel that keeps it moves it out, and
        // this release becomes a no-op. A throwing kernel still releases it.
        std::unique_ptr<TRowSet, void (*)(TRowSet*)> lent(nullptr, Release);
        int64_t port = KernelNoInput;
        if (Status_ != KernelHasOutput && Scan_) {
            if (scanned) {
                return ETaskResult::OK;
            }
            port = 0;
            // The scan's watermark covers the batches read so far, which the kernel has taken
            // whole: it asks for the next one.
            if (const auto watermark = Scan_->TakeWatermark()) {
                Flush(port, *watermark);
                continue;
            }
            const auto read = Scan_->ReadWindowed(input);
            if (read == ETaskResult::NEED_DATA) {
                return read;
            }
            if (read == ETaskResult::WAITING) {
                // Windows close while the source waits, as in TSourceTask::Execute.
                const auto watermark = Scan_->TakeWatermark();
                if (!watermark) {
                    return read;
                }
                Flush(port, *watermark);
                continue;
            }
            if (read == ETaskResult::OK) {
                lent.reset(&input);
                scanned = true;
            } else {
                InputEnded_[port] = true;
                Held_[port].reset();
            }
        } else if (Status_ != KernelHasOutput) {
            TWatermark watermark;
            const auto fetch = FetchInput(input, port, watermark);
            if (fetch == EFetchResult::NO_DATA) {
                return ETaskResult::NEED_DATA;
            }
            if (fetch == EFetchResult::WATERMARK) {
                Flush(port, watermark);
                continue;
            }
            if (fetch == EFetchResult::OK) {
                lent.reset(&input);
            } else {
                // The rows before a held bound are in, and it says nothing of the pairs
                // they still make with the other inputs.
                InputEnded_[port] = true;
                Held_[port].reset();
            }
        }
        // A batch ends the idle mark of its port: the bound held goes on as a watermark.
        if (lent && Held_[port]) {
            Held_[port]->Tag = TWatermark::ActiveTag;
        }
        TRowSet output = {};
        {
            TKernelTaskScope kept(Kept_);
            Kept_.Lend(lent.get());
            if (!State_) {
                // Lowering still registers regexes while tasks exist: take the array only now.
                Params_.Regexes = Code_->Runtime ? Code_->Runtime->Regexes.Handles() : nullptr;
                State_ = Code_->Slot->Call<TKernelCreateFn>(0, &Params_);
            }
            try {
                Status_ = Code_->Slot->Call<TKernelExecuteFn>(1, State_, port, lent.get(), &output);
            } catch (...) {
                // A partly built output releases what its record owns, the taken inputs too.
                DestroyKernelOwnedRowSet(&output);
                throw;
            }
        }
        LateWindowRows_.store(static_cast<uint64_t>(Counters_.LateWindowRows), std::memory_order_relaxed);
        lent.reset();
        // Released here unless it has rows to push: also when the status is bad.
        std::unique_ptr<TRowSet, void (*)(TRowSet*)> adopted(nullptr, Release);
        if (output.RowCount > 0 || output.Private) {
            AdoptKernelOwnedRowSet(output);
            adopted.reset(&output);
        }
        if (Status_ == KernelFinished) {
            Finished_ = true;
        } else if (Status_ == KernelError) {
            if (Counters_.Failure != KernelFailureNone) {
                ThrowKernelFailure(Counters_);
            }
            throw std::logic_error("kernel task: the kernel failed with status ERROR");
        } else if (Status_ != KernelHasOutput) {
            const auto asked = AskedPort(Status_);
            if (asked >= static_cast<int64_t>(InputEnded_.size())) {
                throw std::logic_error("kernel task: the kernel asks for input " + std::to_string(asked)
                    + " of " + std::to_string(InputEnded_.size()));
            }
            if (InputEnded_[asked]) {
                throw std::logic_error(
                    "kernel task: the kernel asks for input " + std::to_string(asked) + " after its end");
            }
            RetryHeld_ = std::ranges::any_of(Held_, [](const auto& held) { return held.has_value(); });
        }
        if (output.RowCount > 0) {
            adopted.release();
            Pending_ = output;
            HasPending_ = true;
        }
    }
    if (HasPending_) {
        if (!Output_.Push(std::move(Pending_))) {
            return ETaskResult::BLOCKED_OUTPUT;
        }
        HasPending_ = false;
    }
    if (!Finished_) {
        return ETaskResult::OK;
    }
    Output_.Finish();
    return ETaskResult::FINISHED;
}

uint64_t TKernelTask::LateWindowRows() const {
    return LateWindowRows_.load(std::memory_order_relaxed);
}

void TKernelTask::Flush(int64_t port, TWatermark watermark) {
    TRowSet output = {};
    int64_t answer = KernelFlushHeld;
    {
        TKernelTaskScope kept(Kept_);
        Kept_.Lend(nullptr);
        try {
            answer = Code_->Slot->Call<TKernelFlushFn>(2, State_, port, watermark.Time, &output);
        } catch (...) {
            DestroyKernelOwnedRowSet(&output);
            throw;
        }
    }
    std::unique_ptr<TRowSet, void (*)(TRowSet*)> adopted(nullptr, Release);
    if (output.RowCount > 0 || output.Private) {
        AdoptKernelOwnedRowSet(output);
        adopted.reset(&output);
    }
    FlushPort_ = KernelNoInput;
    Held_[port].reset();
    if (answer == KernelFlushOutput) {
        FlushPort_ = port;
        FlushWatermark_ = watermark;
    } else if (answer == KernelFlushPassed) {
        Watermark_.Mark = watermark;
    } else if (answer == KernelFlushHeld) {
        Held_[port] = watermark;
    } else if (answer != KernelFlushTaken) {
        throw std::logic_error("kernel task: the kernel's flush answered " + std::to_string(answer));
    }
    if (output.RowCount > 0) {
        adopted.release();
        Pending_ = output;
        HasPending_ = true;
    }
}

void TKernelTask::RetryHeld() {
    RetryHeld_ = false;
    for (size_t port = 0; port < Held_.size(); ++port) {
        if (!Held_[port]) {
            continue;
        }
        Flush(static_cast<int64_t>(port), *Held_[port]);
        // What it hands on goes out first; the other ports wait for the next need-input.
        if (HasPending_ || Watermark_.Mark || FlushPort_ != KernelNoInput) {
            return;
        }
    }
}

TSinkTask::TSinkTask(
    std::shared_ptr<const TSinkCode> code,
    std::shared_ptr<void> state,
    TInputPort input)
    : Code_(std::move(code))
    , State_(std::move(state))
    , Input_(input)
{}

TSinkTask::~TSinkTask() {
    if (HasPending_ && !Pending_.IsWatermark()) {
        Release(&Pending_.RowSet);
    }
}

void TSinkTask::BindCode(std::shared_ptr<const TSinkCode> code, std::shared_ptr<void> state) {
    assert(!Code_);
    Code_ = std::move(code);
    State_ = std::move(state);
}

const std::shared_ptr<const TSinkCode>& TSinkTask::Code() const {
    return Code_;
}

const IConnection* TSinkTask::InputConnection() const {
    return Input_.Connection;
}

ETaskResult TSinkTask::Execute() {
    if (Finished_) {
        return ETaskResult::FINISHED;
    }

    TSlot item{};
    if (HasPending_) {
        item = Pending_;
    } else {
        TWatermark watermark;
        const auto fetch = InputFinished_ ? EFetchResult::FINISHED
            : Code_->WriteWatermark ? Input_.Fetch(item.RowSet, watermark)
            : Input_.Fetch(item.RowSet);
        if (fetch == EFetchResult::NO_DATA) {
            return ETaskResult::NEED_DATA;
        }
        if (fetch == EFetchResult::FINISHED) {
            InputFinished_ = true;
            if (Code_->Finish && Code_->Finish(State_.get()) == ETaskResult::WAITING) {
                return ETaskResult::WAITING;
            }
            Finished_ = true;
            return ETaskResult::FINISHED;
        }
        if (fetch == EFetchResult::WATERMARK) {
            item = TSlot{.Watermark = watermark};
        }
    }

    const bool isWatermark = item.IsWatermark();
    const auto result = isWatermark
        ? Code_->WriteWatermark(State_.get(), item.Watermark)
        : Code_->Write(State_.get(), item.RowSet);
    HasPending_ = result == ETaskResult::WAITING;
    if (HasPending_) {
        Pending_ = item;
        return ETaskResult::WAITING;
    }
    if (!isWatermark) {
        Release(&item.RowSet);
    }
    return ETaskResult::OK;
}

TBlockingTask::TBlockingTask(
    std::shared_ptr<const TBlockingCode> code,
    std::shared_ptr<ITaskState> state,
    TInputPort input,
    TOutputPort output)
    : Code_(std::move(code))
    , State_(std::move(state))
    , Input_(input)
    , Output_(output)
{}

TBlockingTask::~TBlockingTask() {
    if (HasOutput_) {
        Release(&CurrentOutput_);
    }
}

ETaskResult TBlockingTask::Execute() {
    if (OutputFinished_) {
        return ETaskResult::FINISHED;
    }

    if (auto result = FlushPendingOutput(HasOutput_, Output_, CurrentOutput_)) {
        return *result;
    }

    auto result = Code_->Process(*State_, Input_, CurrentOutput_);
    if (result == ETaskResult::OK) {
        HasOutput_ = true;
        return ETaskResult::OK;
    }
    if (result == ETaskResult::FINISHED) {
        OutputFinished_ = true;
        Output_.Finish();
    }
    return result;
}

TMergeTask::TMergeTask(
    std::shared_ptr<const TMergeCode> code,
    std::shared_ptr<ITaskState> state,
    std::vector<TInputPort> inputs,
    TOutputPort output)
    : Code_(std::move(code))
    , State_(std::move(state))
    , Inputs_(std::move(inputs))
    , Output_(output)
{}

TMergeTask::~TMergeTask() {
    if (HasOutput_) {
        Release(&CurrentOutput_);
    }
}

ETaskResult TMergeTask::Execute() {
    if (OutputFinished_) {
        return ETaskResult::FINISHED;
    }

    if (auto result = FlushPendingOutput(HasOutput_, Output_, CurrentOutput_)) {
        return *result;
    }

    auto result = Code_->Process(*State_, Inputs_, CurrentOutput_);
    if (result == ETaskResult::OK) {
        HasOutput_ = true;
        return ETaskResult::OK;
    }
    if (result == ETaskResult::FINISHED) {
        OutputFinished_ = true;
        Output_.Finish();
    }
    return result;
}

TFanOutTask::TFanOutTask(
    std::shared_ptr<const TFanOutCode> code,
    std::shared_ptr<ITaskState> state,
    std::vector<TInputPort> inputs,
    std::vector<TOutputPort> outputs)
    : Code_(std::move(code))
    , State_(std::move(state))
    , Inputs_(std::move(inputs))
    , Outputs_(std::move(outputs))
    , OutputFinished_(Outputs_.size(), false)
{}

TFanOutTask::~TFanOutTask() {
    if (HasPending_) {
        Release(&Pending_.RowSet);
    }
}

ETaskResult TFanOutTask::Execute() {
    if (Finished_) {
        return ETaskResult::FINISHED;
    }
    if (!HasPending_) {
        auto result = Code_->Process(*State_, Inputs_, Pending_);
        if (result == ETaskResult::FINISHED) {
            Finished_ = true;
            for (size_t i = 0; i < Outputs_.size(); ++i) {
                if (!OutputFinished_[i]) {
                    OutputFinished_[i] = true;
                    Outputs_[i].Finish();
                }
            }
            return result;
        }
        if (result != ETaskResult::OK) {
            return result;
        }
        if (Pending_.Finish) {
            OutputFinished_[Pending_.Output] = true;
            Outputs_[Pending_.Output].Finish();
            Pending_ = {};
            return ETaskResult::OK;
        }
        HasPending_ = true;
    }
    auto& output = Outputs_[Pending_.Output];
    if (!output.CanPush() || !output.Push(std::move(Pending_.RowSet))) {
        return ETaskResult::BLOCKED_OUTPUT;
    }
    Pending_ = {};
    HasPending_ = false;
    return ETaskResult::OK;
}

bool TFanOutTask::WantsInput(const TTaskEdge& edge) const noexcept {
    if (!Code_->RequiredInput) {
        return true;
    }
    const auto input = Code_->RequiredInput(*State_);
    if (!input) {
        return true;
    }
    const auto& wanted = Inputs_[*input];
    return edge.Connection == wanted.Connection && edge.DstLane == wanted.Lane;
}

struct THashShuffleTask::TPendingOutput {
    size_t Destination = 0;
    // A rowset, or a watermark of the destination's lane.
    TSlot Item;
};

struct THashShuffleTask::TInstrumentationState {
    TOperatorInstrumentation* Counters = nullptr;
    std::unordered_map<const void*, uint64_t> PayloadBytes;
};

// The rowset an output fills; rows are appended while their batch is hot.
struct THashShuffleTask::TOpenOutput {
    std::unique_ptr<TMaterializedShuffleRowSetData> Data;
    size_t Rows = 0;
    size_t Capacity = 0;
    // The bytes of its rows, against the output targets.
    size_t Bytes = 0;
    // The bytes of its buffers, for instrumentation.
    size_t Allocated = 0;
};

// Partition = hash mod Partitions on every node, computed without a division:
// a mask for a power of two, else the round-up method of Granlund and
// Montgomery (doi:10.1145/178243.178249), exact for every 64-bit hash.
struct THashShuffleTask::TRouter {
    explicit TRouter(uint64_t partitions)
        : Partitions(partitions)
    {
        if (!std::has_single_bit(partitions)) {
            const int bits = std::bit_width(partitions - 1);
            const auto numerator = ((static_cast<unsigned __int128>(1) << bits) - partitions) << 64;
            Magic = static_cast<uint64_t>(numerator / partitions) + 1;
            Shift = bits - 1;
        }
    }

    uint64_t PartitionOf(uint64_t hash) const
    {
        const auto high = static_cast<uint64_t>(
            (static_cast<unsigned __int128>(hash) * Magic) >> 64);
        const uint64_t quotient = (high + ((hash - high) >> 1)) >> Shift;
        return hash - quotient * Partitions;
    }

    uint64_t Partitions = 1;
    uint64_t Magic = 0;
    int Shift = 0;
};

THashShuffleTask::THashShuffleTask(
    std::shared_ptr<const THashShuffleCode> code,
    TInputPort input,
    std::vector<TOutputPort> outputs)
    : Code_(std::move(code))
    , Input_(input)
    , Outputs_(std::move(outputs))
{}

THashShuffleTask::~THashShuffleTask() {
    ClearPending();
}

ETaskResult THashShuffleTask::Execute() {
    if (OutputFinished_) {
        return ETaskResult::FINISHED;
    }

    if (PendingIndex_ < Pending_.size()) {
        return PushPending();
    }

    TRowSet rowSet{};
    TWatermark watermark;
    auto fetch = InputFinished_ ? EFetchResult::FINISHED : Input_.Fetch(rowSet, watermark);
    if (fetch == EFetchResult::WATERMARK) {
        // The rows before it go first.
        EmitOpenOutputs();
        QueueWatermark(watermark);
        return PushPending();
    }
    if (fetch == EFetchResult::NO_DATA) {
        if (!Code_->StreamInput) {
            return ETaskResult::NEED_DATA;
        }
        // The OK of PushPending wakes the consumers; NEED_DATA would not.
        EmitOpenOutputs();
        return Pending_.empty() ? ETaskResult::NEED_DATA : PushPending();
    }
    if (fetch == EFetchResult::FINISHED) {
        if (!InputFinished_) {
            InputFinished_ = true;
            EmitOpenOutputs();
        }
        auto result = PushPending();
        if (result != ETaskResult::OK) {
            return result;
        }
        OutputFinished_ = true;
        for (const auto& output : Outputs_) {
            output.Finish();
        }
        return ETaskResult::FINISHED;
    }

    Scatter(rowSet);
    if (rowSet.RefCount) {
        Release(&rowSet);
    }
    return PushPending();
}

void THashShuffleTask::ObserveInstrumentation() {
    if (!ResourceInstrumentation_) {
        return;
    }
    auto& state = *ResourceInstrumentation_;
    std::unordered_set<const void*> owners;
    uint64_t bytes = 0;
    auto retain = [&](const void* owner, const TRowSet& rowSet) {
        if (!owners.insert(owner).second) {
            return;
        }
        auto found = state.PayloadBytes.find(owner);
        if (found == state.PayloadBytes.end()) {
            found = state.PayloadBytes.emplace(owner,
                state.Counters->InputPayloadBytes(rowSet, 0)).first;
        }
        bytes += found->second;
    };
    for (const auto& open : Open_) {
        bytes += open.Allocated;
    }
    for (size_t i = PendingIndex_; i < Pending_.size(); ++i) {
        if (Pending_[i].Item.IsWatermark()) {
            continue;
        }
        const auto& rowSet = Pending_[i].Item.RowSet;
        if (rowSet.Destroy == DestroyHashShuffleRowSet) {
            const auto* view = static_cast<const THashShuffleRowSetData*>(rowSet.Private);
            retain(view->Input.get(), *view->Input);
        } else {
            retain(rowSet.Private, rowSet);
        }
    }
    std::erase_if(state.PayloadBytes, [&](const auto& entry) {
        return !owners.contains(entry.first);
    });
    state.Counters->SetRetainedInputBytes(bytes);
}

bool THashShuffleTask::BatchingEnabled() const {
    return !Code_->InputLayouts.empty() && Code_->TargetOutputBatchRows > 0;
}

template <typename TFn>
void THashShuffleTask::RouteRows(const TRowSet& input, size_t firstRow, std::span<const uint64_t> hashes,
    TFn&& fn)
{
    const auto& routes = Code_->Routes;
    if (!Router_) {
        // The qdbd partitioner builds relay tasks without code, so the
        // constructor does not read it.
        Router_ = std::make_unique<TRouter>(routes.empty() ? Outputs_.size() : routes.size());
    }
    const auto& router = *Router_;
    const size_t outputs = Outputs_.size();
    const uint8_t* selection = input.Selection;
    // Routing and handing over a row in one pass: storing each output first
    // would take a second pass over the rows.
    auto route = [&](auto partitionOf) {
        for (size_t i = 0; i < hashes.size(); ++i) {
            const size_t row = firstRow + i;
            if (selection && selection[row] == 0) {
                continue;
            }
            const uint64_t partition = partitionOf(hashes[i]);
            const size_t output = routes.empty() ? partition : routes[partition];
            // A partition routed nowhere (NoRoute) belongs to another node.
            if (output >= outputs) [[unlikely]] {
                throw std::logic_error("hash shuffle got a row of partition "
                    + std::to_string(partition) + ", which it routes nowhere");
            }
            fn(row, output);
        }
    };
    if (std::has_single_bit(router.Partitions)) {
        const uint64_t mask = router.Partitions - 1;
        route([mask](uint64_t hash) { return hash & mask; });
    } else {
        route([&router](uint64_t hash) { return router.PartitionOf(hash); });
    }
}

std::shared_ptr<uint64_t> THashShuffleTask::ComputeHashes(
    const std::shared_ptr<TRowSet>& input)
{
    if (Code_->UseInputHash && input->Hash) {
        // Share the input owner without copying its already computed hashes.
        return std::shared_ptr<uint64_t>(input, input->Hash);
    }
    // The kernel writes the hashes of selected rows only; the routing skips the others.
    const auto rows = static_cast<size_t>(input->RowCount);
    auto hashes = std::make_shared_for_overwrite<uint64_t[]>(rows);
    if (!Code_->Hash(input.get(), hashes.get())) {
        throw std::runtime_error("hash shuffle hash kernel failed");
    }
    return std::shared_ptr<uint64_t>(hashes, hashes.get());
}

// Called on the first batch: the qdbd partitioner builds relay tasks without
// code, so the constructor does not read it.
void THashShuffleTask::Prepare() {
    Rows_.resize(Outputs_.size());
    Open_.resize(Outputs_.size());
    FixedRowBytes_ = FixedRowBytes(Code_->InputLayouts);
    RowsPerOutput_ = Code_->TargetOutputBatchRows;
    if (Code_->MaxOutputBatchRows > 0) {
        RowsPerOutput_ = std::min(RowsPerOutput_, Code_->MaxOutputBatchRows);
    }
    if (Code_->TargetOutputBatchBytes > 0) {
        RowsPerOutput_ = std::min(RowsPerOutput_, Code_->TargetOutputBatchBytes / FixedRowBytes_);
    }
    RowsPerOutput_ = std::max<size_t>(RowsPerOutput_, 1);
}

void THashShuffleTask::Scatter(TRowSet& rowSet) {
    if (Outputs_.empty() || rowSet.RowCount <= 0) {
        return;
    }
    auto input = std::shared_ptr<TRowSet>(new TRowSet(rowSet), DestroySharedRowSet);
    rowSet = {};
    if (Open_.empty()) {
        Prepare();
    }
    if (BatchingEnabled()) {
        ScatterCopies(input);
    } else {
        ScatterViews(input);
    }
    ObserveInstrumentation();
}

bool THashShuffleTask::ManyToOne() const {
    return Outputs_.size() == 1 && Code_->Routes.empty();
}

void THashShuffleTask::ForwardInput(const std::shared_ptr<TRowSet>& input) {
    auto* data = new THashShuffleRowSetData;
    data->Input = input;
    Pending_.push_back(TPendingOutput{
        .Destination = 0,
        .Item = {.RowSet = TRowSet{
            .ColumnCount = input->ColumnCount,
            .RowCount = input->RowCount,
            .Columns = input->Columns,
            .Selection = input->Selection,
            .Hash = Code_->UseInputHash ? input->Hash : nullptr,
            .Destroy = DestroyHashShuffleRowSet,
            .Private = data,
            .RefCount = 1,
        }},
    });
}

// Appends the selected rows of the input to the rowsets of their outputs and
// releases the input: no output references it.
void THashShuffleTask::ScatterCopies(const std::shared_ptr<TRowSet>& input) {
    const auto& layouts = Code_->InputLayouts;
    if (input->ColumnCount < static_cast<int64_t>(layouts.size())) {
        throw std::logic_error("hash shuffle rowset has fewer columns than schema");
    }
    const auto rows = static_cast<size_t>(input->RowCount);
    if (ManyToOne()) {
        // A dense input that fills an output alone goes on as it is.
        if (!input->Selection && (rows >= RowsPerOutput_ || (Code_->TargetOutputBatchBytes > 0
                && rows * FixedRowBytes_ + StringPayloadBytes(*input, layouts)
                    >= Code_->TargetOutputBatchBytes)))
        {
            EmitOutput(0);
            ForwardInput(input);
            return;
        }
        for (size_t row = 0; row < rows; ++row) {
            if (RowSelected(*input, static_cast<int64_t>(row))) {
                Rows_[0].push_back(static_cast<int32_t>(row));
            }
        }
        GatherRows(*input, Code_->UseInputHash ? input->Hash : nullptr);
        return;
    }

    const uint64_t* hashes = nullptr;
    if (Code_->UseInputHash && input->Hash) {
        hashes = input->Hash;
    } else {
        Hashes_.resize(rows);
        if (!Code_->Hash(input.get(), Hashes_.data())) {
            throw std::runtime_error("hash shuffle hash kernel failed");
        }
        hashes = Hashes_.data();
    }
    const std::span<const uint64_t> hashValues(hashes, rows);
    // Every output reads all columns, and a whole batch does not fit in L2: the
    // outputs gather it portion by portion. A portion with few rows per output
    // takes in the next ones, so that no gather is short.
    const size_t rowBytes = FixedRowBytes_ + sizeof(uint64_t) + StringPayloadBytes(*input, layouts) / rows;
    const auto portion = static_cast<size_t>(PipelineWindowRows(static_cast<double>(rowBytes)));
    const size_t enough = MinRowsPerGather * Outputs_.size();
    size_t routed = 0;
    for (size_t begin = 0; begin < rows; begin += portion) {
        const size_t end = std::min(begin + portion, rows);
        // Lists of the selected rows: a scatter by a per-row array of outputs
        // would go over the dropped rows again for every column.
        RouteRows(*input, begin, hashValues.subspan(begin, end - begin), [&](size_t row, size_t output) {
            Rows_[output].push_back(static_cast<int32_t>(row));
            ++routed;
        });
        if (routed >= enough || end == rows) {
            GatherRows(*input, hashes);
            routed = 0;
        }
    }
}

// Appends the rows of Rows_ to the rowsets of their outputs and clears it.
void THashShuffleTask::GatherRows(const TRowSet& input, const uint64_t* hashes) {
    for (size_t dst = 0; dst < Rows_.size(); ++dst) {
        auto& selected = Rows_[dst];
        if (selected.empty()) {
            continue;
        }
        ReserveOutput(dst, input, selected, hashes != nullptr);
        AppendRows(dst, input, selected, hashes);
        selected.clear();
        const auto& open = Open_[dst];
        if (open.Rows >= RowsPerOutput_ || (Code_->TargetOutputBatchBytes > 0
                && open.Bytes >= Code_->TargetOutputBatchBytes))
        {
            EmitOutput(dst);
        }
    }
}

// Makes room for more rows in the rowset of an output. Its rows either all have
// hashes or none does.
void THashShuffleTask::ReserveOutput(size_t dst, const TRowSet& input,
    std::span<const int32_t> rows, bool hashed)
{
    auto& open = Open_[dst];
    if (open.Data && (open.Rows + rows.size() > open.Capacity || static_cast<bool>(open.Data->Hashes) != hashed)) {
        EmitOutput(dst);
    }
    if (open.Data) {
        return;
    }
    const auto& layouts = Code_->InputLayouts;
    open.Data = std::make_unique<TMaterializedShuffleRowSetData>();
    auto& data = *open.Data;
    data.Gathered.resize(layouts.size());
    data.Columns.resize(layouts.size());
    size_t bytes = rows.size() * FixedRowBytes_;
    for (size_t colIdx = 0; colIdx < layouts.size(); ++colIdx) {
        if (layouts[colIdx].IsString()) {
            data.Gathered[colIdx].PayloadCapacity = StringBytes(input.Columns[colIdx], rows);
            bytes += data.Gathered[colIdx].PayloadCapacity;
        }
    }
    // Room at once for the rows that come until the row or the byte target, if they
    // are like the first ones: growing in steps would copy the rows each time, and
    // more room would stay unused, also in a consumer that keeps the rowset.
    size_t more = RowsPerOutput_ - std::min(RowsPerOutput_, rows.size());
    if (const size_t target = Code_->TargetOutputBatchBytes; target > 0) {
        more = bytes < target ? std::min(more, target * rows.size() / bytes) : 0;
    }
    open.Capacity = rows.size() + more;
    for (size_t colIdx = 0; colIdx < layouts.size(); ++colIdx) {
        const auto& layout = layouts[colIdx];
        auto& column = data.Gathered[colIdx];
        if (layout.IsString()) {
            column.Offsets = std::make_unique_for_overwrite<int64_t[]>(open.Capacity + 1);
            column.Offsets[0] = 0;
            // 1/16 more, as the next strings may be longer.
            column.PayloadCapacity += column.PayloadCapacity * more / rows.size() * 17 / 16;
            column.Data = std::make_unique_for_overwrite<char[]>(column.PayloadCapacity);
            open.Allocated += (open.Capacity + 1) * sizeof(int64_t) + column.PayloadCapacity;
        } else if (layout.Bitmap) {
            column.Data = std::make_unique<char[]>((open.Capacity + 7) / 8);
            open.Allocated += (open.Capacity + 7) / 8;
        } else {
            const size_t bytes = open.Capacity * static_cast<size_t>(layout.Width);
            column.Data = std::make_unique_for_overwrite<char[]>(bytes);
            open.Allocated += bytes;
        }
    }
    if (hashed) {
        data.Hashes = std::make_unique_for_overwrite<uint64_t[]>(open.Capacity);
        open.Allocated += open.Capacity * sizeof(uint64_t);
    }
}

void THashShuffleTask::AppendRows(size_t dst, const TRowSet& input,
    std::span<const int32_t> rows, const uint64_t* hashes)
{
    const auto& layouts = Code_->InputLayouts;
    auto& open = Open_[dst];
    auto& data = *open.Data;
    const size_t first = open.Rows;
    for (size_t colIdx = 0; colIdx < layouts.size(); ++colIdx) {
        const auto& layout = layouts[colIdx];
        const TColumn& col = input.Columns[colIdx];
        auto& out = data.Gathered[colIdx];
        const size_t width = layout.IsString() || layout.Bitmap ? 0 : static_cast<size_t>(layout.Width);
        if (layout.IsString()) {
            int64_t* offsets = out.Offsets.get() + first;
            if (col.OffsetWidth == 8) {
                GatherStringOffsets<int64_t>(col, rows, offsets);
            } else {
                GatherStringOffsets<int32_t>(col, rows, offsets);
            }
            const auto used = static_cast<size_t>(offsets[0]);
            const auto bytes = static_cast<size_t>(offsets[rows.size()]);
            const size_t capacity = out.PayloadCapacity;
            ReservePayload(out, used, bytes);
            open.Allocated += out.PayloadCapacity - capacity;
            open.Bytes += bytes - used;
            for (size_t i = 0; i < rows.size(); ++i) {
                const int64_t length = offsets[i + 1] - offsets[i];
                if (length > 0) {
                    std::memcpy(out.Data.get() + offsets[i],
                        col.Data + OffsetAt(col, rows[i]), static_cast<size_t>(length));
                }
            }
        } else if (layout.Bitmap) {
            for (size_t i = 0; i < rows.size(); ++i) {
                if (SourceValid(col, rows[i]) && BoolAt(col, rows[i])) {
                    const size_t bit = first + i;
                    out.Data[bit / 8] |= char(uint8_t(1) << (bit % 8));
                }
            }
        } else {
            GatherValues(out.Data.get() + first * width, col.Data, rows, width);
        }
        if (!col.Mask) {
            continue;
        }
        if (!out.Mask) {
            const size_t maskBytes = (open.Capacity + 7) / 8;
            out.Mask = std::make_unique_for_overwrite<uint8_t[]>(maskBytes);
            std::memset(out.Mask.get(), 0xff, maskBytes);
            open.Allocated += maskBytes;
        }
        for (size_t i = 0; i < rows.size(); ++i) {
            if (!SourceValid(col, rows[i])) {
                ClearBit(out.Mask.get(), first + i);
                out.AnyNull = true;
                // Zero the value under a null, as before, so the output bytes
                // do not depend on what the input holds there.
                if (width > 0) {
                    std::memset(out.Data.get() + (first + i) * width, 0, width);
                }
            }
        }
    }
    if (hashes) {
        GatherValues<sizeof(uint64_t)>(reinterpret_cast<char*>(data.Hashes.get() + first),
            reinterpret_cast<const char*>(hashes), rows);
    }
    open.Rows += rows.size();
    open.Bytes += rows.size() * FixedRowBytes_;
}

void THashShuffleTask::EmitOutput(size_t dst, bool shrink) {
    auto& open = Open_[dst];
    if (!open.Data) {
        return;
    }
    const auto& layouts = Code_->InputLayouts;
    auto* data = open.Data.release();
    const size_t rows = open.Rows;
    if (shrink && rows < open.Capacity) {
        ShrinkOutput(*data, layouts, rows);
    }
    for (size_t colIdx = 0; colIdx < layouts.size(); ++colIdx) {
        auto& column = data->Gathered[colIdx];
        data->Columns[colIdx] = TColumn{
            .Data = column.Data.get(),
            .Mask = column.AnyNull ? column.Mask.get() : nullptr,
            .Offsets = column.Offsets.get(),
            .OffsetWidth = static_cast<uint8_t>(layouts[colIdx].IsString() ? 8 : 0),
        };
    }
    Pending_.push_back(TPendingOutput{
        .Destination = dst,
        .Item = {.RowSet = TRowSet{
            .ColumnCount = static_cast<int64_t>(data->Columns.size()),
            .RowCount = static_cast<int64_t>(open.Rows),
            .Columns = data->Columns.data(),
            .Selection = nullptr,
            .Hash = data->Hashes.get(),
            .Destroy = DestroyMaterializedShuffleRowSet,
            .Private = data,
            .RefCount = 1,
        }},
    });
    open = {};
}

// A tail would keep the slack of its buffers in a consumer that retains its input.
void THashShuffleTask::EmitOpenOutputs() {
    for (size_t dst = 0; dst < Open_.size(); ++dst) {
        EmitOutput(dst, /*shrink=*/true);
    }
}

// Several outputs may share a lane, as the partitions a qdbd sink sends to one node.
void THashShuffleTask::QueueWatermark(TWatermark watermark) {
    for (size_t dst = 0; dst < Outputs_.size(); ++dst) {
        const bool shared = std::any_of(Outputs_.begin(), Outputs_.begin() + dst, [&](const auto& output) {
            return output.Connection == Outputs_[dst].Connection && output.Lane == Outputs_[dst].Lane;
        });
        if (!shared) {
            Pending_.push_back(TPendingOutput{.Destination = dst, .Item = {.Watermark = watermark}});
        }
    }
}

void THashShuffleTask::ScatterViews(const std::shared_ptr<TRowSet>& input) {
    const size_t outputs = Outputs_.size();

    // Many-to-one shuffle: every row routes to output 0, so skip hashing and
    // forward the whole rowset (keeping its existing selection) unchanged. A
    // table still hashes, to reject the partitions it routes nowhere.
    if (ManyToOne()) {
        ClearPending();
        ObserveInstrumentation();
        ForwardInput(input);
        return;
    }

    auto hashes = ComputeHashes(input);
    const std::span<const uint64_t> hashValues(hashes.get(), input->RowCount);
    std::vector<std::vector<uint8_t>> selections(outputs);
    std::vector<size_t> counts(outputs, 0);
    RouteRows(*input, 0, hashValues, [&](size_t row, size_t output) {
        auto& selection = selections[output];
        if (selection.empty()) {
            selection.assign(input->RowCount, uint8_t{0});
        }
        selection[row] = 0xff;
        ++counts[output];
    });

    ClearPending();
    ObserveInstrumentation();

    Pending_.reserve(outputs);
    for (size_t dst = 0; dst < outputs; ++dst) {
        if (counts[dst] == 0) {
            continue;
        }
        auto* data = new THashShuffleRowSetData;
        data->Input = input;
        data->Selection = std::move(selections[dst]);
        data->Hashes = hashes;
        Pending_.push_back(TPendingOutput{
            .Destination = dst,
            .Item = {.RowSet = TRowSet{
                .ColumnCount = input->ColumnCount,
                .RowCount = input->RowCount,
                .Columns = input->Columns,
                .Selection = data->Selection.data(),
                .Hash = data->Hashes.get(),
                .Destroy = DestroyHashShuffleRowSet,
                .Private = data,
                .RefCount = 1,
            }},
        });
    }
}

ETaskResult THashShuffleTask::PushPending() {
    while (PendingIndex_ < Pending_.size()) {
        auto& pending = Pending_[PendingIndex_];
        const auto& output = Outputs_[pending.Destination];
        const bool pushed = pending.Item.IsWatermark()
            ? output.PushWatermark(pending.Item.Watermark)
            : output.CanPush() && output.Push(std::move(pending.Item.RowSet));
        if (!pushed) {
            return ETaskResult::BLOCKED_OUTPUT;
        }
        ++PendingIndex_;
        ObserveInstrumentation();
    }
    ClearPending();
    ObserveInstrumentation();
    return ETaskResult::OK;
}

void THashShuffleTask::ClearPending() {
    for (size_t i = PendingIndex_; i < Pending_.size(); ++i) {
        auto& item = Pending_[i].Item;
        if (!item.IsWatermark() && item.RowSet.RefCount) {
            Release(&item.RowSet);
        }
    }
    Pending_.clear();
    PendingIndex_ = 0;
}

void TSourceTask::ConfigureInstrumentation(TTaskInstrumentationSetup& setup) {
    setup.Output(Output_);
}

void TRuntimeFilterTask::ConfigureInstrumentation(TTaskInstrumentationSetup& setup) {
    setup.Input(Input_);
    setup.Output(Output_);
}

void TRuntimeFilterBuildTask::ConfigureInstrumentation(TTaskInstrumentationSetup& setup) {
    setup.Input(Input_);
    setup.Output(Output_);
}

void TUnaryTask::ConfigureInstrumentation(TTaskInstrumentationSetup& setup) {
    setup.Input(Input_);
    setup.Output(Output_);
}

void TKernelTask::ConfigureInstrumentation(TTaskInstrumentationSetup& setup) {
    for (auto& input : Inputs_) {
        setup.Input(input);
    }
    setup.Output(Output_);
    if (Scan_) {
        // The scan is the first of the node's fused stages.
        setup.Counters().FirstKernelStep = 1;
    }
}

void TSinkTask::ConfigureInstrumentation(TTaskInstrumentationSetup& setup) {
    setup.Input(Input_);
}

void TBlockingTask::ConfigureInstrumentation(TTaskInstrumentationSetup& setup) {
    setup.Input(Input_);
    setup.Output(Output_);
    State_->ConfigureInstrumentation(&setup.Counters());
}

void TFanOutTask::ConfigureInstrumentation(TTaskInstrumentationSetup& setup) {
    for (auto& input : Inputs_) {
        setup.Input(input);
    }
    for (auto& output : Outputs_) {
        setup.Output(output);
    }
    State_->ConfigureInstrumentation(&setup.Counters());
}

void TMergeTask::ConfigureInstrumentation(TTaskInstrumentationSetup& setup) {
    setup.Output(Output_);
    State_->ConfigureInstrumentation(&setup.Counters());
    for (auto& input : Inputs_) {
        setup.Input(input);
    }
}

void THashShuffleTask::ConfigureInstrumentation(TTaskInstrumentationSetup& setup) {
    setup.Input(Input_);
    for (auto& output : Outputs_) {
        setup.Output(output);
    }
    ResourceInstrumentation_ = std::make_unique<TInstrumentationState>();
    ResourceInstrumentation_->Counters = &setup.Counters();
}

bool TSourceTask::RebindPort(const TPortRebind& rebind) {
    return rebind.Apply(Output_);
}

bool TRuntimeFilterTask::RebindPort(const TPortRebind& rebind) {
    return rebind.Apply(Input_) || rebind.Apply(Output_);
}

bool TRuntimeFilterBuildTask::RebindPort(const TPortRebind& rebind) {
    return rebind.Apply(Input_) || rebind.Apply(Output_);
}

bool TUnaryTask::RebindPort(const TPortRebind& rebind) {
    return rebind.Apply(Input_) || rebind.Apply(Output_);
}

bool TKernelTask::RebindPort(const TPortRebind& rebind) {
    return std::ranges::any_of(Inputs_, [&](auto& input) { return rebind.Apply(input); })
        || rebind.Apply(Output_);
}

bool TSinkTask::RebindPort(const TPortRebind& rebind) {
    return rebind.Apply(Input_);
}

bool TBlockingTask::RebindPort(const TPortRebind& rebind) {
    return rebind.Apply(Input_) || rebind.Apply(Output_);
}

bool TFanOutTask::RebindPort(const TPortRebind& rebind) {
    return std::ranges::any_of(Inputs_, [&](auto& input) { return rebind.Apply(input); })
        || std::ranges::any_of(Outputs_, [&](auto& output) { return rebind.Apply(output); });
}

bool TMergeTask::RebindPort(const TPortRebind& rebind) {
    return std::ranges::any_of(Inputs_, [&](auto& input) { return rebind.Apply(input); })
        || rebind.Apply(Output_);
}

bool THashShuffleTask::RebindPort(const TPortRebind& rebind) {
    return rebind.Apply(Input_)
        || std::ranges::any_of(Outputs_, [&](auto& output) { return rebind.Apply(output); });
}

} // namespace NScheduler
} // namespace NQdb
