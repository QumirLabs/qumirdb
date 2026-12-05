#include <qdb/scheduler/tasks/runtime_adapter.h>

#include <qdb/scheduler/graph.h>
#include <qdb/scheduler/instrumentation/task.h>

#include <algorithm>
#include <bit>
#include <cassert>
#include <cstring>
#include <limits>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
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

struct THashShuffleRowSetData {
    std::shared_ptr<TRowSet> Input;
    std::vector<uint8_t> Selection;
    std::shared_ptr<uint64_t> Hashes; // nullptr if not computed for this batch
};

struct TShuffleColumnData {
    std::unique_ptr<char[]> Data;
    std::unique_ptr<int64_t[]> Offsets;
    std::unique_ptr<uint8_t[]> Mask;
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
// width was a libc call per value: 27% of TPC-H q3 cycles on x86.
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

size_t EstimateShuffleRowBytes(std::span<const TValueLayout> layouts) {
    size_t total = 0;
    for (const auto& layout : layouts) {
        if (layout.IsString()) {
            total += sizeof(int64_t) + 32;
        } else if (layout.Bitmap) {
            total += 1;
        } else {
            total += static_cast<size_t>(layout.Width);
        }
    }
    return std::max<size_t>(total, 1);
}

void AddPayloadBytes(size_t& total, size_t count, size_t width = 1) {
    const size_t limit = std::numeric_limits<size_t>::max();
    if (width != 0 && count > (limit - total) / width) {
        total = limit;
    } else {
        total += count * width;
    }
}

// A sparse view retains the full visible input, not just its selected rows.
// Count each destination's reference conservatively: shared input storage may
// be charged more than once, and opaque source ancestors are not visible here.
size_t ReferencedInputBytes(
    const TRowSet& input,
    std::span<const TValueLayout> layouts,
    const std::shared_ptr<uint64_t>& hashes)
{
    const size_t rows = static_cast<size_t>(input.RowCount);
    size_t bytes = 0;
    for (size_t index = 0; index < layouts.size(); ++index) {
        const auto& column = input.Columns[index];
        const auto& layout = layouts[index];
        if (layout.IsString()) {
            AddPayloadBytes(bytes, rows + 1, column.OffsetWidth);
            AddPayloadBytes(bytes, static_cast<size_t>(
                OffsetAt(column, input.RowCount) - OffsetAt(column, 0)));
        } else if (layout.Bitmap) {
            AddPayloadBytes(bytes, (rows + column.DataBitOffset % 8 + 7) / 8);
        } else {
            AddPayloadBytes(bytes, rows, static_cast<size_t>(layout.Width));
        }
        if (column.Mask) {
            AddPayloadBytes(bytes, (rows + column.MaskBitOffset % 8 + 7) / 8);
        }
    }
    if (input.Selection) {
        AddPayloadBytes(bytes, rows);
    }
    if (input.Hash) {
        AddPayloadBytes(bytes, rows, sizeof(uint64_t));
    }
    if (hashes && hashes.get() != input.Hash) {
        AddPayloadBytes(bytes, rows, sizeof(uint64_t));
    }
    return bytes;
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

TSourceCode::TSourceCode(TNext next)
    : Next(std::move(next))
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

TBinaryBlockingCode::TBinaryBlockingCode(TProcess process)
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

TSourceTask::TSourceTask(
    std::shared_ptr<const TSourceCode> code,
    std::shared_ptr<void> state,
    TOutputPort output)
    : Code_(std::move(code))
    , State_(std::move(state))
    , Output_(output)
{}

void TSourceTask::BindCode(std::shared_ptr<const TSourceCode> code, std::shared_ptr<void> state) {
    assert(!Code_);
    Code_ = std::move(code);
    State_ = std::move(state);
}

const std::shared_ptr<const TSourceCode>& TSourceTask::Code() const {
    return Code_;
}

ETaskResult TSourceTask::Execute() {
    if (Finished_) {
        return ETaskResult::FINISHED;
    }
    if (!Output_.CanPush()) {
        return ETaskResult::BLOCKED_OUTPUT;
    }

    TRowSet rowSet{};
    auto next = Code_->Next(State_.get(), rowSet);
    if (next == ETaskResult::WAITING) {
        return ETaskResult::WAITING;
    }
    if (next == ETaskResult::FINISHED) {
        Finished_ = true;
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

struct TRuntimeFilterRowSetData {
    TRowSet Input;
    std::vector<uint8_t> Selection;
    std::vector<uint64_t> Hashes;
};

void DestroyRuntimeFilterRowSet(TRowSet* rowSet) {
    auto* data = static_cast<TRuntimeFilterRowSetData*>(rowSet->Private);
    Release(&data->Input);
    delete data;
}

} // namespace

TRuntimeFilterTask::TRuntimeFilterTask(
    std::shared_ptr<const TRuntimeFilterCode> code,
    TInputPort input,
    TOutputPort output)
    : Code_(std::move(code))
    , Input_(input)
    , Output_(output)
{}

TRuntimeFilterTask::~TRuntimeFilterTask() {
    if (HasInput_) {
        Release(&CurrentInput_);
    }
}

void TRuntimeFilterTask::BindCode(std::shared_ptr<const TRuntimeFilterCode> code)
{
    assert(!Code_);
    Code_ = std::move(code);
}

const IRuntimeFilterProbe* TRuntimeFilterTask::Filter() const {
    return Code_ ? Code_->Probe.get() : nullptr;
}

bool TRuntimeFilterTask::WantsInput(const TTaskEdge& edge) const noexcept {
    switch (Code_->AuxInput->Poll()) {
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

bool TRuntimeFilterTask::TryNotifyDependency() noexcept {
    const auto status = Code_->AuxInput->Poll();
    if (status != EAuxInputStatus::Ready
        && status != EAuxInputStatus::Failed) {
        return false;
    }
    bool expected = false;
    return DependencyNotified_.compare_exchange_strong(expected, true,
        std::memory_order_acq_rel);
}

ETaskResult TRuntimeFilterTask::Execute() {
    if (OutputFinished_) {
        return ETaskResult::FINISHED;
    }
    switch (Code_->AuxInput->Poll()) {
        case EAuxInputStatus::Ready: break;
        case EAuxInputStatus::NeedProducer:
        case EAuxInputStatus::Waiting: return ETaskResult::NEED_DATA;
        case EAuxInputStatus::Failed:
            throw std::runtime_error(
                "auxiliary producers finished without publishing input");
    }

    if (!HasInput_ && !InputFinished_) {
        auto fetch = Input_.Fetch(CurrentInput_);
        if (fetch == EFetchResult::OK) {
            HasInput_ = true;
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
        if (!Code_->Probe || !Code_->Hash) {
            throw std::runtime_error("runtime filter consumer is not bound");
        }
        if (!ProbeState_) {
            ProbeState_ = Code_->Probe->CreateProbeState();
        }
        const size_t rows = static_cast<size_t>(CurrentInput_.RowCount);
        const std::span<const uint8_t> selection = CurrentInput_.Selection
            ? std::span<const uint8_t>(CurrentInput_.Selection, rows)
            : std::span<const uint8_t>{};
        const size_t selected = selection.empty() ? rows : static_cast<size_t>(
            std::count_if(selection.begin(), selection.end(),
                [](uint8_t value) { return value != 0; }));
        if (Code_->Probe->BeginBatch(*ProbeState_, selected)) {
            auto data = std::make_unique<TRuntimeFilterRowSetData>();
            data->Hashes.resize(rows);
            if (!Code_->Hash(&CurrentInput_, data->Hashes.data())) {
                throw std::runtime_error("runtime filter hash kernel failed");
            }
            data->Selection.resize(rows);
            const size_t kept = Code_->Probe->MayContainBatch(
                data->Hashes, data->Selection, *ProbeState_, selection);
            if (!kept) {
                Release(&CurrentInput_);
                CurrentInput_ = {};
                HasInput_ = false;
                return ETaskResult::OK;
            }
            data->Input = CurrentInput_;
            CurrentInput_.Selection = data->Selection.data();
            CurrentInput_.Hash = data->Hashes.data();
            CurrentInput_.Destroy = DestroyRuntimeFilterRowSet;
            CurrentInput_.Private = data.release();
            CurrentInput_.RefCount = 1;
        } else {
            // A previous filter may have hashed a different key.
            CurrentInput_.Hash = nullptr;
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

    if (!HasInput_ && !InputFinished_) {
        auto fetch = Input_.Fetch(CurrentInput_);
        if (fetch == EFetchResult::OK) {
            HasInput_ = true;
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

TSinkTask::TSinkTask(
    std::shared_ptr<const TSinkCode> code,
    std::shared_ptr<void> state,
    TInputPort input)
    : Code_(std::move(code))
    , State_(std::move(state))
    , Input_(input)
{}

TSinkTask::~TSinkTask() {
    if (HasPending_) {
        Release(&Pending_);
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

    if (HasPending_) {
        if (Code_->Write(State_.get(), Pending_) == ETaskResult::WAITING) {
            return ETaskResult::WAITING;
        }
        HasPending_ = false;
        Release(&Pending_);
        return ETaskResult::OK;
    }

    TRowSet rowSet{};
    auto fetch = InputFinished_ ? EFetchResult::FINISHED : Input_.Fetch(rowSet);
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

    if (Code_->Write(State_.get(), rowSet) == ETaskResult::WAITING) {
        Pending_ = rowSet;
        HasPending_ = true;
        return ETaskResult::WAITING;
    }
    Release(&rowSet);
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

TBinaryBlockingTask::TBinaryBlockingTask(
    std::shared_ptr<const TBinaryBlockingCode> code,
    std::shared_ptr<ITaskState> state,
    TInputPort left,
    TInputPort right,
    TOutputPort output)
    : Code_(std::move(code))
    , State_(std::move(state))
    , Left_(left)
    , Right_(right)
    , Output_(output)
{}

TBinaryBlockingTask::~TBinaryBlockingTask() {
    if (HasOutput_) {
        Release(&CurrentOutput_);
    }
}

ETaskResult TBinaryBlockingTask::Execute() {
    if (OutputFinished_) {
        return ETaskResult::FINISHED;
    }

    if (auto result = FlushPendingOutput(HasOutput_, Output_, CurrentOutput_)) {
        return *result;
    }

    auto result = Code_->Process(*State_, Left_, Right_, CurrentOutput_);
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

bool TBinaryBlockingTask::WantsInput(const TTaskEdge& edge) const noexcept {
    if (!Code_->RequiredSide) {
        return true;
    }
    const auto side = Code_->RequiredSide(*State_);
    if (side == ERequiredSide::Both) {
        return true;
    }
    const TInputPort& wanted = side == ERequiredSide::Left ? Left_ : Right_;
    return edge.Connection == wanted.Connection && edge.DstLane == wanted.Lane;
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
    TRowSet RowSet = {};
};

struct THashShuffleTask::TBufferedBatch {
    std::shared_ptr<TRowSet> Input;
    std::vector<int32_t> Rows;
    std::shared_ptr<uint64_t> Hashes; // nullptr if not computed for this batch
};

struct THashShuffleTask::TInstrumentationState {
    TOperatorInstrumentation* Counters = nullptr;
    std::unordered_map<const void*, uint64_t> PayloadBytes;
};

struct THashShuffleTask::TDestinationBuffer {
    std::vector<TBufferedBatch> Batches;
    size_t RowCount = 0;
    size_t ByteCount = 0;
    size_t ReferencedInputBytes = 0;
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
    // The output of each selected row of the current batch.
    std::vector<uint16_t> Outputs;
    // The selected rows of each output.
    std::vector<uint32_t> Counts;
};

THashShuffleTask::THashShuffleTask(
    std::shared_ptr<const THashShuffleCode> code,
    TInputPort input,
    std::vector<TOutputPort> outputs)
    : Code_(std::move(code))
    , Input_(input)
    , Outputs_(std::move(outputs))
{
    if (Outputs_.size() > std::numeric_limits<uint16_t>::max()) {
        throw std::runtime_error("hash shuffle has more than 65535 outputs");
    }
}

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
    auto fetch = InputFinished_ ? EFetchResult::FINISHED : Input_.Fetch(rowSet);
    if (fetch == EFetchResult::NO_DATA) {
        return ETaskResult::NEED_DATA;
    }
    if (fetch == EFetchResult::FINISHED) {
        if (!InputFinished_) {
            InputFinished_ = true;
            if (Code_->ProducedFilter) {
                // All input keys have been collected. Publish before waiting
                // for buffered output, which cannot change this contribution.
                auto builder = FilterBuilder_
                    ? std::move(*FilterBuilder_)
                    : Code_->ProducedFilter->MakeBuilder();
                Code_->ProducedFilter->FinishProducer(std::move(builder).TakePartial());
                FilterBuilder_.reset();
            }
            FlushAllBuffers();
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
    for (const auto& buffer : Buffers_) {
        for (const auto& batch : buffer->Batches) {
            retain(batch.Input.get(), *batch.Input);
        }
    }
    for (size_t i = PendingIndex_; i < Pending_.size(); ++i) {
        const auto& rowSet = Pending_[i].RowSet;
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

void THashShuffleTask::RouteRows(const TRowSet& input, std::span<const uint64_t> hashes) {
    auto& router = *Router_;
    const auto& routes = Code_->Routes;
    const size_t outputs = Outputs_.size();
    router.Outputs.resize(hashes.size());
    router.Counts.assign(outputs, 0);
    uint16_t* outputOf = router.Outputs.data();
    uint32_t* counts = router.Counts.data();
    const uint8_t* selection = input.Selection;

    auto route = [&](auto partitionOf) {
        for (size_t row = 0; row < hashes.size(); ++row) {
            if (selection && selection[row] == 0) {
                continue;
            }
            const uint64_t partition = partitionOf(hashes[row]);
            const size_t output = routes.empty() ? partition : routes[partition];
            // A partition routed nowhere (NoRoute) belongs to another node.
            if (output >= outputs) [[unlikely]] {
                throw std::runtime_error("hash shuffle got a row of partition "
                    + std::to_string(partition) + ", which it routes nowhere");
            }
            outputOf[row] = static_cast<uint16_t>(output);
            ++counts[output];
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
    // The kernel writes the hashes of selected rows only; zero the others.
    const auto rows = static_cast<size_t>(input->RowCount);
    auto hashes = input->Selection
        ? std::make_shared<uint64_t[]>(rows)
        : std::make_shared_for_overwrite<uint64_t[]>(rows);
    if (!Code_->Hash(input.get(), hashes.get())) {
        throw std::runtime_error("hash shuffle hash kernel failed");
    }
    return std::shared_ptr<uint64_t>(hashes, hashes.get());
}

void THashShuffleTask::AccumulateFilter(
    const TRowSet& rowSet, std::span<const uint64_t> hashes)
{
    if (!Code_->ProducedFilter) {
        return;
    }
    if (!FilterBuilder_) {
        FilterBuilder_.emplace(Code_->ProducedFilter->MakeBuilder());
    }
    FilterBuilder_->Add(hashes, rowSet.Selection
        ? std::span<const uint8_t>(rowSet.Selection, hashes.size())
        : std::span<const uint8_t>{});
}

void THashShuffleTask::EnsureBuffers(size_t outputs) {
    if (Buffers_.size() == outputs) {
        return;
    }
    Buffers_.clear();
    Buffers_.reserve(outputs);
    for (size_t i = 0; i < outputs; ++i) {
        Buffers_.push_back(std::make_unique<TDestinationBuffer>());
    }
}

void THashShuffleTask::Scatter(TRowSet& rowSet) {
    if (Outputs_.empty() || rowSet.RowCount <= 0) {
        return;
    }
    auto input = std::shared_ptr<TRowSet>(new TRowSet(rowSet), DestroySharedRowSet);
    rowSet = {};
    if (!Router_) {
        // The constructor does not read the code.
        const auto& routes = Code_->Routes;
        Router_ = std::make_unique<TRouter>(routes.empty() ? Outputs_.size() : routes.size());
    }
    if (BatchingEnabled()) {
        ScatterBuffered(input);
    } else {
        ScatterViews(input);
    }
    ObserveInstrumentation();
}

void THashShuffleTask::ScatterBuffered(const std::shared_ptr<TRowSet>& input) {
    const size_t outputs = Outputs_.size();
    EnsureBuffers(outputs);

    const auto& layouts = Code_->InputLayouts;
    if (input->ColumnCount < static_cast<int64_t>(layouts.size())) {
        throw std::runtime_error("hash shuffle rowset has fewer columns than schema");
    }

    std::vector<std::vector<int32_t>> rows(outputs);
    std::vector<size_t> bytes(outputs, 0);

    const size_t estimatedRowBytes = EstimateShuffleRowBytes(layouts);

    if (outputs == 1 && Code_->Routes.empty() && !Code_->ProducedFilter) {
        rows[0].reserve(input->RowCount);
        for (int64_t row = 0; row < input->RowCount; ++row) {
            if (!RowSelected(*input, row)) {
                continue;
            }
            rows[0].push_back(static_cast<int32_t>(row));
        }
        bytes[0] = rows[0].size() * estimatedRowBytes;
        const auto hashes = Code_->UseInputHash && input->Hash
            ? std::shared_ptr<uint64_t>(input, input->Hash) : nullptr;
        const size_t inputBytes = ReferencedInputBytes(*input, layouts, hashes);
        AddBufferedRows(0, input, std::move(rows[0]), bytes[0], hashes, inputBytes);
        return;
    }

    auto hashes = ComputeHashes(input);
    const std::span<const uint64_t> hashValues(hashes.get(), input->RowCount);
    AccumulateFilter(*input, hashValues);
    RouteRows(*input, hashValues);

    const auto& router = *Router_;
    for (size_t dst = 0; dst < outputs; ++dst) {
        rows[dst].reserve(router.Counts[dst]);
    }
    for (int64_t row = 0; row < input->RowCount; ++row) {
        if (!RowSelected(*input, row)) {
            continue;
        }
        rows[router.Outputs[row]].push_back(static_cast<int32_t>(row));
    }

    const size_t inputBytes = ReferencedInputBytes(*input, layouts, hashes);
    for (size_t dst = 0; dst < outputs; ++dst) {
        bytes[dst] = rows[dst].size() * estimatedRowBytes;
        AddBufferedRows(dst, input, std::move(rows[dst]), bytes[dst], hashes, inputBytes);
    }
}

void THashShuffleTask::ScatterViews(const std::shared_ptr<TRowSet>& input) {
    const size_t outputs = Outputs_.size();

    // Many-to-one shuffle: every row routes to output 0, so skip hashing and
    // forward the whole rowset (keeping its existing selection) unchanged. A
    // table still hashes, to reject the partitions it routes nowhere.
    if (outputs == 1 && Code_->Routes.empty() && !Code_->ProducedFilter) {
        ClearPending();
        ObserveInstrumentation();
        auto* data = new THashShuffleRowSetData;
        data->Input = input;
        Pending_.push_back(TPendingOutput{
            .Destination = 0,
            .RowSet = TRowSet{
                .Columns = input->Columns,
                .ColumnCount = input->ColumnCount,
                .RowCount = input->RowCount,
                .Selection = input->Selection,
                .Hash = Code_->UseInputHash ? input->Hash : nullptr,
                .Destroy = DestroyHashShuffleRowSet,
                .Private = data,
                .RefCount = 1,
            },
        });
        return;
    }

    auto hashes = ComputeHashes(input);
    const std::span<const uint64_t> hashValues(hashes.get(), input->RowCount);
    AccumulateFilter(*input, hashValues);
    RouteRows(*input, hashValues);

    const auto& router = *Router_;
    const auto& counts = router.Counts;
    std::vector<std::vector<uint8_t>> selections(outputs);
    for (size_t dst = 0; dst < outputs; ++dst) {
        if (counts[dst] != 0) {
            selections[dst].assign(input->RowCount, uint8_t{0});
        }
    }
    for (int64_t row = 0; row < input->RowCount; ++row) {
        if (!RowSelected(*input, row)) {
            continue;
        }
        selections[router.Outputs[row]][row] = 0xff;
    }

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
            .RowSet = TRowSet{
                .Columns = input->Columns,
                .ColumnCount = input->ColumnCount,
                .RowCount = input->RowCount,
                .Selection = data->Selection.data(),
                .Hash = data->Hashes.get(),
                .Destroy = DestroyHashShuffleRowSet,
                .Private = data,
                .RefCount = 1,
            },
        });
    }
}

void THashShuffleTask::AddBufferedRows(
    size_t dst,
    const std::shared_ptr<TRowSet>& input,
    std::vector<int32_t>&& rows,
    size_t bytes,
    const std::shared_ptr<uint64_t>& hashes,
    size_t inputBytes)
{
    if (rows.empty()) {
        return;
    }
    auto& buffer = *Buffers_[dst];
    buffer.RowCount += rows.size();
    buffer.ByteCount += bytes;
    AddPayloadBytes(buffer.ReferencedInputBytes, inputBytes);
    buffer.Batches.push_back(TBufferedBatch{
        .Input = input,
        .Rows = std::move(rows),
        .Hashes = hashes,
    });
    ObserveInstrumentation();

    const size_t targetRows = Code_->TargetOutputBatchRows;
    const size_t maxRows = Code_->MaxOutputBatchRows;
    const size_t targetBytes = Code_->TargetOutputBatchBytes;
    const bool releaseInputs = targetBytes > 0
        && buffer.ReferencedInputBytes >= targetBytes;
    if ((targetRows > 0 && buffer.RowCount >= targetRows) ||
        (maxRows > 0 && buffer.RowCount >= maxRows) ||
        (targetBytes > 0 && buffer.ByteCount >= targetBytes) || releaseInputs) {
        FlushBuffer(dst, releaseInputs);
    }
}

void THashShuffleTask::FlushBuffer(size_t dst, bool releaseInputs) {
    auto& buffer = *Buffers_[dst];
    if (buffer.RowCount == 0) {
        return;
    }

    // Forwarding a sparse view at the retention limit would move the large
    // owner into a downstream blocking operator instead of releasing it.
    if (buffer.Batches.size() == 1 && (!releaseInputs
            || buffer.Batches[0].Rows.size()
                == static_cast<size_t>(buffer.Batches[0].Input->RowCount))) {
        auto& batch = buffer.Batches[0];
        auto* data = new THashShuffleRowSetData;
        data->Input = batch.Input;
        data->Selection.assign(batch.Input->RowCount, uint8_t{0});
        for (int32_t row : batch.Rows) {
            data->Selection[row] = 0xff;
        }
        data->Hashes = batch.Hashes;
        Pending_.push_back(TPendingOutput{
            .Destination = dst,
            .RowSet = TRowSet{
                .Columns = batch.Input->Columns,
                .ColumnCount = batch.Input->ColumnCount,
                .RowCount = batch.Input->RowCount,
                .Selection = data->Selection.data(),
                .Hash = data->Hashes.get(),
                .Destroy = DestroyHashShuffleRowSet,
                .Private = data,
                .RefCount = 1,
            },
        });
        buffer.Batches.clear();
        buffer.RowCount = 0;
        buffer.ByteCount = 0;
        buffer.ReferencedInputBytes = 0;
        ObserveInstrumentation();
        return;
    }

    const auto& layouts = Code_->InputLayouts;
    const size_t rowCount = buffer.RowCount;
    auto* data = new TMaterializedShuffleRowSetData;
    data->Gathered.resize(layouts.size());
    data->Columns.resize(layouts.size());
    if (std::all_of(buffer.Batches.begin(), buffer.Batches.end(),
            [](const auto& batch) { return static_cast<bool>(batch.Hashes); })) {
        data->Hashes = std::make_unique_for_overwrite<uint64_t[]>(rowCount);
        auto* hashes = reinterpret_cast<char*>(data->Hashes.get());
        for (const auto& batch : buffer.Batches) {
            hashes = GatherValues<sizeof(uint64_t)>(hashes,
                reinterpret_cast<const char*>(batch.Hashes.get()), batch.Rows);
        }
    }

    for (size_t colIdx = 0; colIdx < layouts.size(); ++colIdx) {
        const auto& layout = layouts[colIdx];
        const size_t width = static_cast<size_t>(layout.Width);
        auto& out = data->Gathered[colIdx];
        const bool nullable = std::any_of(buffer.Batches.begin(), buffer.Batches.end(),
            [colIdx](const auto& batch) { return batch.Input->Columns[colIdx].Mask != nullptr; });
        if (nullable) {
            out.Mask = std::make_unique_for_overwrite<uint8_t[]>((rowCount + 7) / 8);
            std::memset(out.Mask.get(), 0xff, (rowCount + 7) / 8);
        }
        bool anyNull = false;

        // Clears the validity of each null row of a batch, whose first row is
        // `outRow` in the output, and calls onNull with its output row.
        auto markNulls = [&](const TColumn& col, std::span<const int32_t> rows,
            size_t outRow, auto onNull)
        {
            if (!col.Mask) {
                return;
            }
            for (size_t i = 0; i < rows.size(); ++i) {
                if (!SourceValid(col, rows[i])) {
                    ClearBit(out.Mask.get(), outRow + i);
                    anyNull = true;
                    onNull(outRow + i);
                }
            }
        };
        auto noValue = [](size_t) {};

        TColumn& column = data->Columns[colIdx];
        size_t outRow = 0;
        if (layout.IsString()) {
            out.Offsets = std::make_unique_for_overwrite<int64_t[]>(rowCount + 1);
            int64_t* offsets = out.Offsets.get();
            offsets[0] = 0;
            for (const auto& batch : buffer.Batches) {
                const TColumn& col = batch.Input->Columns[colIdx];
                if (col.OffsetWidth == 8) {
                    GatherStringOffsets<int64_t>(col, batch.Rows, offsets + outRow);
                } else {
                    GatherStringOffsets<int32_t>(col, batch.Rows, offsets + outRow);
                }
                markNulls(col, batch.Rows, outRow, noValue);
                outRow += batch.Rows.size();
            }
            out.Data = std::make_unique_for_overwrite<char[]>(static_cast<size_t>(offsets[rowCount]));
            outRow = 0;
            for (const auto& batch : buffer.Batches) {
                const TColumn& col = batch.Input->Columns[colIdx];
                for (const int32_t row : batch.Rows) {
                    const int64_t len = offsets[outRow + 1] - offsets[outRow];
                    if (len > 0) {
                        std::memcpy(out.Data.get() + offsets[outRow],
                            col.Data + OffsetAt(col, row), static_cast<size_t>(len));
                    }
                    ++outRow;
                }
            }
            column = TColumn{
                .Data = out.Data.get(),
                .Offsets = offsets,
                .OffsetWidth = 8,
            };
        } else if (layout.Bitmap) {
            const size_t bytes = (rowCount + 7) / 8;
            out.Data = std::make_unique<char[]>(bytes);
            for (const auto& batch : buffer.Batches) {
                const TColumn& col = batch.Input->Columns[colIdx];
                markNulls(col, batch.Rows, outRow, noValue);
                for (const int32_t row : batch.Rows) {
                    if (SourceValid(col, row) && BoolAt(col, row)) {
                        out.Data[outRow / 8] |= char(uint8_t(1) << (outRow % 8));
                    }
                    ++outRow;
                }
            }
            column = TColumn{.Data = out.Data.get()};
        } else {
            out.Data = std::make_unique_for_overwrite<char[]>(rowCount * width);
            char* values = out.Data.get();
            for (const auto& batch : buffer.Batches) {
                const TColumn& col = batch.Input->Columns[colIdx];
                GatherValues(values + outRow * width, col.Data, batch.Rows, width);
                // Zero the value under a null, as before, so the output bytes
                // do not depend on what the input holds there.
                markNulls(col, batch.Rows, outRow, [values, width](size_t nullRow) {
                    std::memset(values + nullRow * width, 0, width);
                });
                outRow += batch.Rows.size();
            }
            column = TColumn{.Data = values};
        }
        column.Mask = anyNull ? out.Mask.get() : nullptr;
    }

    Pending_.push_back(TPendingOutput{
        .Destination = dst,
        .RowSet = TRowSet{
            .Columns = data->Columns.data(),
            .ColumnCount = static_cast<int64_t>(data->Columns.size()),
            .RowCount = static_cast<int64_t>(buffer.RowCount),
            .Selection = nullptr,
            .Hash = data->Hashes.get(),
            .Destroy = DestroyMaterializedShuffleRowSet,
            .Private = data,
            .RefCount = 1,
        },
    });

    buffer.Batches.clear();
    buffer.RowCount = 0;
    buffer.ByteCount = 0;
    buffer.ReferencedInputBytes = 0;
    ObserveInstrumentation();
}

void THashShuffleTask::FlushAllBuffers() {
    for (size_t dst = 0; dst < Buffers_.size(); ++dst) {
        FlushBuffer(dst);
    }
}

ETaskResult THashShuffleTask::PushPending() {
    while (PendingIndex_ < Pending_.size()) {
        auto& pending = Pending_[PendingIndex_];
        const auto& output = Outputs_[pending.Destination];
        if (!output.CanPush() || !output.Push(std::move(pending.RowSet))) {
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
        if (Pending_[i].RowSet.RefCount) {
            Release(&Pending_[i].RowSet);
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

void TUnaryTask::ConfigureInstrumentation(TTaskInstrumentationSetup& setup) {
    setup.Input(Input_);
    setup.Output(Output_);
}

void TSinkTask::ConfigureInstrumentation(TTaskInstrumentationSetup& setup) {
    setup.Input(Input_);
}

void TBlockingTask::ConfigureInstrumentation(TTaskInstrumentationSetup& setup) {
    setup.Input(Input_);
    setup.Output(Output_);
    State_->ConfigureInstrumentation(&setup.Counters());
}

void TBinaryBlockingTask::ConfigureInstrumentation(TTaskInstrumentationSetup& setup) {
    setup.Input(Left_);
    setup.Input(Right_);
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

bool TUnaryTask::RebindPort(const TPortRebind& rebind) {
    return rebind.Apply(Input_) || rebind.Apply(Output_);
}

bool TSinkTask::RebindPort(const TPortRebind& rebind) {
    return rebind.Apply(Input_);
}

bool TBlockingTask::RebindPort(const TPortRebind& rebind) {
    return rebind.Apply(Input_) || rebind.Apply(Output_);
}

bool TBinaryBlockingTask::RebindPort(const TPortRebind& rebind) {
    return rebind.Apply(Left_) || rebind.Apply(Right_) || rebind.Apply(Output_);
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
