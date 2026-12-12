#pragma once

#include <qdb/kernel/compiler.h>
#include <qdb/kernel/execution_context.h>
#include <qdb/exec/instrumentation/operator.h>
#include <qdb/exec/plan_data.h>
#include <qdb/exec/unary_process.h>

#include <array>
#include <cstdint>
#include <memory>

namespace NQdb {

TUnaryStreamProcess MakeSumRunsProcess(
    std::shared_ptr<TKernelSlot> slot, size_t keyWidth, size_t sumWidth);

class TAggregateProcessor {
public:
    explicit TAggregateProcessor(
        TAggregateKernels kernels,
        TAggregateTablePlan plan = {});

    TAggregateProcessor(const TAggregateProcessor&) = delete;
    TAggregateProcessor& operator=(const TAggregateProcessor&) = delete;

    void Add(TRowSet& rowSet);
    void SetInstrumentation(TOperatorInstrumentation* instrumentation);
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
    TAggregateTablePlan Plan_;
    std::array<uint8_t, TKernelCompiler::HashTableSize> HashTable_ = {};
    bool Initialized_ = false;
    bool Finished_ = false;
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
