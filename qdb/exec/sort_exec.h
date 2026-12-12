#pragma once

#include <qdb/exec/join_exec.h>
#include <qdb/exec/plan_data.h>
#include <qdb/kernel/compiler.h>
#include <qdb/plan/ops/sort.h>

#include <cstdint>
#include <vector>

namespace NQdb {

// The window kernel's sort run.
struct TSortRadixKernel {
    bool Enabled = false;
    TKernelCompiler::TSortRadixCompositeDispatch Dispatch;
};

// K-way merge of already-sorted runs (one per input lane). Reuses the sort key
// comparator and gather path; runs arrive as sorted batches and are ordered
// among themselves. Buffering merge: batches are held in a row store and merged
// into one sorted row-id sequence, then gathered out in batches.
class TMergeProcessor {
public:
    TMergeProcessor(
        std::vector<TValueLayout> outputLayouts,
        std::vector<TSortKey> keys,
        std::vector<TSortColumnRef> keyColumns,
        size_t runCount,
        int64_t batchRows = JoinOutputBatchRows);

    void Add(TRowSet& rowSet, size_t run);
    void SetInstrumentation(TOperatorInstrumentation* instrumentation) {
        Store_.SetInstrumentation(instrumentation, 0);
    }

    void Finish();
    bool Next(TRowSet& rowSet);

private:
    std::vector<TValueLayout> OutputLayouts_;
    std::vector<TSortKey> Keys_;
    std::vector<TSortColumnRef> KeyColumns_;
    int64_t BatchRows_ = JoinOutputBatchRows;

    bool Materialized_ = false;
    TRowStore Store_;
    std::vector<std::vector<TRowId>> Runs_;
    std::vector<TRowId> Merged_;
    size_t Cursor_ = 0;
};

class TLimitProcessor {
public:
    TLimitProcessor(int64_t limit, int64_t offset);

    bool Finished() const;
    bool Process(TRowSet& input, TRowSet& rowSet);

private:
    int64_t Limit_ = 0;
    int64_t Offset_ = 0;
    int64_t Skipped_ = 0;
    int64_t Emitted_ = 0;
};

} // namespace NQdb
