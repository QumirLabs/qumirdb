#pragma once

#include <qdb/exec/join_exec.h>
#include <qdb/exec/instrumentation/operator.h>
#include <qdb/io/io.h>
#include <qdb/kernel/compiler.h>

#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <utility>
#include <vector>

namespace NQdb {

// The build half of the row join table (kernel/join/join_rows.oz): the arena
// of build rows, the pointer table over it, and the arena of the NULL-key
// build rows of an ANTI join (TRowJoinKernels::KeepsNullKeyRows). Its owner
// adds every build batch, then seals it. A probe that only reads the sealed
// table, which is every probe but that of a SEMI/ANTI join building its left
// side, may run in several TRowJoinProcessor lanes at once.
//
// Ownership: the kernel qdb_alloc's every buffer behind the zeroed state
// structs; the allocation domain of the task that adds the rows reclaims them.
// Build batches are retained only when a build row carries a StringView into
// them (TRowJoinKernels::RetainsBuildBatches).
class TRowJoinTable {
public:
    explicit TRowJoinTable(TRowJoinKernels kernels);
    TRowJoinTable(const TRowJoinTable&) = delete;
    TRowJoinTable& operator=(const TRowJoinTable&) = delete;
    ~TRowJoinTable();

    // Takes the batch's reference.
    void Add(TRowSet batch);
    // Builds the pointer table over the arena; no Add may follow.
    void Seal();
    bool Sealed() const;
    // `input`: the build rows' input among the counters of the adding task.
    void SetInstrumentation(TOperatorInstrumentation* instrumentation, size_t input);

private:
    friend class TRowJoinProcessor;

    // Mirror the RowArena / RowTable external types (modules/qumirdb.cpp).
    struct TArenaState {
        uint8_t** Blocks = nullptr;
        int64_t BlockCount = 0;
        int64_t BlockCapacity = 0;
        int64_t BlockRows = 0;
        int64_t RowBytes = 0;
        int64_t Rows = 0;
        int64_t CurRows = 0;
    };
    static_assert(sizeof(TArenaState) == TKernelCompiler::RowArenaSize);

    struct TTableState {
        uint64_t* Entries = nullptr;
        int64_t Capacity = 0;
        uint64_t Mask = 0;
        int64_t Shift = 0;
        int64_t Rows = 0;
        int64_t Keys = 0;
    };
    static_assert(sizeof(TTableState) == TKernelCompiler::RowTableSize);

    void EnsureInit();
    // Runs a build operation, which reads no scratch and emits no pairs.
    bool Dispatch(ERowJoinKernelOp op, TRowSet* batch, TArenaState& arena);
    void ObserveInstrumentation();

    TKernelHeap StandaloneHeap_;
    TRowJoinKernels Kernels_;
    TOperatorInstrumentation* Instrumentation_ = nullptr;
    size_t Input_ = 0;
    TArenaState Arena_;
    TArenaState NullKeyArena_;
    TTableState Table_;
    std::vector<TRowSet> BuildBatches_;
    bool Initialized_ = false;
    bool Sealed_ = false;
};

using TRowJoinTablePtr = std::shared_ptr<TRowJoinTable>;

inline TRowJoinTablePtr MakeRowJoinTable(TRowJoinKernels kernels) {
    return std::make_shared<TRowJoinTable>(std::move(kernels));
}

// Equi-join over the row join table: the build side is appended to the table
// until it ends, the table is sealed, then every probe batch is looked up and
// materialized while it is alive. The build side is fixed by lowering; the
// processor never switches roles, which is what lets it keep one compact table
// instead of two. An outer join builds its null-supplying side, and the probe
// kernel pads the preserved rows without a match, so the output of a probe
// batch is complete when it is released and nothing is left to emit at the end.
//
// A SEMI/ANTI join that builds its right side stores the right keys alone,
// and the probe kernel emits each left row once, on a match (SEMI) or without
// one (ANTI), so it streams like an outer join. One that builds its preserved
// left side has the probe kernel mark the build rows the stream matches and
// emit nothing; once the probe side ends, the processor emits the marked rows
// (SEMI) or the unmarked ones (ANTI), each once. An ANTI join also keeps the
// build rows whose key is NULL, which match nothing, in an arena of their own
// and emits them with the rest.
//
// A processor may instead probe a table that a build task of its own fills
// for every probe lane: its build input then carries no rows and ends once
// the table is sealed.
//
// While the build side has no batch ready, probe batches are pulled and kept
// until the table exists, so the probe pipeline does not stall on a slow build
// input; the symmetric join overlaps its inputs the same way. The hold is
// bounded: once the held batches reach probeHoldBytes the processor asks for
// the build side only, as it would without the hold.
class TRowJoinProcessor {
public:
    using TFetch = std::function<EJoinFetchResult(TRowSet&)>;

    TRowJoinProcessor(TRowJoinKernels kernels, EJoinBuildSide buildSide, size_t probeHoldBytes);
    // Probes `table`, which another task builds and seals. The join must not
    // mark build rows.
    TRowJoinProcessor(
        TRowJoinKernels kernels,
        TRowJoinTablePtr table,
        EJoinBuildSide buildSide,
        size_t probeHoldBytes);
    TRowJoinProcessor(const TRowJoinProcessor&) = delete;
    TRowJoinProcessor& operator=(const TRowJoinProcessor&) = delete;
    ~TRowJoinProcessor();

    EJoinProcessorResult Process(
        const TFetch& left,
        const TFetch& right,
        TRowSet& output);

    // Either side until the build side ends, then the probe side. The build
    // side only, while the held probe batches are at the budget.
    EJoinBuildSide RequiredInputSide() const;
    void SetInstrumentation(TOperatorInstrumentation* instrumentation);
    void ObserveInstrumentation();

private:
    // Mirror the RowScratch / PairBuffer external types (modules/qumirdb.cpp).
    struct TScratchState {
        uint64_t* Hashes = nullptr;
        uint64_t* Salts = nullptr;
        uint64_t* Offsets = nullptr;
        uint64_t* Entries = nullptr;
        int64_t* Rows = nullptr;
        int64_t* Work = nullptr;
        uint8_t* Keys = nullptr;
        int64_t Capacity = 0;
    };
    static_assert(sizeof(TScratchState) == TKernelCompiler::RowScratchSize);

    struct TPairBufferState {
        int64_t Count = 0;
        int64_t Capacity = 0;
        int64_t* Data = nullptr;
    };
    static_assert(sizeof(TPairBufferState) == TKernelCompiler::PairBufferSize);

    TRowJoinProcessor(
        TRowJoinKernels kernels,
        TRowJoinTablePtr table,
        bool buildsTable,
        EJoinBuildSide buildSide,
        size_t probeHoldBytes);
    // The probe side's input among the operator counters: 0 is the left side.
    size_t ProbeInput() const;
    // Runs a probe or emit operation over `arena` of the table.
    bool Dispatch(ERowJoinKernelOp op, TRowSet* batch, TRowJoinTable::TArenaState& arena);
    // Materializes the next output batch of Probed_; false when none is left.
    bool EmitProbedMatches(TRowSet& rowSet);
    // Pulls one build batch; true when the build side made progress or ended.
    bool PullBuildBatch(const TFetch& build);
    // Pulls one probe batch: kept in PendingProbe_ while the table is not
    // built, probed otherwise. True when the probe side made progress or ended.
    bool PullProbeBatch(const TFetch& probe);
    // Looks the batch up and keeps it as Probed_ while it has matches to
    // materialize; releases it otherwise.
    void ProbeBatch(TRowSet& batch);
    // Takes a held probe batch out of the instrumentation's retained input.
    void UnretainProbe(const TRowSet& batch);
    // The probe side may be read ahead of the build: the budget is not reached.
    bool CanHoldProbe() const;
    // Payload bytes of the batch, by the instrumentation measure kernel.
    uint64_t ProbeBatchBytes(const TRowSet& batch) const;
    // After the probe side ended: emits the build rows a SEMI/ANTI join
    // selects by their marks, one output batch per call.
    EJoinProcessorResult Finish(TRowSet& output);

private:
    TKernelHeap StandaloneHeap_;
    TRowJoinKernels Kernels_;
    EJoinBuildSide BuildSide_;
    TOperatorInstrumentation* Instrumentation_ = nullptr;
    TRowJoinTablePtr Table_;
    // The table is built from the build input, not by another task.
    bool BuildsTable_;
    TScratchState Scratch_;
    TPairBufferState PairBuffer_;
    // A probe batch held for the table, with the bytes measured when it was put here.
    struct THeldProbe {
        TRowSet Batch;
        uint64_t Bytes;
    };
    std::deque<THeldProbe> PendingProbe_;
    size_t ProbeHoldBytes_;
    uint64_t HeldProbeBytes_ = 0;
    // The probed batch whose matches from ProbedCursor_ on are not yet materialized.
    TRowSet Probed_{};
    bool HasProbed_ = false;
    int64_t ProbedCursor_ = 0;
    bool BuildDone_ = false;
    // The probe input ended; batches may still wait in PendingProbe_.
    bool ProbeDone_ = false;
    bool MarksEmitted_ = false;
    // Next pair of the EmitByMark output to materialize.
    int64_t EmitCursor_ = 0;
};

} // namespace NQdb
