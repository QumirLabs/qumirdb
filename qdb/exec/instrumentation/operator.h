#pragma once

#include <qdb/io/io_fwd.h>
#include <qdb/io/rowset_ops.h>
#include <qdb/kernel/generated_fwd.h>

#include <qumir/parser/type.h>

#include <cstdint>
#include <memory>
#include <span>
#include <string_view>
#include <vector>

namespace NQdb {

// Logical payload of selected, non-NULL values; metadata and allocator
// overhead are excluded. Width -1 denotes variable-length string data.
std::vector<int64_t> InstrumentationColumnWidths(const NQumir::NAst::TTypePtr& type);

// Whether an operator of `kind` (a task's DebugKind, an exec stage's kind name)
// builds its output, so its output bytes are materialized_bytes.
bool MaterializesOutput(std::string_view kind);

struct TRowSetInstrumentation {
    std::shared_ptr<TKernelSlot> Kernel;
    std::vector<int64_t> Widths;
    uint64_t Rows = 0;
    uint64_t Bytes = 0;

    void Add(const TRowSet& rowSet);
};

// A task is executed by at most one worker at a time. Its counters migrate
// with it; readers may take a snapshot only after execution has stopped.
struct TOperatorInstrumentation {
    std::shared_ptr<TKernelSlot> Kernel;
    std::vector<TRowSetInstrumentation> Inputs;
    TRowSetInstrumentation Output;
    // The rows each stage that runs before the task's own hands on
    // (TTaskNode::FusedStages).
    std::vector<TRowSetInstrumentation> Steps;
    // The Steps index of a pipeline kernel's step 0: 1 when a scan runs before
    // the steps, as step -1.
    size_t FirstKernelStep = 0;
    uint64_t ExecutionCpuNanoseconds = 0;
    uint64_t Groups = 0;
    uint64_t HashCapacity = 0;
    uint64_t HashGrowthEvents = 0;
    uint64_t Rehashes = 0;
    uint64_t HashMemoryPeakBytes = 0;
    uint64_t RetainedInputBytes = 0;
    uint64_t RetainedInputPeakBytes = 0;
    uint64_t BuildMemoryPeakBytes = 0;
    bool HasHash = false;
    // A hash table of the operator is a row table (kernel/row_table.oz): a
    // row join table, or an aggregate table in the row layout.
    bool RowLayout = false;
    bool HasBuildMemory = false;
    bool MaterializesOutput = false;

    uint64_t InputPayloadBytes(const TRowSet& rowSet, size_t input) const;
    void SetRetainedInputBytes(uint64_t bytes);
    void RetainInput(const TRowSet& rowSet, size_t input, bool append = true);
    // A retained batch of `input` was given back.
    void ReleaseInput(const TRowSet& rowSet, size_t input);

    // `side` numbers the hash tables of the operator: the sides of a join, the
    // sets of a grouping-sets aggregate, or the open windows of a windowed one.
    // A side observed after its release is a new table: the groups and the
    // capacity of the old one stay counted.
    void ObserveHash(
        void* table,
        size_t side,
        bool join,
        std::span<const int64_t> stringBuffers = {});

    // A row join table (kernel/state/row_join.oz) reports its size directly:
    // distinct keys as groups; the entry table never grows, so there are no
    // rehashes to count.
    void ObserveBuildTable(size_t side, uint64_t keys, uint64_t capacity, uint64_t bytes);

    // The table of `side` was emitted and freed: its memory no longer counts.
    void ReleaseHash(size_t side);

private:
    void Grow(size_t side);
    void Update();

    std::vector<uint64_t> Capacities_;
    std::vector<uint64_t> Groups_;
    std::vector<uint64_t> Memory_;
    std::vector<bool> Released_;
    // The groups and capacities of the tables a new one replaced at their side.
    uint64_t ReplacedGroups_ = 0;
    uint64_t ReplacedCapacity_ = 0;
    // The rebuilds of an aggregate table in the row layout at the last
    // observation; 0 while it is swiss.
    std::vector<uint64_t> RowRebuilds_;
};

} // namespace NQdb
