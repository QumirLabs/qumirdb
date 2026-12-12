#pragma once

#include <qdb/io/io.h>
#include <qdb/exec/instrumentation/operator.h>
#include <qdb/exec/plan_data.h>
#include <qdb/kernel/compiler.h>
#include <qdb/kernel/execution_context.h>

#include <qumir/parser/type.h>

#include <cstdint>
#include <functional>
#include <memory>
#include <vector>

namespace NQdb {

// Packed row identifier: (batchIdx << 32) | rowIdx. A packed id of -1 marks an
// absent row (NULL padding on the opposite side of an OUTER join); the join
// kernel emits and decodes that sentinel itself during materialization.
using TRowId = int64_t;

inline TRowId MakeRowId(int32_t batchIdx, int32_t rowIdx) {
    return (static_cast<int64_t>(batchIdx) << 32)
        | static_cast<int64_t>(static_cast<uint32_t>(rowIdx));
}

inline int32_t BatchIndex(TRowId id) {
    return static_cast<int32_t>(id >> 32);
}

inline int32_t RowIndex(TRowId id) {
    return static_cast<int32_t>(static_cast<uint32_t>(id & 0xffffffffu));
}

// Holds all input batches of one join side so their rows can be materialized
// later (on match) by RowId. Reuses the TRowSet Retain/Release refcount from
// io.h.
//
// Ownership: PushBatch TAKES ownership of one reference (move semantics, like
// TProjectedRowSetData in project_exec.cpp). The caller transfers the batch and
// must not use or Release it afterwards; the store Releases every batch on
// destruction. Note RefCount lives inside the TRowSet struct, so there is
// exactly one canonical copy - the one held here.
class TRowStore {
public:
    TRowStore() = default;
    TRowStore(const TRowStore&) = delete;
    TRowStore& operator=(const TRowStore&) = delete;

    ~TRowStore() {
        for (auto& batch : Batches_) {
            Release(&batch);
        }
    }

    // Returns the batch index used to build RowIds for rows of this batch.
    void SetInstrumentation(TOperatorInstrumentation* instrumentation, size_t input) {
        Instrumentation_ = instrumentation;
        Input_ = input;
    }

    int32_t PushBatch(TRowSet batch) {
        if (Instrumentation_) {
            Instrumentation_->RetainInput(batch, Input_);
        }
        Batches_.push_back(batch);
        return static_cast<int32_t>(Batches_.size() - 1);
    }

    int32_t BatchCount() const { return static_cast<int32_t>(Batches_.size()); }

    // Contiguous base of the batch array, indexable by batch index. Passed to
    // the join kernels so the injected jt_residual_filter can read columns of
    // already-stored rows by decoding packed row IDs. The pointer may be
    // invalidated by a later PushBatch (vector growth) - re-read it each call.
    const TRowSet* Data() const { return Batches_.data(); }

    const TRowSet& Batch(int32_t batchIdx) const { return Batches_[batchIdx]; }

    const TColumn& Column(int32_t batchIdx, int32_t colIdx) const {
        return Batches_[batchIdx].Columns[colIdx];
    }

    const TColumn& Column(TRowId id, int32_t colIdx) const {
        return Batches_[BatchIndex(id)].Columns[colIdx];
    }

private:
    std::vector<TRowSet> Batches_;
    TOperatorInstrumentation* Instrumentation_ = nullptr;
    size_t Input_ = 0;
};

// Default target rows per output batch (drain granularity).
inline constexpr int64_t JoinOutputBatchRows = 1024;

// Build the hash table on the side with fewer estimated rows and stream the
// other when it is at least this many times larger. Hash-table cost is roughly
// per build row, so rows (not bytes) is the right metric. Auto keeps the
// adaptive symmetric build-up. An inner or SEMI/ANTI join on the row join
// table builds its smaller side at any ratio (ChooseJoinBuildSide).
inline constexpr double JoinAsymmetryRatio = 10.0;

enum class EJoinFetchResult {
    OK = 0,
    NO_DATA = 1,
    FINISHED = 2,
};

enum class EJoinProcessorResult {
    OK = 0,
    NEED_DATA = 1,
    FINISHED = 2,
};

// Fetch-driven nested-loop join for joins without equi-keys: buffers one input
// and streams the other through xj_dispatch. The right input is buffered, except
// for an inner join with `streamRight`. An inner residual is a downstream filter;
// other types evaluate it in the kernel. RIGHT / FULL need the whole left input.
class TCrossJoinProcessor {
public:
    using TFetch = std::function<EJoinFetchResult(TRowSet&)>;

    explicit TCrossJoinProcessor(
        TCrossJoinKernels kernels,
        EJoinType joinType = EJoinType::Inner,
        bool streamRight = false);
    void SetInstrumentation(TOperatorInstrumentation* instrumentation);
    TCrossJoinProcessor(const TCrossJoinProcessor&) = delete;
    TCrossJoinProcessor& operator=(const TCrossJoinProcessor&) = delete;

    EJoinProcessorResult Process(
        const TFetch& left,
        const TFetch& right,
        TRowSet& output);

private:
    struct TPairBufferState {
        int64_t Count = 0;
        int64_t Capacity = 0;
        int64_t* Data = nullptr;
    };
    static_assert(sizeof(TPairBufferState) == TKernelCompiler::PairBufferSize);

    bool DrainMaterialized(TRowSet& rowSet);
    bool KeepsUnmatchedLeft() const;
    bool KeepsUnmatchedRight() const;
    bool Dispatch(int32_t streamedBatch, ECrossJoinKernelOp op);

private:
    TKernelHeap StandaloneHeap_;
    TCrossJoinKernels Kernels_;
    EJoinType JoinType_ = EJoinType::Inner;
    TRowStore LeftRows_;
    TRowStore RightRows_;
    TRowStore& StreamedRows_;
    TRowStore& BufferedRows_;
    const bool StreamRight_;
    // One match flag per buffered right row, in store order (RIGHT / FULL).
    std::vector<uint8_t> RightMatched_;
    TPairBufferState PairBuffer_;
    int64_t MaterializeCursor_ = 0;
    bool BufferedDrained_ = false;
    bool StreamDone_ = false;
    int64_t BufferedTotalRows_ = 0;
};

} // namespace NQdb
