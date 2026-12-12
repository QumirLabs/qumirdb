#pragma once

#include <qdb/exec/instrumentation/operator.h>
#include <qdb/exec/plan_data.h>
#include <qdb/io/io.h>
#include <qdb/io/value_type.h>
#include <qdb/kernel/annotate_type.h>
#include <qdb/kernel/backend.h>
#include <qdb/kernel/generated.h>
#include <qdb/kernel/spec.h>
#include <qdb/plan/ops/aggregate.h>
#include <qdb/plan/ops/join.h>

#include <qumir/parser/type.h>
#include <qumir/runner/runner_llvm.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <functional>
#include <memory>
#include <optional>
#include <ostream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace NQdb {

class TExternalCatalogSnapshot;

namespace NKernel {
class TQueryModules;
} // namespace NKernel

// Kernel generation appends TGeneratedKernels to Sink (when set); BindNow
// additionally finalizes them for Backend immediately so the returned
// dispatches are live (the default; deferred callers use FinalizeKernels).
struct TKernelCompilerOptions {
    // The query's type factory: kernels are built in it, and BindNow binds their
    // slots to it.
    std::shared_ptr<NQumir::NAst::TTypeFactory> Types;
    // The query's typing context, with its external catalog and modules; required.
    NKernel::TAnnotationContext Annotation;
    std::ostream* Diagnostics = nullptr;
    std::string Stage;
    TExecStageId ExecStageId = InvalidExecStageId;
    std::vector<TGeneratedKernel>* Sink = nullptr;
    bool BindNow = true;
    std::shared_ptr<TRuntimeContext> RuntimeContext;
    // Persistent JIT cache used when BindNow finalizes; empty disables it.
    std::string JitCacheDir;
    EKernelBackend Backend = EKernelBackend::Llvm;
};

// Shared kernel-pipeline options; caller overrides NativeCode/TargetTriple.
NQumir::TLLVMRunnerOptions KernelRunnerOptions();

// Kernel ASTs refer to the qumirdb module; prepends `use qumirdb` when absent.
void EnsureQumirDbUse(const NQumir::NAst::TExprPtr& ast);

// Composes a kernel program, bare or already composed with the external modules it
// calls, with qumirdb.oz of the query's `modules`, so the runner parses no module. The
// composed modules' `use`s are dropped: the runner's search path would load them again.
std::expected<NQumir::NFrontend::TComposeResult, NQumir::TError> ComposeKernelProgram(
    NKernel::TQueryModules& modules,
    NQumir::NFrontend::TComposeResult program);

// Native-JIT kernel compilation (composes the program with `modules`, links runtime
// symbols); one function pointer per entry. The pointers live as long as `runner`.
std::expected<std::unordered_map<std::string, void*>, NQumir::TError> CompileKernelAst(
    NQumir::TLLVMRunner& runner,
    NKernel::TQueryModules& modules,
    NQumir::NFrontend::TComposeResult program,
    const std::vector<std::string>& entryNames);

// Cache-backed native-JIT compilation: cacheable dependency symbols are loaded
// from / persisted to `cacheDir`; the query kernel is recompiled and linked.
// Entries stay valid while the returned lifetime handle is held.
std::expected<NQumir::NCodeGen::TLlvmRunner::TLinkedModule, NQumir::TError> CompileKernelAstCached(
    NQumir::TLLVMRunner& runner,
    NKernel::TQueryModules& modules,
    NQumir::NAst::TExprPtr ast,
    const std::vector<std::string>& entryNames,
    const std::string& cacheDir);

// Like the native CompileKernelAst, but emits a target object (per
// runner.Options.TargetTriple) instead of JIT. Returns object bytes.
std::expected<std::string, NQumir::TError> CompileKernelAstToObject(
    NQumir::TLLVMRunner& runner,
    NKernel::TQueryModules& modules,
    NQumir::NFrontend::TComposeResult program,
    const std::vector<std::string>& entryNames);

// Cache-backed object compilation for external linkers. Cacheable dependencies
// are returned as existing paths or fresh blobs; KernelObject is always rebuilt.
std::expected<NQumir::TLLVMRunner::TCachedObjectModule, NQumir::TError>
CompileKernelAstToObjectsCached(
    NQumir::TLLVMRunner& runner,
    NKernel::TQueryModules& modules,
    NQumir::NAst::TExprPtr ast,
    const std::vector<std::string>& entryNames,
    const std::string& cacheDir);

struct TSortRadixKeyInput {
    int32_t ColumnIndex = 0;
    NQumir::NAst::TTypePtr Type = nullptr;
    bool Desc = false;
    bool NullsFirst = false;
};

// How the radix sort orders row ids by one key: the kernel calls the sort of
// Kind, and the caller's work buffer gives it WorkSlots i64 slots per row.
// One rule for both, so a sort never writes past its buffer.
struct TRowIdSort {
    enum class EKind {
        Fixed,
        Bool,
        BinInt,
        String,
    };
    EKind Kind = EKind::Fixed;
    // Fixed keys: the bytes of one radix key in the key arrays.
    int32_t KeyBytes = 8;
    int32_t WorkSlots = 1;
};

TRowIdSort RowIdSortOf(const TValueType& value);

// Generates a heap_less overload taking the row store as its context, so heap
// items stay bare packed row ids. It reads the given sort columns from each
// row and compares them in lexicographic SQL order. Equal keys use packed row
// id order as a stable tie break.
NQumir::NAst::TExprPtr BuildSortRowIdLessAst(
    NQumir::NAst::TTypeFactory& types,
    const std::vector<TSortRadixKeyInput>& keys);

// Heap Top-K program (entry qdb_top_k_select). It keeps the first K packed row
// ids in SQL sort order and returns their count. The tail holds unspecified
// values, not the remaining row ids.
NQumir::NAst::TExprPtr BuildHeapTopKProgramAst(
    NKernel::TQueryModules& modules,
    const std::vector<TSortRadixKeyInput>& keys);

// Radix composite sort program. With a materialize schema it exports one
// stage-level entry qdb_sort_run: optionally sorts packed TRowId values
// in-place, then materializes a requested slice into a kernel-owned TRowSet.
// `nullable` picks the null-aware key order. Throws on an unsupported key/output type.
NQumir::NAst::TExprPtr BuildRadixSortProgramAst(
    NKernel::TQueryModules& modules,
    const std::vector<TSortRadixKeyInput>& keys,
    const NQumir::NAst::TStructType* materializeType = nullptr,
    bool nullable = false);

// Top-sort program (entry qdb_top_sort_update): optionally sorts incoming batch
// row ids with the same radix cascade as full sort, merges the current top-K
// state with that sorted batch, and with a materialize schema writes the new
// state into a kernel-owned TRowSet. pick_src/pick_idx are scratch buffers, not
// host output.
NQumir::NAst::TExprPtr BuildTopSortMergeProgramAst(
    NKernel::TQueryModules& modules,
    const std::vector<TSortRadixKeyInput>& keys,
    const NQumir::NAst::TStructType* materializeType = nullptr);

// One window function to materialize as an appended output column. Func is the
// internal kernel variant ("rank", "row_number", "sum_prefix",
// "sum_partition", "avg_partition", "max_prefix").
struct TWindowFuncInput {
    std::string Func;
    int32_t ArgColumn = -1;
    NQumir::NAst::TTypePtr ResultType = nullptr;
    // For running sum/max (sum_prefix/max_prefix): RANGE frame (each row shares
    // the running value through the last order-key peer) vs ROWS (row-by-row).
    bool PeerInclusive = false;
};

// The column widths of a window's carry tables and carries in the range scheme:
// the row count, then value and count of each running aggregate.
std::vector<int32_t> WindowCarryWidths(
    NQumir::NAst::TTypeFactory& types,
    const NQumir::NAst::TStructType& inputType,
    const std::vector<TWindowFuncInput>& funcs);

// Window program (entry qdb_window_run, same ABI as qdb_sort_run): optionally
// sorts the packed TRowId permutation by `keys`, then materializes the [start,
// limit) slice into a kernel-owned TRowSet whose columns are the input columns
// (in sorted order) followed by one computed column per window function.
// A topFunc ("rank" or "row_number") adds qdb_window_top for a partial window.
NQumir::NAst::TExprPtr BuildWindowProgramAst(
    NKernel::TQueryModules& modules,
    const std::vector<TSortRadixKeyInput>& keys,
    const NQumir::NAst::TStructType& inputType,
    const std::vector<TSortRadixKeyInput>& partitionKeys,
    const std::vector<TSortRadixKeyInput>& orderKeys,
    const std::vector<TWindowFuncInput>& funcs,
    bool rangeEntries = false,
    std::string_view topFunc = {});

// aggregate_dispatch(ref HashTable ht, ref TRowSet batch, i64 arg, i64 op) -> i64,
// with op an EAggregateKernelOp. `ht` must point to a caller-owned,
// zero-initialized buffer of TKernelCompiler::HashTableSize bytes (the
// HashTable layout from modules/qumirdb.cpp).
using TAggregateDispatch = std::function<int64_t(void* ht, TRowSet* batch, int64_t arg, int64_t op)>;

// The aggregate_dispatch operations, which kernel/state/aggregate.oz calls too;
// arg is ignored unless an operation names it. The Init operations and SeedGroup
// return 0 on failure, Update a negative value. An operation the kernel does not
// serve returns 0 and leaves the table as it is.
enum class EAggregateKernelOp : int64_t {
    // A swiss table of `arg` slots, a power of two of at least 8, that holds
    // the groups which exist over an empty input.
    Init = 0,
    Update = 1,
    // A table in the row layout (kernel/aggregation/aggregation_rows.oz) with
    // entries for `arg` groups. Only for kernels with RowBytes > 0.
    InitRows = 3,
    // A swiss table that must grow while it holds `arg` groups or more moves
    // to the row layout instead. Only for kernels with RowBytes > 0.
    SwitchToRowsAt = 4,
    // That move sizes the row layout's entries for `arg` groups when that is
    // more than twice the groups it moves. Only for kernels with RowBytes > 0.
    ExpectRowGroups = 5,
    // Init without those groups.
    InitUnseeded = 6,
    // Adds the empty-input group whose leading key is `arg` to a table from
    // InitUnseeded. Only for kernels with empty-input groups.
    SeedGroup = 7,
};

// Finalizes ht into a complete TRowSet and destroys ht.
using TAggregateFinishRowSet = std::function<int64_t(void* ht, TRowSet* output)>;

// The compiled kernels for one Aggregation query: Dispatch handles
// initialization and updates of the HashTable (via aggregate_dispatch's op-codes),
// Finalize copies the dense group keys/aggregate buffers to output arrays.
struct TAggregateKernels : TAggregateKernelMeta {
    TAggregateDispatch Dispatch;
    TAggregateFinishRowSet FinishRowSet;
    std::shared_ptr<TKernelSlot> Slot;
};

// Binds Dispatch and FinishRowSet to the slot and keeps `meta`.
// CompileAggregate ends with this call.
TAggregateKernels BindAggregateKernels(
    std::shared_ptr<TKernelSlot> slot,
    TAggregateKernelMeta meta);

// The two aggregate programs of a grouping-sets kernel: Sets aggregates the
// input rows of a set, Merge folds the groups of its superset. Both carry the
// kernel's index.
struct TGroupingSetsKernels {
    TAggregateKernelMeta Sets;
    TAggregateKernelMeta Merge;
    std::shared_ptr<TKernelSlot> Slot;
};

enum class EJoinKernelOp : int64_t {
    Init = 0,
    UpdateLeft = 1,
    UpdateRight = 2,
    StreamLeft = 3,
    StreamRight = 4,
    Finalize = 5,
    // A join that streamed against its marked build side (the preserved side of
    // a LEFT/RIGHT join, the left side of a SEMI/ANTI join): emit the build
    // rows the stream probes left unmarked, or the marked ones of a SEMI join.
    FinalizeStream = 7,
};

using TJoinDispatch = std::function<bool(
    void* left,
    void* right,
    TRowSet* batch,
    int64_t batchIdx,
    void* pairs,
    TRowSet* leftStore,
    TRowSet* rightStore,
    int64_t arg,
    int64_t op)>;

// jt_materialize(pairs, leftStore, rightStore, streamLeft, streamRight,
//                start, limit, out) -> i64.
// Materializes up to `limit` pairs starting at `start` into a complete output
// TRowSet allocated inside the kernel (out->Private holds the owners list; the
// caller assigns out->Destroy). streamLeft/streamRight back pairs whose packed
// batch index is -1 (rows probed from a live stream batch); pass any valid
// pointer when no such pairs exist. Returns the number of rows written, 0 when
// the buffer is exhausted (out is left untouched).
using TJoinMaterialize = std::function<int64_t(
    void* pairs,
    TRowSet* leftStore,
    TRowSet* rightStore,
    TRowSet* streamLeft,
    TRowSet* streamRight,
    int64_t start,
    int64_t limit,
    TRowSet* out)>;

// The compiled kernels for one symmetric hash join. Each side's hash map is a
// caller-owned, zero-initialized HashTable buffer (HashTableSize); the output
// pair buffer is a zero-initialized buffer of PairBufferSize. Key-column
// indices are supplied by the bound dispatch closure; join-kind dispatch stays
// baked into the generated jt_dispatch function.
struct TJoinKernels : TJoinKernelMeta {
    // jt_dispatch(left, right, batch, batchIdx, pairs, leftStore, rightStore,
    //             arena, leftKeyColumns, rightKeyColumns, arg, op) -> bool.
    // The closure binds the key columns and a string arena for the call.
    // Init uses arg as initial capacity.
    // UpdateRight/Finalize are specialized by the compiled join type, so host
    // code does not select jt_insert_key_only vs jt_process_right or
    // left/right outer finalization itself.
    TJoinDispatch Dispatch;

    // Output materialization: the per-column gather (types, null masks, string
    // payloads, outer-join null padding) is baked into the generated
    // jt_materialize, so host code only cursors over the pair buffer.
    TJoinMaterialize Materialize;

    std::shared_ptr<TKernelSlot> Slot;
};

// Binds Dispatch and Materialize to the slot and keeps `meta`. CompileJoin
// ends with this call.
TJoinKernels BindJoinKernels(
    std::shared_ptr<TKernelSlot> slot,
    TJoinKernelMeta meta);

enum class ECrossJoinKernelOp : int64_t {
    Emit = 0,
    EmitUnmatchedRight = 2,
    // Inner join only: the first store is the streamed right input and the
    // second the buffered left one.
    EmitStreamedRight = 3,
};

using TCrossJoinDispatch = std::function<bool(
    TRowSet* leftStore,
    int64_t batchIdx,
    TRowSet* rightStore,
    int64_t rightBatchCount,
    uint8_t* rightMatched,
    void* pairs,
    int64_t op)>;

struct TCrossJoinKernels {
    // xj_dispatch(leftStore, batchIdx, rightStore, rightBatchCount,
    //             rightMatched, pairs, arena, op) -> bool, the closure
    //             binding a string arena for the call.
    // Emit appends the canonical row-id pairs of left batch `batchIdx` against
    // the buffered right store, as the compiled join type emits them. RIGHT and
    // FULL joins also flag the matched right rows in rightMatched, one byte per
    // right row in store order, which EmitUnmatchedRight reads after the last
    // left batch. The allocation domain owns PairBuffer storage.
    TCrossJoinDispatch Dispatch;

    // Same generated materializer as equi-join: cross emits row-id pairs and
    // host code only cursors over PairBuffer.
    TJoinMaterialize Materialize;

    std::shared_ptr<TKernelSlot> Slot;
    // Index of the cross join kernel in the sink (0 without a sink).
    uint32_t Kernel = 0;
};

// Binds Dispatch and Materialize to the slot. CompileCrossJoin ends with this call.
TCrossJoinKernels BindCrossJoinKernels(
    std::shared_ptr<TKernelSlot> slot,
    TCrossJoinKernels meta);

enum class ERowJoinKernelOp : int64_t {
    // Initialize `arena`.
    Init = 0,
    // Append the selected rows of `batch` (the build side) with a valid key to
    // the arena.
    Append = 1,
    // Build the pointer table over the arena; no Append may follow.
    Build = 2,
    // Probe `batch` (the probe side) and emit pairs of (stream row id, row
    // pointer) in (left, right) order. The row pointer of an unmatched row of
    // an outer join is null. A SEMI/ANTI join marks the build rows it matches
    // instead and emits nothing.
    Probe = 3,
    // ANTI only: append the selected rows of `batch` whose key is NULL to
    // `arena`, which no table indexes.
    AppendNullKeys = 5,
    // SEMI/ANTI only: emit (row pointer, -1) for every row of `arena` that the
    // join outputs, the marked rows of a SEMI join or the unmarked ones of an
    // ANTI join.
    EmitByMark = 6,
};

// jr_dispatch(arena, table, scratch, pairs, batch, key_columns, strings, op)
// -> bool. The bound closure passes the build-side key columns for Append and
// AppendNullKeys and the probe-side key columns for Probe, and a string arena
// for the residual; the other operations ignore `batch`.
using TRowJoinDispatch = std::function<bool(
    void* arena,
    void* table,
    void* scratch,
    void* pairs,
    TRowSet* batch,
    int64_t op)>;

// jr_materialize(pairs, stream, start, limit, out) -> i64: like jt_materialize,
// but the build side of every pair is a row pointer into the arena and the
// probe side a stream row id of `stream`.
using TRowJoinMaterialize = std::function<int64_t(
    void* pairs,
    TRowSet* stream,
    int64_t start,
    int64_t limit,
    TRowSet* out)>;

// The compiled kernels of an inner, outer, semi or anti equi-join over the row
// join table (kernel/join/join_rows.oz). The caller owns zero-initialized
// RowArena, RowTable, RowScratch and PairBuffer buffers of the sizes below.
struct TRowJoinKernels : TRowJoinKernelMeta {
    TRowJoinDispatch Dispatch;
    TRowJoinMaterialize Materialize;
    // Sizes a held probe batch the way retained_input_bytes does, with
    // instrumentation off; the widths are ProbeMeasureWidths.
    std::shared_ptr<TKernelSlot> ProbeMeasureSlot;
    std::shared_ptr<TKernelSlot> Slot;
};

// Binds Dispatch and Materialize to `slot` and ProbeMeasureSlot to `measureSlot`,
// and keeps `meta`. CompileRowJoin ends with this call.
TRowJoinKernels BindRowJoinKernels(
    std::shared_ptr<TKernelSlot> slot,
    std::shared_ptr<TKernelSlot> measureSlot,
    TRowJoinKernelMeta meta);

struct TJoinHashKernels {
    using TDispatch = std::function<bool(TRowSet* batch, uint64_t* hashes)>;
    // Widens one (min, max) i64 pair per key by the batch; see GenJoinKeyRangeAst.
    using TKeyRangeDispatch = std::function<bool(TRowSet* batch, int64_t* ranges)>;
    // The kernel's entry of the key-range function, when it has one.
    static constexpr uint32_t KeyRangeEntry = 2;

    // Left runs entry 0 of the kernel, Right entry 1.
    TDispatch Left;
    TDispatch Right;

    std::vector<int64_t> LeftKeyColumns;
    std::vector<int64_t> RightKeyColumns;
    std::shared_ptr<TKernelSlot> Slot;
    // Index of the join hash kernel in the sink (0 without a sink).
    uint32_t Kernel = 0;
};

// Binds Left and Right to the slot. CompileJoinHash ends with this call.
TJoinHashKernels BindJoinHashKernels(
    std::shared_ptr<TKernelSlot> slot,
    TJoinHashKernels meta);

// Binds one entry of a join hash kernel (0 hashes the left keys, 1 the right
// ones) to the key columns of its side.
TJoinHashKernels::TDispatch BindJoinHash(
    std::shared_ptr<TKernelSlot> slot,
    uint32_t entry,
    std::vector<int64_t> keyColumns);

// Binds the key-range entry of a join hash kernel to one side's key columns.
TJoinHashKernels::TKeyRangeDispatch BindJoinKeyRange(
    std::shared_ptr<TKernelSlot> slot,
    std::vector<int64_t> keyColumns);

// Compiles qumir core-lang kernel sources to LLVM JIT function pointers.
class TKernelCompiler {
public:
    explicit TKernelCompiler(TKernelCompilerOptions options)
        : Types_(options.Types ? std::move(options.Types)
            : throw std::logic_error("kernel compiler options have no type factory"))
        , Diagnostics_(options.Diagnostics)
        , Stage_(std::move(options.Stage))
        , ExecStageId_(options.ExecStageId)
        , Sink_(options.Sink)
        , BindNow_(options.BindNow)
        , JitCacheDir_(std::move(options.JitCacheDir))
        , Backend_(options.Backend)
        , Annotation_(options.Annotation.Modules ? std::move(options.Annotation)
            : throw std::logic_error("kernel compiler options have no annotation context"))
        , RuntimeContext_(std::move(options.RuntimeContext))
    {
        Opts_ = KernelRunnerOptions();
        Opts_.NativeCode = true;
        Opts_.PrintIr = Diagnostics_ != nullptr;
        Opts_.PrintLlvm = Diagnostics_ != nullptr;
    }

    // Project dispatch: called per batch; for each computed column k and row i,
    // writes outBuffers[k][i] = <expr_k>. outBuffers has one pointer per computed
    // projection, each to a caller-owned buffer of RowCount * sizeof(computed
    // type). Only computed (non-ident) columns go through this kernel. A non-null
    // inputSelection limits the rows evaluated to the ones it selects.
    struct TProjectDispatch {
        void operator()(TRowSet* in, void** outBuffers, void* arena,
            const uint8_t* inputSelection = nullptr) const;

        std::shared_ptr<TKernelSlot> Slot;
        std::shared_ptr<TRuntimeContext> Runtime;
        // Index of the project kernel in the sink (0 without a sink).
        uint32_t Kernel = 0;
    };

    // Hashes the group keys of a batch, one uint64 per row.
    struct TAggregateHashDispatch {
        bool operator()(TRowSet* batch, uint64_t* hashes) const;

        std::shared_ptr<TKernelSlot> Slot;
        std::vector<int64_t> KeyColumns;
        // Index of the hash kernel in the sink (0 without a sink).
        uint32_t Kernel = 0;
    };

    // Radix sort kernel (entry 0 of its program). The window kernel reuses
    // this ABI, and so does the nullable variant.
    struct TSortRadixCompositeDispatch {
        int64_t operator()(
            TRowSet* store, int64_t* rowIds, int64_t* work, uint32_t* counts,
            int64_t n, bool* descs, bool* nullsFirsts, bool doSort,
            int64_t start, int64_t limit, TRowSet* output) const;

        // Empty when the kernel was not generated.
        explicit operator bool() const
        {
            return Slot != nullptr;
        }

        std::shared_ptr<TKernelSlot> Slot;
        // Index of the kernel in the sink (0 without a sink).
        uint32_t Kernel = 0;
    };

    using TSortRadixCompositeNullableDispatch = TSortRadixCompositeDispatch;

    // The range-scheme entries of a window program (wiki Window-parallelism).
    struct TWindowRangeDispatch {
        // Sorts all n row ids, folds the range's partial carries, materializes.
        int64_t RunCarried(
            TRowSet* store, int64_t* rowIds, int64_t* work, uint32_t* counts,
            int64_t n, bool* descs, bool* nullsFirsts,
            TRowSet* carries, int64_t carryCount, TRowSet* output) const;
        // Groups the rows of store[batch] by range (qdb_window_range_route).
        int64_t Route(
            TRowSet* store, int64_t* splitters, int64_t splitterCount, int64_t batch,
            int64_t* ranges, int64_t* offsets, int64_t* rowIds, TRowSet* tails) const;
        // A lane's partial carries from its tails (window_carry.oz tables).
        int64_t Carries(
            TRowSet* store, int64_t* splitters, int64_t splitterCount,
            TRowSet* tails, TRowSet* carries) const;
        // Materializes the input columns of rowIds[start, start + limit).
        int64_t Gather(
            TRowSet* store, int64_t* rowIds, int64_t start, int64_t limit, TRowSet* output) const;

        explicit operator bool() const
        {
            return Slot != nullptr;
        }

        std::shared_ptr<TKernelSlot> Slot;
    };

    // The entry of a partial window's program after qdb_window_run: entry 1,
    // since CompileWindow gives a partial window no range entries.
    struct TWindowTopDispatch {
        // Sorts the n row ids and keeps those ranked at most k; returns their count.
        int64_t operator()(
            TRowSet* store, int64_t* rowIds, int64_t* work, uint32_t* counts,
            int64_t n, bool* descs, bool* nullsFirsts, int64_t k) const;

        explicit operator bool() const
        {
            return Slot != nullptr;
        }

        std::shared_ptr<TKernelSlot> Slot;
    };

    struct TTopSortDispatch {
        int64_t operator()(
            TRowSet* state, TRowSet* batch, int64_t* rowIds, int64_t* work,
            uint32_t* counts, int64_t n, bool sortInput, uint8_t* pickSrc,
            uint32_t* pickIdx, int64_t limit, TRowSet* output) const;

        explicit operator bool() const
        {
            return Slot != nullptr;
        }

        std::shared_ptr<TKernelSlot> Slot;
        uint32_t Kernel = 0;
    };

    struct THeapTopKDispatch {
        int64_t operator()(
            TRowSet* store, int64_t* rowIds, int64_t size, int64_t limit) const;

        explicit operator bool() const
        {
            return Slot != nullptr;
        }

        std::shared_ptr<TKernelSlot> Slot;
        uint32_t Kernel = 0;
    };


    // sizeof(HashTable) per modules/qumirdb.cpp's layout - callers of
    // CompileAggregate must allocate a zero-initialized buffer this large
    // for `ht`. It embeds the row layout's RowArena, RowTable and
    // RowScratch (sizes below).
    static constexpr size_t HashTableSize = 304;

    // The symmetric hash join reuses the aggregation HashTable (HashTableSize)
    // as each side's hash map. sizeof(PairBuffer) per modules/qumirdb.cpp -
    // callers of CompileJoin allocate a zero-initialized buffer this large for
    // the output pair buffer.
    static constexpr size_t PairBufferSize = 24;

    // sizeof(RowArena) / sizeof(RowTable) / sizeof(RowScratch) per
    // modules/qumirdb.cpp - callers of CompileRowJoin allocate zero-initialized
    // buffers this large.
    static constexpr size_t RowArenaSize = 56;
    static constexpr size_t RowTableSize = 48;
    static constexpr size_t RowScratchSize = 64;

    std::shared_ptr<TKernelSlot> CompileInstrumentation();

    // Compiles the filter stage kernel (kernel/state/filter.oz) for the given input
    // struct type and predicate. Its entries follow TKernelCreateFn and
    // TKernelExecuteFn.
    TGeneratedKernel CompileFilter(const NKernel::TOperatorKernelSpec& spec);

    // Entry points follow RuntimeFilterKernelEntrypoints.
    TGeneratedKernel CompileRuntimeFilter();

    // Compiles a project kernel for the computed (non-ident) projections.
    // computedExprs and computedTypes are parallel; computedTypes[k] is the
    // inferred output type of computedExprs[k] (see AnnotateExprType). The
    // kernel writes each expression to its output buffer, casting to that type.
    TProjectDispatch CompileProject(const NKernel::TOperatorKernelSpec& spec);

    TSortRadixCompositeDispatch CompileRadixSortComposite(
        const std::vector<TSortRadixKeyInput>& keys,
        const NQumir::NAst::TStructType* materializeType);
    TSortRadixCompositeNullableDispatch CompileRadixSortCompositeNullable(
        const std::vector<TSortRadixKeyInput>& keys,
        const NQumir::NAst::TStructType* materializeType);
    TTopSortDispatch CompileTopSort(
        const std::vector<TSortRadixKeyInput>& keys,
        const NQumir::NAst::TStructType* materializeType = nullptr);
    THeapTopKDispatch CompileHeapTopK(
        const std::vector<TSortRadixKeyInput>& keys);

    // Window kernel (entry qdb_window_run, reuses the sort dispatch ABI): sorts
    // by `keys` (partition ++ order), then materializes input columns followed
    // by one column per window function.
    // With rangeEntries the program also has the TWindowRangeDispatch entries,
    // with a topFunc the TWindowTopDispatch one (not both).
    TSortRadixCompositeDispatch CompileWindow(
        const std::vector<TSortRadixKeyInput>& keys,
        const NQumir::NAst::TStructType& inputType,
        const std::vector<TSortRadixKeyInput>& partitionKeys,
        const std::vector<TSortRadixKeyInput>& orderKeys,
        const std::vector<TWindowFuncInput>& funcs,
        bool rangeEntries = false,
        std::string_view topFunc = {});

    // Compiles the per-query generic update and finalize programs for `aggs`
    // grouped by `groupKeys`, over rows of `inputType`. Entries 0 and 1 are the
    // aggregate stage (kernel/state/aggregate.oz) and follow TKernelCreateFn and
    // TKernelExecuteFn.
    //
    // Aggregate arguments may be integer/f64/BinInt; String supports MIN/MAX.
    // count(*) has no argument. Unsupported function/type pairs raise TError.
    TAggregateKernels CompileAggregate(
        const NKernel::TOperatorKernelSpec& spec);

    // Compiles a grouping-sets stage (kernel/state/grouping_sets.oz) from the
    // aggregates of a set's input rows (`spec`) and of its superset's groups
    // (`mergeSpec`). Entries 0 and 1 follow TKernelCreateFn and
    // TKernelExecuteFn; entries 2 and 3 are the table operations of `spec`,
    // which the browser drives itself.
    TGroupingSetsKernels CompileGroupingSetsAggregate(
        const NKernel::TOperatorKernelSpec& spec,
        const NKernel::TOperatorKernelSpec& mergeSpec);

    TGeneratedKernel CompileSumRuns(const NKernel::TOperatorKernelSpec& spec);

    // Compiles the symmetric hash join kernels described by `spec`.
    TJoinKernels CompileJoin(
        const NKernel::TOperatorKernelSpec& spec);

    // Compiles the row join table kernels for an equi-join whose build side is
    // fixed to the left (buildIsLeft) or right input; the other input is
    // probed as a stream. The join is inner; LEFT / RIGHT with its
    // null-supplying side built, whose preserved probe rows that match nothing
    // are emitted with NULLs for the build side; or SEMI / ANTI, whose left
    // rows the probe marks when it builds them. A residual decides each pair.
    TRowJoinKernels CompileRowJoin(
        const NKernel::TOperatorKernelSpec& spec,
        bool buildIsLeft);

    // Compiles the keyless cross join kernels described by `spec`.
    TCrossJoinKernels CompileCrossJoin(
        const NKernel::TOperatorKernelSpec& spec);

    // Compiles rowset-wide hash helpers for the join keys described by `spec`.
    // Each dispatch fills one uint64 hash per selected input row; the slots of
    // unselected rows are not written and must not be read. With keyRanges,
    // the kernel also has the key-range entry of a runtime filter's build lanes.
    TJoinHashKernels CompileJoinHash(
        const NKernel::TOperatorKernelSpec& spec, bool keyRanges = false);

    // Same rh_hash generator as CompileAggregate's own table, for shuffling.
    TAggregateHashDispatch CompileAggregateHash(
        const NQumir::NAst::TStructType& inputType,
        const std::vector<std::string>& groupKeys);

private:
    // Implementation for the equi-key pairs `keys` (parallel left/right column
    // names) over rows of leftType/rightType. String keys are not supported yet.
    //
    // Optional residual filter: when `residualPredicate` is set, it is compiled
    // into the injected `jt_residual_filter` (evaluated per matched pair before
    // emit), reading columns from the inner schema `innerType` (left fields ++
    // right fields, split at `leftFieldCount`). For LeftSemi/LeftAnti with a
    // residual predicate, generated kernels mark matched left row IDs and
    // finalize semi/anti output without host-side scans.
    TJoinKernels CompileJoin(
        const NQumir::NAst::TStructType& leftType,
        const NQumir::NAst::TStructType& rightType,
        const std::vector<TJoinKey>& keys,
        EJoinType type,
        const NQumir::NAst::TExprPtr& residualPredicate = nullptr,
        const NQumir::NAst::TStructType* innerType = nullptr,
        size_t leftFieldCount = 0,
        std::array<bool, 2> hasPrecomputedHash = {});

    // Emits the instrumentation kernel; CompileInstrumentation returns its slot.
    TGeneratedKernel EmitInstrumentation();

    // The table program of an aggregate, without stage entries: aggregate_dispatch
    // and aggregate_finalize.
    struct TAggregateProgram {
        NQumir::NAst::TExprPtr Ast;
        TAggregateKernelMeta Meta;
    };
    TAggregateProgram BuildAggregateProgram(const NKernel::TOperatorKernelSpec& spec);

    // Wrap a freshly built kernel program: create its slot, append to Sink_,
    // and (if BindNow_) finalize it immediately. Returns the emitted kernel
    // (its Slot backs the caller's dispatch closures).
    TGeneratedKernel EmitKernel(
        std::string name,
        std::vector<std::string> entrypoints,
        NQumir::NAst::TExprPtr ast);

    std::shared_ptr<NQumir::NAst::TTypeFactory> Types_;
    std::ostream* Diagnostics_ = nullptr;
    std::string Stage_;
    TExecStageId ExecStageId_ = InvalidExecStageId;
    std::vector<TGeneratedKernel>* Sink_ = nullptr;
    bool BindNow_ = true;
    std::string JitCacheDir_;
    EKernelBackend Backend_ = EKernelBackend::Llvm;
    NKernel::TAnnotationContext Annotation_;
    std::shared_ptr<TRuntimeContext> RuntimeContext_;
    NQumir::TLLVMRunnerOptions Opts_;
};

// Bind a project or aggregate-hash kernel from its slot and plain-data
// parameters; CompileProject and CompileAggregateHash end with these calls.
TKernelCompiler::TProjectDispatch BindProject(
    std::shared_ptr<TKernelSlot> slot,
    std::shared_ptr<TRuntimeContext> runtime);

TKernelCompiler::TAggregateHashDispatch BindAggregateHash(
    std::shared_ptr<TKernelSlot> slot,
    std::vector<int64_t> keyColumns);

// Bind a sort, top-sort or heap top-k kernel from its slot; the Compile*
// functions end with these calls. BindSortRadixComposite also binds the
// nullable sort and the window kernel.
TKernelCompiler::TSortRadixCompositeDispatch BindSortRadixComposite(
    std::shared_ptr<TKernelSlot> slot);

TKernelCompiler::TWindowRangeDispatch BindWindowRange(
    std::shared_ptr<TKernelSlot> slot);

TKernelCompiler::TWindowTopDispatch BindWindowTop(
    std::shared_ptr<TKernelSlot> slot);

TKernelCompiler::TTopSortDispatch BindTopSort(
    std::shared_ptr<TKernelSlot> slot);

TKernelCompiler::THeapTopKDispatch BindHeapTopK(
    std::shared_ptr<TKernelSlot> slot);

} // namespace NQdb
