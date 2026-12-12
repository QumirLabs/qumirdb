#include <qdb/exec/join_exec.h>

#include <qdb/exec/kernel_rowset.h>

#include <stdexcept>
#include <utility>

namespace NQdb {

namespace {

constexpr int64_t CrossJoinOp(ECrossJoinKernelOp op) {
    return static_cast<int64_t>(op);
}

} // namespace

void TCrossJoinProcessor::SetInstrumentation(TOperatorInstrumentation* instrumentation) {
    LeftRows_.SetInstrumentation(instrumentation, 0);
    RightRows_.SetInstrumentation(instrumentation, 1);
}

TCrossJoinProcessor::TCrossJoinProcessor(
    TCrossJoinKernels kernels,
    EJoinType joinType,
    bool streamRight)
    : Kernels_(std::move(kernels))
    , JoinType_(joinType)
    , StreamedRows_(streamRight ? RightRows_ : LeftRows_)
    , BufferedRows_(streamRight ? LeftRows_ : RightRows_)
    , StreamRight_(streamRight)
{
    // The nested-loop kernel has no marker emission.
    if (JoinType_ == EJoinType::LeftMark) {
        throw std::logic_error("left_mark join is not supported by the nested-loop join processor");
    }
}

// Left rows without a match still produce output: NULL padding or ANTI rows.
bool TCrossJoinProcessor::KeepsUnmatchedLeft() const {
    return JoinType_ == EJoinType::Left || JoinType_ == EJoinType::Full
        || JoinType_ == EJoinType::LeftAnti;
}

bool TCrossJoinProcessor::KeepsUnmatchedRight() const {
    return JoinType_ == EJoinType::Right || JoinType_ == EJoinType::Full;
}

bool TCrossJoinProcessor::Dispatch(int32_t streamedBatch, ECrossJoinKernelOp op) {
    return Kernels_.Dispatch(
        const_cast<TRowSet*>(StreamedRows_.Data()),
        streamedBatch,
        const_cast<TRowSet*>(BufferedRows_.Data()),
        BufferedRows_.BatchCount(),
        RightMatched_.data(),
        &PairBuffer_,
        CrossJoinOp(op));
}

bool TCrossJoinProcessor::DrainMaterialized(TRowSet& rowSet) {
    if (MaterializeCursor_ >= PairBuffer_.Count) {
        return false;
    }
    auto* leftStore = const_cast<TRowSet*>(LeftRows_.Data());
    auto* rightStore = const_cast<TRowSet*>(RightRows_.Data());
    TRowSet out{};
    const int64_t produced = Kernels_.Materialize(
        &PairBuffer_, leftStore, rightStore, leftStore, rightStore,
        MaterializeCursor_, JoinOutputBatchRows, &out);
    if (produced <= 0) {
        throw std::runtime_error("cross join materialize failed");
    }
    AdoptKernelOwnedRowSet(out);
    MaterializeCursor_ += produced;
    if (MaterializeCursor_ >= PairBuffer_.Count) {
        PairBuffer_.Count = 0;
        MaterializeCursor_ = 0;
    }
    rowSet = out;
    return true;
}

EJoinProcessorResult TCrossJoinProcessor::Process(
    const TFetch& left,
    const TFetch& right,
    TRowSet& output)
{
    TKernelHeapScope scope(StandaloneHeap_);
    if (DrainMaterialized(output)) {
        return EJoinProcessorResult::OK;
    }

    const auto& fetchBuffered = StreamRight_ ? left : right;
    const auto& fetchStreamed = StreamRight_ ? right : left;

    // Phase 1: fully buffer the (broadcast) side.
    if (!BufferedDrained_) {
        for (;;) {
            TRowSet batch{};
            auto fetch = fetchBuffered(batch);
            if (fetch == EJoinFetchResult::NO_DATA) {
                return EJoinProcessorResult::NEED_DATA;
            }
            if (fetch == EJoinFetchResult::FINISHED) {
                BufferedDrained_ = true;
                if (KeepsUnmatchedRight()) {
                    RightMatched_.assign(BufferedTotalRows_, 0);
                }
                break;
            }
            BufferedTotalRows_ += batch.RowCount;
            BufferedRows_.PushBatch(batch);
        }
    }

    // Phase 2: stream the other side, comparing each selected row with every
    // selected buffered row.
    const auto emit = StreamRight_
        ? ECrossJoinKernelOp::EmitStreamedRight
        : ECrossJoinKernelOp::Emit;
    for (;;) {
        if (DrainMaterialized(output)) {
            return EJoinProcessorResult::OK;
        }
        if (StreamDone_) {
            return EJoinProcessorResult::FINISHED;
        }
        TRowSet batch{};
        auto fetch = fetchStreamed(batch);
        if (fetch == EJoinFetchResult::NO_DATA) {
            return EJoinProcessorResult::NEED_DATA;
        }
        if (fetch == EJoinFetchResult::FINISHED) {
            StreamDone_ = true;
            if (KeepsUnmatchedRight() &&
                !Dispatch(0, ECrossJoinKernelOp::EmitUnmatchedRight)) {
                throw std::runtime_error("cross join unmatched-right emission failed");
            }
            continue;
        }
        if (BufferedTotalRows_ == 0 && !KeepsUnmatchedLeft()) {
            Release(&batch);
            continue;
        }
        const int32_t batchIdx = StreamedRows_.PushBatch(batch);
        if (!Dispatch(batchIdx, emit)) {
            throw std::runtime_error("cross join kernel update failed");
        }
        if (DrainMaterialized(output)) {
            return EJoinProcessorResult::OK;
        }
    }
}

} // namespace NQdb
