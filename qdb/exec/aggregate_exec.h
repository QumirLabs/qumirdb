#pragma once

#include <qdb/kernel/compiler.h>
#include <qdb/kernel/execution_context.h>
#include <qdb/exec/instrumentation/operator.h>
#include <qdb/exec/plan_data.h>
#include <qdb/exec/unary_process.h>

#include <array>
#include <cstdint>
#include <memory>
#include <optional>
#include <vector>

namespace NQdb {

TUnaryStreamProcess MakeSumRunsProcess(
    std::shared_ptr<TKernelSlot> slot, size_t keyWidth, size_t sumWidth);

class TAggregateProcessor {
public:
    explicit TAggregateProcessor(
        TAggregateKernels kernels,
        TAggregateTablePlan plan = {});
    // A table that holds, of the kernel's empty-input groups, only seedGroup.
    TAggregateProcessor(
        TAggregateKernels kernels,
        TAggregateTablePlan plan,
        std::optional<int64_t> seedGroup);

    TAggregateProcessor(const TAggregateProcessor&) = delete;
    TAggregateProcessor& operator=(const TAggregateProcessor&) = delete;

    void Add(TRowSet& rowSet);
    // `table` numbers this table among the hash tables of its operator.
    void SetInstrumentation(TOperatorInstrumentation* instrumentation, size_t table = 0);
    bool Finish(TRowSet& rowSet);
    // The groups the table holds.
    int64_t Groups() const;
    // Finalizes the groups so far into rowSet and starts an empty table, so the
    // processor keeps accepting rows. False, with nothing emitted, when the table
    // holds no groups.
    bool Flush(TRowSet& rowSet);

private:
    void EnsureInit();

private:
    TKernelHeap StandaloneHeap_;
    TAggregateKernels Kernels_;
    TOperatorInstrumentation* Instrumentation_ = nullptr;
    size_t InstrumentationTable_ = 0;
    TAggregateTablePlan Plan_;
    bool OwnSeed_ = false;
    std::optional<int64_t> SeedGroup_;
    std::array<uint8_t, TKernelCompiler::HashTableSize> HashTable_ = {};
    bool Initialized_ = false;
    bool Finished_ = false;
};

// A table per grouping set (docs/arch/aggregation.md). Each batch is replayed
// as a masked view (set id -> constant column, keys outside the set forced NULL)
// into the sets without a superset; every other set folds the groups of its
// smallest superset with `merge`, the smallest-parent rule.
class TGroupingSetsAggregateProcessor {
public:
    TGroupingSetsAggregateProcessor(
        TAggregateKernels kernels,
        TAggregateTablePlan plan,
        TAggregateKernels merge,
        TAggregateTablePlan mergePlan,
        std::vector<std::vector<size_t>> sets,
        size_t numKeys);

    void Add(TRowSet& rowSet);
    void SetInstrumentation(TOperatorInstrumentation* instrumentation);
    // Emits the groups of one set per call, each set before its subsets; false
    // once every set is emitted.
    bool Finish(TRowSet& rowSet);

private:
    // `rows` as rows of `set`, without their first `skip` columns.
    TRowSet MaskedView(const TRowSet& rows, size_t set, size_t skip);

    std::vector<std::vector<size_t>> Sets_;
    size_t NumKeys_;
    // The sets by descending key count, the order they are emitted in.
    std::vector<size_t> Order_;
    // The set each set is aggregated from; none for the input rows.
    std::vector<std::optional<size_t>> Parents_;
    std::vector<std::unique_ptr<TAggregateProcessor>> Tables_;
    size_t Emitted_ = 0;
    std::vector<int32_t> SetIdBuf_;
    std::vector<uint8_t> NullMask_;
    std::vector<TColumn> Cols_;
};

// The partial phase of a grouped aggregate cascade: a bounded table that
// reduces one lane's rows before the exchange (Larson, ICDE 2002). It watches
// its own reduction, and once hashing stops paying for itself it converts the
// rows to partial states instead (passThrough), which the final phase merges
// like any other partial output. Without a passThrough it only bounds the
// table.
class TPartialAggregateProcessor {
public:
    TPartialAggregateProcessor(
        TAggregateKernels kernels,
        TAggregateTablePlan plan,
        TPartialAggregatePolicy policy,
        TUnaryStreamProcess passThrough);
    ~TPartialAggregateProcessor();

    TPartialAggregateProcessor(const TPartialAggregateProcessor&) = delete;
    TPartialAggregateProcessor& operator=(const TPartialAggregateProcessor&) = delete;

    // Consumes rowSet; Next then yields what the batch made ready.
    void Add(TRowSet& rowSet);
    // The partial states ready to emit: the groups of a table that was emptied,
    // or a batch that passed through.
    bool Next(TRowSet& rowSet);
    // The groups still in the table; false when it has none.
    bool Finish(TRowSet& rowSet);
    bool PassesThrough() const { return PassingThrough_; }
    void SetInstrumentation(TOperatorInstrumentation* instrumentation);

private:
    TAggregateProcessor Table_;
    TPartialAggregatePolicy Policy_;
    TUnaryStreamProcess PassThrough_;
    TUnaryStreamingKernelState PassThroughState_;
    uint64_t HashedRows_ = 0;
    uint64_t EmittedGroups_ = 0;
    bool PassingThrough_ = false;
    bool HasPending_ = false;
    TRowSet Pending_{};
};

} // namespace NQdb
