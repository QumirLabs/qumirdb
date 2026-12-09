#include <qdb/exec/row_join_exec.h>

#include <qdb/exec/kernel_rowset.h>

#include <stdexcept>
#include <utility>

namespace NQdb {

namespace {

// Rows per materialized output batch. Larger than the symmetric join's 1024:
// every batch is one hop through the downstream queue.
constexpr int64_t RowJoinOutputBatchRows = 16384;

constexpr int64_t RowJoinOp(ERowJoinKernelOp op) {
    return static_cast<int64_t>(op);
}

} // namespace

TRowJoinProcessor::TRowJoinProcessor(
    TRowJoinKernels kernels,
    EJoinBuildSide buildSide,
    size_t probeHoldBytes)
    : Kernels_(std::move(kernels))
    , BuildSide_(buildSide)
    , ProbeHoldBytes_(probeHoldBytes)
{
    if (BuildSide_ == EJoinBuildSide::Auto) {
        throw std::runtime_error("row join requires a fixed build side");
    }
}

TRowJoinProcessor::~TRowJoinProcessor() {
    if (HasProbed_) {
        Release(&Probed_);
    }
    for (auto& batch : BuildBatches_) {
        Release(&batch);
    }
    for (auto& held : PendingProbe_) {
        Release(&held.Batch);
    }
}

bool TRowJoinProcessor::CanHoldProbe() const {
    return HeldProbeBytes_ < ProbeHoldBytes_;
}

uint64_t TRowJoinProcessor::ProbeBatchBytes(const TRowSet& batch) const {
    // The same measure as the retained_input counters: all rows, no selection.
    TRowSetInstrumentation measure{
        .Kernel = Kernels_.ProbeMeasureSlot, .Widths = Kernels_.ProbeMeasureWidths};
    auto allRows = batch;
    allRows.Selection = nullptr;
    measure.Add(allRows);
    return measure.Bytes;
}

void TRowJoinProcessor::SetInstrumentation(TOperatorInstrumentation* instrumentation) {
    Instrumentation_ = instrumentation;
}

void TRowJoinProcessor::ObserveInstrumentation() {
    if (Instrumentation_ && BuildDone_) {
        const auto side = BuildSide_ == EJoinBuildSide::Left ? 0 : 1;
        Instrumentation_->ObserveBuildTable(
            side,
            static_cast<uint64_t>(Table_.Keys),
            static_cast<uint64_t>(Table_.Capacity),
            static_cast<uint64_t>(Table_.Capacity) * sizeof(uint64_t)
                + static_cast<uint64_t>(Arena_.Rows + NullKeyArena_.Rows)
                    * static_cast<uint64_t>(Arena_.RowBytes));
    }
}

void TRowJoinProcessor::EnsureInit() {
    if (Initialized_) {
        return;
    }
    Initialized_ = true;
    TRowSet none{};
    if (!Dispatch(ERowJoinKernelOp::Init, &none)
        || (Kernels_.KeepsNullKeyRows
            && !Dispatch(ERowJoinKernelOp::Init, &none, NullKeyArena_)))
    {
        throw std::runtime_error("row join initialization failed");
    }
}

bool TRowJoinProcessor::Dispatch(ERowJoinKernelOp op, TRowSet* batch) {
    return Dispatch(op, batch, Arena_);
}

bool TRowJoinProcessor::Dispatch(ERowJoinKernelOp op, TRowSet* batch, TArenaState& arena) {
    return Kernels_.Dispatch(&arena, &Table_, &Scratch_, &PairBuffer_, batch, RowJoinOp(op));
}

bool TRowJoinProcessor::EmitProbedMatches(TRowSet& rowSet) {
    if (!HasProbed_) {
        return false;
    }
    // One output batch per call, so the consumer reads it while it is cache-warm:
    // materializing all matches of a multi-million-row lane-to-lane batch at once
    // cost TPC-DS q78 SF100 2-5% (M5 Pro).
    TRowSet out{};
    const int64_t produced = Kernels_.Materialize(
        &PairBuffer_, &Probed_, ProbedCursor_, RowJoinOutputBatchRows, &out);
    if (produced <= 0) {
        throw std::runtime_error("row join materialize failed");
    }
    AdoptKernelOwnedRowSet(out);
    ProbedCursor_ += produced;
    if (ProbedCursor_ >= PairBuffer_.Count) {
        PairBuffer_.Count = 0;
        UnretainProbe(Probed_);
        Release(&Probed_);
        Probed_ = {};
        HasProbed_ = false;
    }
    rowSet = out;
    return true;
}

bool TRowJoinProcessor::PullBuildBatch(const TFetch& build) {
    TRowSet batch{};
    const auto fetch = build(batch);
    if (fetch == EJoinFetchResult::NO_DATA) {
        return false;
    }
    if (fetch == EJoinFetchResult::FINISHED) {
        TRowSet none{};
        if (!Dispatch(ERowJoinKernelOp::Build, &none)) {
            throw std::runtime_error("row join table build failed");
        }
        BuildDone_ = true;
        ObserveInstrumentation();
        return true;
    }
    if (!Dispatch(ERowJoinKernelOp::Append, &batch)
        || (Kernels_.KeepsNullKeyRows
            && !Dispatch(ERowJoinKernelOp::AppendNullKeys, &batch, NullKeyArena_)))
    {
        Release(&batch);
        throw std::runtime_error("row join append failed");
    }
    if (Kernels_.RetainsBuildBatches) {
        if (Instrumentation_) {
            Instrumentation_->RetainInput(batch, BuildSide_ == EJoinBuildSide::Left ? 0 : 1);
        }
        BuildBatches_.push_back(batch);
    } else {
        Release(&batch);
    }
    return true;
}

bool TRowJoinProcessor::PullProbeBatch(const TFetch& probe) {
    TRowSet batch{};
    const auto fetch = probe(batch);
    if (fetch == EJoinFetchResult::NO_DATA) {
        return false;
    }
    if (fetch == EJoinFetchResult::FINISHED) {
        ProbeDone_ = true;
        return true;
    }
    if (!BuildDone_) {
        if (Instrumentation_) {
            Instrumentation_->RetainInput(batch, BuildSide_ == EJoinBuildSide::Left ? 1 : 0);
        }
        const auto bytes = ProbeBatchBytes(batch);
        HeldProbeBytes_ += bytes;
        PendingProbe_.push_back({batch, bytes});
        return true;
    }
    ProbeBatch(batch);
    return true;
}

void TRowJoinProcessor::ProbeBatch(TRowSet& batch) {
    if (!Dispatch(ERowJoinKernelOp::Probe, &batch)) {
        Release(&batch);
        throw std::runtime_error("row join probe failed");
    }
    if (PairBuffer_.Count == 0) {
        Release(&batch);
        return;
    }
    // The pairs refer to this batch: it lives until they are materialized.
    if (Instrumentation_) {
        Instrumentation_->RetainInput(batch, BuildSide_ == EJoinBuildSide::Left ? 1 : 0);
    }
    Probed_ = batch;
    ProbedCursor_ = 0;
    HasProbed_ = true;
}

void TRowJoinProcessor::UnretainProbe(const TRowSet& batch) {
    if (Instrumentation_) {
        const size_t input = BuildSide_ == EJoinBuildSide::Left ? 1 : 0;
        Instrumentation_->SetRetainedInputBytes(
            Instrumentation_->RetainedInputBytes
            - Instrumentation_->InputPayloadBytes(batch, input));
    }
}

// The output of a SEMI/ANTI join is known only once the probe side has ended.
// It is materialized from the pair buffer one batch per call, as the build
// rows stay in the arena until its allocation domain is released.
EJoinProcessorResult TRowJoinProcessor::Finish(TRowSet& output) {
    if (!Kernels_.EmitsByMark) {
        return EJoinProcessorResult::FINISHED;
    }
    TRowSet none{};
    if (!MarksEmitted_) {
        if (!Dispatch(ERowJoinKernelOp::EmitByMark, &none)
            || (Kernels_.KeepsNullKeyRows
                && !Dispatch(ERowJoinKernelOp::EmitByMark, &none, NullKeyArena_)))
        {
            throw std::runtime_error("row join emit by mark failed");
        }
        MarksEmitted_ = true;
    }
    if (EmitCursor_ >= PairBuffer_.Count) {
        return EJoinProcessorResult::FINISHED;
    }
    TRowSet out{};
    const int64_t produced = Kernels_.Materialize(
        &PairBuffer_, &none, EmitCursor_, RowJoinOutputBatchRows, &out);
    if (produced <= 0) {
        throw std::runtime_error("row join materialize failed");
    }
    AdoptKernelOwnedRowSet(out);
    EmitCursor_ += produced;
    output = out;
    return EJoinProcessorResult::OK;
}

EJoinProcessorResult TRowJoinProcessor::Process(
    const TFetch& left,
    const TFetch& right,
    TRowSet& output)
{
    TKernelHeapScope scope(StandaloneHeap_);
    EnsureInit();
    if (EmitProbedMatches(output)) {
        return EJoinProcessorResult::OK;
    }
    const TFetch& build = BuildSide_ == EJoinBuildSide::Left ? left : right;
    const TFetch& probe = BuildSide_ == EJoinBuildSide::Left ? right : left;
    if (!BuildDone_) {
        // A probe batch is taken only when the build side has none ready, so
        // the probe side never delays the build, and only below the budget.
        if (!PullBuildBatch(build) && !ProbeDone_ && CanHoldProbe()) {
            PullProbeBatch(probe);
        }
        if (!BuildDone_) {
            return EJoinProcessorResult::NEED_DATA;
        }
    }
    while (!PendingProbe_.empty()) {
        TRowSet batch = PendingProbe_.front().Batch;
        HeldProbeBytes_ -= PendingProbe_.front().Bytes;
        PendingProbe_.pop_front();
        UnretainProbe(batch);
        ProbeBatch(batch);
        if (EmitProbedMatches(output)) {
            return EJoinProcessorResult::OK;
        }
    }
    if (ProbeDone_) {
        return Finish(output);
    }
    if (!PullProbeBatch(probe)) {
        return EJoinProcessorResult::NEED_DATA;
    }
    if (EmitProbedMatches(output)) {
        return EJoinProcessorResult::OK;
    }
    return ProbeDone_ ? Finish(output) : EJoinProcessorResult::NEED_DATA;
}

EJoinBuildSide TRowJoinProcessor::RequiredInputSide() const {
    if (!BuildDone_) {
        return ProbeDone_ || !CanHoldProbe() ? BuildSide_ : EJoinBuildSide::Auto;
    }
    return BuildSide_ == EJoinBuildSide::Left ? EJoinBuildSide::Right : EJoinBuildSide::Left;
}

} // namespace NQdb
