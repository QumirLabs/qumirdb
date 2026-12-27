#pragma once

#include <qdb/exec/instrumentation/operator.h>
#include <qdb/exec/plan_data.h>
#include <qdb/io/io_fwd.h>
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

// The sort stage program (kernel/state/sort.oz). Its Run slot sorts packed row
// ids by `keys` and gathers a slice of them into a kernel-owned rowset of
// `inputType`; with `top` the Update slot merges a batch into the kept rows and
// the Select slot moves a batch's first rows to the front through a heap.
// Throws on an unsupported key/output type.
NQumir::NAst::TExprPtr BuildSortProgramAst(
    NKernel::TQueryModules& modules,
    const std::vector<TSortRadixKeyInput>& keys,
    const NQumir::NAst::TStructType& inputType,
    bool top);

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

// Window program: the stage entries window_create and window_execute over
// kernel/state/window.oz, and its Run slot window_run, which sorts the packed
// TRowId permutation by `keys` and materializes a kernel-owned TRowSet whose
// columns are the input columns (in sorted order) followed by one computed
// column per window function. A topFunc ("rank" or "row_number") adds the Top
// slot window_top for a window that keeps its top K.
NQumir::NAst::TExprPtr BuildWindowProgramAst(
    NKernel::TQueryModules& modules,
    const std::vector<TSortRadixKeyInput>& keys,
    const NQumir::NAst::TStructType& inputType,
    const std::vector<TSortRadixKeyInput>& partitionKeys,
    const std::vector<TSortRadixKeyInput>& orderKeys,
    const std::vector<TWindowFuncInput>& funcs,
    bool rangeEntries = false,
    std::string_view topFunc = {});

// A compiled aggregate stage: its slot and the plain data of its table.
// The two aggregate programs of a grouping-sets kernel: Sets aggregates the
// input rows of a set, Merge folds the groups of its superset. Both carry the
// kernel's index.
struct TGroupingSetsKernels {
    TAggregateKernelMeta Sets;
    TAggregateKernelMeta Merge;
    std::shared_ptr<TKernelSlot> Slot;
};

// A step of a pipeline kernel (kernel/state/pipeline.oz) and the kernel spec of
// its entry point.
enum class EPipelineStepKind {
    Filter,
    Project,
};

struct TPipelineStepSpec {
    EPipelineStepKind Kind = EPipelineStepKind::Filter;
    const NKernel::TOperatorKernelSpec* Spec = nullptr;
};

// The sink of a pipeline kernel: an aggregate, the partial phase of a grouped
// cascade, whose tail is the project PassThrough hands rows through with (none
// when null), or a final aggregate per HOP window that takes watermarks.
enum class EPipelineSinkKind {
    Aggregate,
    PartialAggregate,
    WindowedAggregate,
};

struct TPipelineSinkSpec {
    EPipelineSinkKind Kind = EPipelineSinkKind::Aggregate;
    const NKernel::TOperatorKernelSpec* Spec = nullptr;
    const NKernel::TOperatorKernelSpec* PassThrough = nullptr;
};

// A compiled pipeline, and the table data of its sink.
struct TPipelineKernel {
    TGeneratedKernel Kernel;
    std::optional<TAggregateKernelMeta> Sink;
};

// The compiled hash join stage of the kernel ABI (kernel/state/join.oz): its
// slot and the plain data of its words (JoinStageWords).
struct TJoinKernels : TJoinKernelMeta {
    std::shared_ptr<TKernelSlot> Slot;
};

// The compiled row join stage of the kernel ABI (kernel/state/row_join.oz): its
// slot and the plain data of its words (RowJoinStageWords).
struct TRowJoinKernels : TRowJoinKernelMeta {
    std::shared_ptr<TKernelSlot> Slot;
};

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

    // Hashes the group keys of a batch, one uint64 per row.
    struct TAggregateHashDispatch {
        bool operator()(TRowSet* batch, uint64_t* hashes) const;

        std::shared_ptr<TKernelSlot> Slot;
        std::vector<int64_t> KeyColumns;
        // Index of the hash kernel in the sink (0 without a sink).
        uint32_t Kernel = 0;
    };

    // The range-scheme entries of a window program (wiki Window-parallelism),
    // after its stage entries.
    struct TWindowRangeDispatch {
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

    // The entries of a HOP program, which a HOP task calls for what a view of its
    // batch cannot share.
    struct THopDispatch {
        void FillWindowStart(char* out, int64_t rows, uint64_t start) const;
        // Returns the number of rows that are selected and have a time. When there are
        // some and they are not the whole batch in time order, `output` becomes a kernel-owned
        // rowset of them, stably sorted by time, without Selection; otherwise it is untouched.
        int64_t Sort(TRowSet* input, TRowSet* output) const;
        void RebaseStringOffsets(const void* offsets, int64_t width, int64_t rows, char* out) const;

        explicit operator bool() const
        {
            return Slot != nullptr;
        }

        std::shared_ptr<TKernelSlot> Slot;
        // Index of the kernel in the sink (0 without a sink).
        uint32_t Kernel = 0;
    };

    std::shared_ptr<TKernelSlot> CompileInstrumentation();

    // Compiles the HOP program of rows of `inputType` whose time is column
    // `timeColumn`, an integer, a DATE or a TIMESTAMP. Raises TError on another
    // time type or on a column the row-id materializer cannot gather.
    THopDispatch CompileHop(const NQumir::NAst::TStructType& inputType, int32_t timeColumn);

    // Compiles a pipeline kernel (kernel/state/pipeline.oz): the steps in order,
    // then the sink when not null. A filter step writes the selection of its
    // spec's predicate; a project step computes the (non-ident) projections of
    // its spec, each cast to the inferred type of the spec's output field (see
    // AnnotateExprType). An aggregate sink's arguments may be integer, f64 or
    // BinInt, String for MIN/MAX; count(*) has none. Unsupported function/type
    // pairs raise TError. Entries 0 and 1 follow TKernelCreateFn and
    // TKernelExecuteFn.
    TPipelineKernel CompilePipeline(
        const std::vector<TPipelineStepSpec>& steps, const TPipelineSinkSpec* sink = nullptr);

    // Entry points follow RuntimeFilterKernelEntrypoints.
    TGeneratedKernel CompileRuntimeFilter();

    // Compiles the sort stage kernel (BuildSortProgramAst); a top-sort with
    // `top`. Its entries follow TKernelCreateFn and TKernelExecuteFn.
    TGeneratedKernel CompileSort(
        const std::vector<TSortRadixKeyInput>& keys,
        const NQumir::NAst::TStructType& inputType,
        bool top);

    // Window stage kernel (kernel/state/window.oz): sorts by `keys` (partition
    // ++ order), then materializes input columns followed by one column per
    // window function. With rangeEntries the program also has the
    // TWindowRangeDispatch entries; a topFunc keeps the top K (not both).
    TGeneratedKernel CompileWindow(
        const std::vector<TSortRadixKeyInput>& keys,
        const NQumir::NAst::TStructType& inputType,
        const std::vector<TSortRadixKeyInput>& partitionKeys,
        const std::vector<TSortRadixKeyInput>& orderKeys,
        const std::vector<TWindowFuncInput>& funcs,
        bool rangeEntries = false,
        std::string_view topFunc = {});

    // Compiles a grouping-sets stage (kernel/state/aggregate.oz) from the
    // aggregates of a set's input rows (`spec`) and of its superset's groups
    // (`mergeSpec`). Entries 0 and 1 follow TKernelCreateFn and
    // TKernelExecuteFn.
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

    // Compiles the keyless nested-loop join stage described by `spec`
    // (kernel/state/cross_join.oz). Its entries follow TKernelCreateFn and
    // TKernelExecuteFn.
    TGeneratedKernel CompileCrossJoin(
        const NKernel::TOperatorKernelSpec& spec);

    // Compiles rowset-wide hash helpers for the join keys described by `spec`.
    // Each dispatch fills one uint64 hash per selected input row; the slots of
    // unselected rows are not written and must not be read. With keyRanges,
    // the kernel also has the key-range entry of a runtime filter's build lanes.
    TJoinHashKernels CompileJoinHash(
        const NKernel::TOperatorKernelSpec& spec, bool keyRanges = false);

    // Same rh_hash generator as an aggregate sink's own table, for shuffling.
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
    // and aggregate_finalize. `stage` prefixes the entries the printed spec names.
    struct TAggregateProgram {
        NQumir::NAst::TExprPtr Ast;
        TAggregateKernelMeta Meta;
    };
    TAggregateProgram BuildAggregateProgram(
        const NKernel::TOperatorKernelSpec& spec, const std::string& stage);

    // The entry point of a filter step (GenFilterKernelAst) or a project step
    // (GenProjectKernelAst).
    NQumir::NAst::TExprPtr BuildFilterProgram(const NKernel::TOperatorKernelSpec& spec);
    NQumir::NAst::TExprPtr BuildProjectProgram(const NKernel::TOperatorKernelSpec& spec);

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

// Bind an aggregate-hash kernel from its slot and plain-data parameters;
// CompileAggregateHash ends with this call.
TKernelCompiler::TAggregateHashDispatch BindAggregateHash(
    std::shared_ptr<TKernelSlot> slot,
    std::vector<int64_t> keyColumns);

TKernelCompiler::TWindowRangeDispatch BindWindowRange(
    std::shared_ptr<TKernelSlot> slot);

TKernelCompiler::THopDispatch BindHop(
    std::shared_ptr<TKernelSlot> slot);

} // namespace NQdb
