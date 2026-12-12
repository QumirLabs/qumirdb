#pragma once

#include <qdb/io/io.h>
#include <qdb/exec/instrumentation/operator.h>
#include <qdb/exec/plan_data.h>
#include <qdb/kernel/compiler.h>

#include <cstdint>
#include <vector>

namespace NQdb {

// Packed row identifier: (batchIdx << 32) | rowIdx.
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

// Holds all input batches of a merge so their rows can be materialized later by
// RowId. Reuses the TRowSet Retain/Release refcount from io.h.
//
// Ownership: PushBatch TAKES ownership of one reference (move semantics, like
// a kernel output that takes its input). The caller transfers the batch and must
// not use or Release it afterwards; the store Releases every batch on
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

} // namespace NQdb
