#include <qdb/kernel/compiler.h>
#include <qdb/kernel/annotate_type.h>
#include <qdb/kernel/builder.h>
#include <qdb/kernel/column_value.h>
#include <qdb/kernel/finalize.h>
#include <qdb/kernel/finalize_fused.h>
#include <qdb/plan/clone_expr.h>
#include <qdb/plan/types/date.h>
#include <qdb/plan/types/decimal.h>
#include <qdb/plan/types/dict_string.h>
#include <qdb/plan/types/nullable.h>
#include <qdb/plan/types/type_text.h>
#include <qdb/kernel/aggregate_key.h>
#include <qdb/kernel/gen.h>
#include <qdb/kernel/join_gen.h>
#include <qdb/kernel/join_key.h>
#include <qdb/kernel/lib.h>
#include <qdb/kernel/query_modules.h>
#include <qdb/kernel/spec.h>
#include <qdb/io/row_layouts.h>
#include <qdb/exec/runtime_context.h>
#include <qdb/exec/runtime_filter.h>
#include <qdb/exec/instrumentation/operator.h>
#include <qdb/modules/qumirdb.h>
#include <qdb/modules/qumirdb_runtime.h>
#include <qdb/utils/module_path.h>

#include <qumir/error.h>
#include <qumir/parser/core/printer.h>

#include <algorithm>
#include <array>
#include <span>
#include <stdexcept>
#include <unordered_map>
#include <vector>

namespace NQdb {

namespace {

using NQumir::NRegistry::QumirDbNamedType;

void PrintKernelAst(
    std::ostream* out,
    const std::string& nodeName,
    const NQumir::NAst::TExprPtr& ast)
{
    if (!out) {
        return;
    }
    *out << "\n========== RUNTIME NODE: " << nodeName << " ==========\n"
         << "----- AST -----\n";
    NQumir::NAst::NCore::PrintAst(*out, ast);
    *out << "\n----- IR / LLVM -----\n";
}

void FinishKernelDiagnostics(std::ostream* out) {
    if (out) {
        *out << "========== END RUNTIME NODE ==========\n";
    }
}

NQumir::NAst::TExprPtr ClonePredicate(
    const NQumir::NAst::TExprPtr& predicate)
{
    return CloneExpr(predicate);
}

// A join residual prepared for the generated jt_residual_filter or
// jr_residual, which read the inner join row (left fields ++ right fields,
// split at LeftFieldCount). Predicate is null when the join has no residual.
struct TJoinResidual {
    NQumir::NAst::TExprPtr Predicate;
    NQumir::NAst::TTypePtr InnerType = nullptr;
    size_t LeftFieldCount = 0;

    const NQumir::NAst::TStructType* Inner() const {
        return static_cast<const NQumir::NAst::TStructType*>(InnerType);
    }
};

TJoinResidual PrepareJoinResidual(
    NQumir::NAst::TTypeFactory& types,
    const NKernel::TOperatorKernelSpec& spec,
    const NKernel::TAnnotationContext& annotation,
    const std::string& kernel)
{
    using namespace NQumir::NAst;
    if (spec.Expressions.empty()) {
        return {};
    }
    auto innerOutput = ComputeJoinOutputType(
        types, spec.InputSchemas[0], spec.InputSchemas[1], EJoinType::Inner);
    if (!innerOutput) {
        throw NQumir::TError(
            kernel + ": residual filter: " + innerOutput.error().ToString());
    }
    const auto* innerType = static_cast<const TStructType*>(*innerOutput);
    return TJoinResidual{
        .Predicate = NKernel::ExpandKernelPredicate(
            types, ClonePredicate(spec.Expressions[0]), *innerType, annotation).first,
        .InnerType = *innerOutput,
        .LeftFieldCount =
            static_cast<const TStructType*>(spec.InputSchemas[0])->Fields.size(),
    };
}

// Replaces the library's always-true residual `name` with the generated one,
// keeping its position before the helpers that call it.
void ReplaceDefaultResidual(
    std::vector<NQumir::NAst::TExprPtr>& library,
    const std::string& name,
    NQumir::NAst::TExprPtr generated)
{
    for (auto& f : library) {
        auto fun = NQumir::NAst::TMaybeNode<NQumir::NAst::TFunDecl>(f);
        if (fun && fun.Cast()->Name == name) {
            f = std::move(generated);
            return;
        }
    }
}

// The default jt_residual_filter is join_residual_default.oz.
void InjectJoinResidualFilter(
    NQumir::NAst::TTypeFactory& types,
    std::vector<NQumir::NAst::TExprPtr>& library,
    const NQumir::NAst::TExprPtr& predicate,
    const NQumir::NAst::TStructType& innerType,
    size_t leftFieldCount,
    const NQumir::NAst::TTypePtr& columnType,
    const NQumir::NAst::TTypePtr& rowSetType,
    const NQumir::NAst::TTypePtr& stringViewType)
{
    ReplaceDefaultResidual(library, "jt_residual_filter", NKernel::GenJoinResidualFilterAst(
        types, predicate, innerType, leftFieldCount, columnType, rowSetType, stringViewType));
}

} // namespace

void EnsureQumirDbUse(const NQumir::NAst::TExprPtr& ast) {
    using namespace NQumir::NAst;
    auto block = TMaybeNode<TBlockExpr>(ast);
    if (!block) {
        return;
    }
    for (const auto& stmt : block.Cast()->Stmts) {
        auto use = TMaybeNode<TUseExpr>(stmt);
        if (use && use.Cast()->ModuleName == "qumirdb") {
            return;
        }
    }
    block.Cast()->Stmts.insert(
        block.Cast()->Stmts.begin(),
        NQumir::MakeIntrusive<TUseExpr>(NQumir::TLocation{}, "qumirdb"));
}

std::expected<NQumir::NFrontend::TComposeResult, NQumir::TError> ComposeKernelProgram(
    NKernel::TQueryModules& modules,
    NQumir::NFrontend::TComposeResult program)
{
    using namespace NQumir::NAst;
    EnsureQumirDbUse(program.Ast);
    NQumir::NFrontend::TSourceModuleLoader loader(modules.Types());
    if (auto loaded = modules.Load(loader, NUtils::ModuleFile("qumirdb.oz")); !loaded) {
        return std::unexpected(loaded.error());
    }
    auto composed = NQumir::NFrontend::LoadAndCompose(
        loader, program.Ast, program.Pragmas, /*cloneSourceModules*/ true);
    if (!composed) {
        return std::unexpected(composed.error());
    }
    std::erase_if(TMaybeNode<TBlockExpr>(composed->Ast).Cast()->Stmts, [](const TExprPtr& stmt) {
        auto use = TMaybeNode<TUseExpr>(stmt);
        return use && use.Cast()->Resolved;
    });
    composed->LlvmBitcode.insert(
        composed->LlvmBitcode.end(), program.LlvmBitcode.begin(), program.LlvmBitcode.end());
    return composed;
}

namespace {

// Composes the program with qumirdb.oz and hands it to `compile`, which returns an expected;
// a compose error becomes its error.
template <class TCompile>
auto CompileComposed(
    NKernel::TQueryModules& modules,
    NQumir::NFrontend::TComposeResult program,
    TCompile&& compile)
{
    using TResult = std::invoke_result_t<TCompile, NQumir::NFrontend::TComposeResult>;
    auto composed = ComposeKernelProgram(modules, std::move(program));
    if (!composed) {
        return TResult(std::unexpected(std::move(composed.error())));
    }
    return compile(std::move(*composed));
}

} // namespace

std::expected<std::unordered_map<std::string, void*>, NQumir::TError> CompileKernelAst(
    NQumir::TLLVMRunner& runner,
    NKernel::TQueryModules& modules,
    NQumir::NFrontend::TComposeResult program,
    const std::vector<std::string>& entryNames)
{
    using TResult = std::expected<std::unordered_map<std::string, void*>, NQumir::TError>;
    NQumir::NRegistry::EnsureQumirDbRuntimeSymbolsLinked();
    return CompileComposed(
        modules, std::move(program), [&](NQumir::NFrontend::TComposeResult composed) -> TResult {
            // The runner reports a failure as an empty result and an error text.
            std::string error;
            auto fns = runner.CompileKernelAst(std::move(composed), entryNames, &error);
            if (fns.empty() && !error.empty()) {
                return std::unexpected(NQumir::TError(error));
            }
            return fns;
        });
}

namespace {
constexpr const char* CacheSchemaVersion = "v1";
// Bump when the generated key helpers or the .oz kernel libraries change.
// The row join table adds join_rows.oz and the lookup-key equality overload.
// Join dispatch entrypoints take the residual's string arena.
// qumirdb.oz gains upper and lower, which map strings in blocks of 16 bytes.
// The row join table pads the unmatched probe rows of an outer join.
// Semi and anti joins can build their left side and mark its rows.
// The row table moves to kernel/row_table.oz under row names.
// The aggregate table gains the row layout; HashTable embeds it.
// HashTable counts the rebuilds of the row layout for instrumentation.
// Decimal and i128 keys are aligned to 16 bytes in key layouts.
// qumirdb.oz gains qdb_decimal_mul (decimal * decimal).
// qumir aligns a struct field that holds an i128 to 16 (QumirLabs/qumir#169).
// qumirdb.oz stores DECIMAL(p <= 18) in i64 and checks its range (qdb_decimal64_*).
// Hash and compare f32 keys by their canonical 32-bit bits.
// radix.oz gains qumir_radix_key(f32).
// row_group_interval.oz gains f32 operand intervals.
// qumirdb.oz gains the sorted-table lookups of long IN lists (qdb_in_sorted_*).
// qdb_decimal_from_f32 returns right after an overflow, which returns while row errors are deferred.
// qumir_radix_key maps every NaN above +inf and -0 to +0; sort comparators order NaN the same way.
// sort_rowids.oz gains sort_float_rowids, which sorts (key, row id) pairs.
// sort_fixed_rowids sorts (key, row id) arrays for every fixed-width key; sort_float_rowids goes.
// sort_fixed_rowids keeps keys of at most 32 bits in u32 arrays.
// join_rows.oz: jr_probe_candidates takes an on_match action (ERowJoinMatch).
// TColumn grows to 56 bytes with the dictionary of a DictString column.
// qumirdb.oz gains qdb_dict_hash and qdb_dict_eq; aggregate keys read DictString codes.
// join_rows.oz: jr_match_chain decides a key match by the residual (jr_residual).
// filter.oz builds the filter view; owner records end with the taken inputs.
// qumirdb.oz gains the owner-record helpers (qdb_rowset_*) and qdb_mask_bytes; buffer
// indices count from 0.
// qdb_rowset_init nulls the buffers of the owner record until qdb_rowset_own sets them.
// filter.oz decodes its words once, at create (FilterState.Kept, Indices).
// state/sum_runs.oz runs the partial sums over adjacent keys; their entry is sum_runs_entry.
// state/project.oz runs the project stage; qumirdb.oz gains qdb_row_errors_begin/end and
// qdb_string_copy_bytes.
// The window stage runs on kernel/state/window.oz; its run and top entries are slots.
// qumirdb.oz gains qdb_rowset_free, which fails on a rowset with taken inputs (qdb_kernel_fail).
// state/join.oz drives the hash join; join_mark.oz goes.
// qumirdb.oz gains qdb_alloc_zeroed, which replaces the zeroing allocators of project.oz and join.oz.
// state/aggregate.oz runs the plain, grouping-sets and partial aggregates over their table programs.
// qumirdb.oz gains qdb_kernel_prefer_input; state/join.oz asks with it while it builds both sides.
// heap.oz and radix.oz lose the functions only tests called; sort_strings.oz and top_sort.oz go.
// state/join.oz gives back a side's batches once no unmatched row to come reads them.
// state/cross_join.oz drives the nested-loop join; qumirdb.oz gains JoinStore and the qdb_join_*
// helpers of the batches a join keeps.
// state/row_join.oz drives the row join.
// qdb_sv_sv_eq compares the sizes before the bytes.
// Row join build rows own their strings in the owned arena; row_join.oz keeps no build batch.
// state/pipeline.oz runs filters, projects and an aggregate sink in one kernel; filter.oz and
// project.oz go; the partial aggregate's pass-through becomes the pipeline's tail;
// qumirdb.oz gains qdb_observe_step.
// A project step evaluates only the selected rows; its words lose the selected-only flag,
// and the filter entry returns the rows it keeps.
// The project step leaves the slots of dropped rows unset instead of zeroed.
// aht_init takes the empty key of an aggregate without keys.
// A pipeline rebases the string offsets of the rows it hands through mid-batch.
// The hash batch kernels run a loop of their own for a batch without a selection.
// qumirdb.oz gains qdb_dict_entry, qdb_dict_size and qdb_dict_test (dictionary tables).
// StringDictionary trades Unique for the interned Codes; qumirdb.oz gains DictKey and
// qdb_dict_code, string_ops.oz the DictKey qdb_string_hash.
// qumirdb.oz gains qdb_dict_byte.
// A pipeline step fills its dictionary tables once per input batch (Prepare, Tables).
// runtime_filter.oz: one register-blocked Bloom filter; rf_exact_* and the vector probe go.
// rf_publish folds the Bloom down to its keys (rf_bloom_fold) while it is larger than CacheWords,
// and leaves its size in BloomWords.
// sort_string_rowids sorts by 7-byte chunk keys, the first chunk first; the prefix pairs and their
// merge tie-break go, and sr_sort_compare starts past the bytes known equal.
// A pipeline always runs in windows into an aggregate or the output, which packs the rows of a
// batch; qumirdb.oz loses OwnedBuffers and qdb_rowset_from_view.
// A pipeline reads the windows of a batch of the scan its task runs (qdb_batch_windowed,
// qdb_batch_window); qdb_observe_step counts the scan as step -1.
// qdb_rowset_begin zeroes the columns it hands out; qdb_alloc_zeroed is cacheable.
// TRowSet starts with ColumnCount and RowCount, then Columns.
// Stage kernels gain entry 2, <op>_flush, which takes a watermark (EKernelFlush), and the window
// range entries move to 3-5; qdb_partial_aggregate_flush becomes qdb_partial_aggregate_emit.
// Op 1 of aggregate_dispatch folds the rows from its arg on; state/aggregate.oz gains the windowed
// final aggregate (qdb_windowed_aggregate_*), whose flush takes a watermark.
// The windowed aggregate reports the table of each window, by an id a closed window hands on.
// hop_compact becomes hop_sort, which also sorts a batch out of time order; hop.oz gains hop_scan_rows.
// The windowed aggregate's late row is no longer a broken invariant: its error names an idle partition.
// radix_sort_indices loses its key_bits and desc parameters.
// The windowed aggregate takes the stream's `late` as word 2 and drops the rows of a closed window;
// qumirdb.oz gains qdb_kernel_late_window_rows, which counts them with drop and raises a query error with fail.
// A row table entry holds the row pointer above the salt, not below it.
// The windowed aggregate passes its bound on after the windows it closes, and reports each one to
// qdb_kernel_window_closed, which qumirdb.oz gains.
// A lane of a partial aggregate stops as soon as its groups are too many for the whole sample, and
// counts the rows a filter kept; qumirdb.oz takes qdb_selected_rows from state/pipeline.oz.
constexpr const char* KernelLibVersion = "124";
} // namespace

std::expected<NQumir::NCodeGen::TLlvmRunner::TLinkedModule, NQumir::TError> CompileKernelAstCached(
    NQumir::TLLVMRunner& runner,
    NKernel::TQueryModules& modules,
    NQumir::NAst::TExprPtr ast,
    const std::vector<std::string>& entryNames,
    const std::string& cacheDir)
{
    using TResult = std::expected<NQumir::NCodeGen::TLlvmRunner::TLinkedModule, NQumir::TError>;
    NQumir::NRegistry::EnsureQumirDbRuntimeSymbolsLinked();
    return CompileComposed(
        modules, {.Ast = std::move(ast)}, [&](NQumir::NFrontend::TComposeResult composed) -> TResult {
            std::string error;
            auto linked = runner.CompileFusedKernelsCached(
                std::move(composed.Ast),
                entryNames,
                cacheDir,
                CacheSchemaVersion,
                KernelLibVersion,
                &error);
            if (linked.Entries.empty() && !error.empty()) {
                return std::unexpected(NQumir::TError(error));
            }
            return linked;
        });
}

std::shared_ptr<TKernelSlot> TKernelCompiler::CompileInstrumentation() {
    auto& types = *Types_;
    return EmitInstrumentation().Slot;
}

TGeneratedKernel TKernelCompiler::EmitInstrumentation() {
    auto library = Annotation_.Modules->KernelLibrary(".", "instrumentation.oz");
    if (!library) {
        throw library.error();
    }
    auto ast = NKernel::NOz::Block(std::move(*library));
    return EmitKernel("instrumentation", {"qdb_instrumentation_rows", "qdb_instrumentation_hash"},
        std::move(ast));
}

TGeneratedKernel TKernelCompiler::EmitKernel(
    std::string name,
    std::vector<std::string> entrypoints,
    NQumir::NAst::TExprPtr ast)
{
    NKernel::EraseTemporalTypes(*Types_, ast);
    TGeneratedKernel kernel{
        .Name = std::move(name),
        .Stage = Stage_,
        .ExecStageId = ExecStageId_,
        .Entrypoints = std::move(entrypoints),
        .Ast = std::move(ast),
        .RuntimeContext = RuntimeContext_,
        .Slot = std::make_shared<TKernelSlot>(),
    };
    kernel.Slot->Fns.resize(kernel.Entrypoints.size(), nullptr);
    if (Sink_) {
        kernel.Index = static_cast<uint32_t>(Sink_->size());
        Sink_->push_back(kernel);
    }
    if (BindNow_) {
        FinalizeKernels(
            std::span(&kernel, 1), Types_, Annotation_, Backend_, Diagnostics_, JitCacheDir_);
    }
    return kernel;
}

NQumir::TLLVMRunnerOptions KernelRunnerOptions() {
    NQumir::TLLVMRunnerOptions opts;
    opts.CoreInput = true;
    opts.ResolveCoreInput = true;
    opts.AllowOverloads = true;
    // TODO: Fix definite-assignment performance on large fused ASTs and re-enable it.
    opts.RunDefiniteAssignment = false;
    opts.OptLevel = 3;
    opts.ModuleFiles = {NUtils::ModuleFile("qumirdb.oz")};
    return opts;
}

std::expected<std::string, NQumir::TError> CompileKernelAstToObject(
    NQumir::TLLVMRunner& runner,
    NKernel::TQueryModules& modules,
    NQumir::NFrontend::TComposeResult program,
    const std::vector<std::string>& entryNames)
{
    using TResult = std::expected<std::string, NQumir::TError>;
    return CompileComposed(
        modules, std::move(program), [&](NQumir::NFrontend::TComposeResult composed) -> TResult {
            std::string error;
            auto object = runner.CompileKernelAstToObject(std::move(composed), entryNames, &error);
            if (!object) {
                return std::unexpected(NQumir::TError(error));
            }
            return std::move(*object);
        });
}

std::expected<NQumir::TLLVMRunner::TCachedObjectModule, NQumir::TError>
CompileKernelAstToObjectsCached(
    NQumir::TLLVMRunner& runner,
    NKernel::TQueryModules& modules,
    NQumir::NAst::TExprPtr ast,
    const std::vector<std::string>& entryNames,
    const std::string& cacheDir)
{
    using TResult = std::expected<NQumir::TLLVMRunner::TCachedObjectModule, NQumir::TError>;
    return CompileComposed(
        modules, {.Ast = std::move(ast)}, [&](NQumir::NFrontend::TComposeResult composed) -> TResult {
            std::string error;
            auto object = runner.CompileFusedKernelsToObjectsCached(
                std::move(composed.Ast),
                entryNames,
                cacheDir,
                CacheSchemaVersion,
                KernelLibVersion,
                &error);
            if (!object) {
                return std::unexpected(NQumir::TError(error));
            }
            return std::move(*object);
        });
}

TRowIdSort RowIdSortOf(const TValueType& value)
{
    using EKind = TRowIdSort::EKind;
    if (value.Kind == EValueKind::String) {
        // Chunk keys, their scatter copy, the scattered row ids and the stack of runs.
        return {.Kind = EKind::String, .WorkSlots = 4};
    }
    if (value.Kind == EValueKind::Bool) {
        return {.Kind = EKind::Bool, .WorkSlots = 1};
    }
    if (value.Width == 16) {
        return {.Kind = EKind::BinInt, .WorkSlots = 1};
    }
    // Two key arrays and the scattered row ids; two u32 key arrays share a slot.
    if (value.Width <= 4) {
        return {.Kind = EKind::Fixed, .KeyBytes = 4, .WorkSlots = 2};
    }
    return {.Kind = EKind::Fixed, .KeyBytes = 8, .WorkSlots = 3};
}

namespace {


NQumir::NAst::TTypePtr SortCoreType(NQumir::NAst::TTypeFactory& types, const NQumir::NAst::TTypePtr& type) {
    using namespace NQumir::NAst;
    auto valueType = PhysicalValueType(types, type);
    if (auto integer = MaybeIntegerType(valueType)) {
        return types.MakeInteger(integer.Cast()->Width);
    }
    if (auto floating = TMaybeType<TFloatType>(valueType)) {
        return types.MakeFloat(floating.Cast()->Width);
    }
    return nullptr;
}

int64_t SortRadixKeyBits(NQumir::NAst::TTypeFactory& types, const NQumir::NAst::TTypePtr& type) {
    using namespace NQumir::NAst;
    auto valueType = PhysicalValueType(types, type);
    if (auto integer = MaybeIntegerType(valueType)) {
        return integer.Cast()->BitWidth();
    }
    if (auto floating = TMaybeType<TFloatType>(valueType)) {
        return floating.Cast()->BitWidth();
    }
    if (TMaybeType<TBoolType>(valueType)) {
        return 8;
    }
    return 0;
}

bool SortKeyIsString(const NQumir::NAst::TTypePtr& type) {
    using namespace NQumir::NAst;
    return static_cast<bool>(TMaybeType<TStringType>(
        UnwrapNamedValueType(UnwrapNullableType(type))));
}

bool SortKeyIsBool(const NQumir::NAst::TTypePtr& type) {
    using namespace NQumir::NAst;
    return static_cast<bool>(TMaybeType<TBoolType>(
        UnwrapNamedValueType(UnwrapNullableType(type))));
}

bool SortValueIsBinInt(const NQumir::NAst::TTypePtr& type) {
    return HasBinIntLayout(type);
}

// The kernel type a decimal window argument is loaded as: BinInt, or the i64 of a
// decimal stored in i64.
NQumir::NAst::TTypePtr WindowDecimalArgType(NQumir::NAst::TTypeFactory& types, const NQumir::NAst::TTypePtr& type) {
    return HasBinIntLayout(type)
        ? BinIntStorageType(types)
        : PhysicalValueType(types, type);
}

bool SortValueIsInteger(NQumir::NAst::TTypeFactory& types, const NQumir::NAst::TTypePtr& type) {
    using namespace NQumir::NAst;
    const auto valueType = PhysicalValueType(types, type);
    return static_cast<bool>(MaybeIntegerType(valueType));
}

NQumir::NAst::TExprPtr Int64Literal(NQumir::NAst::TTypeFactory& types, int64_t value) {
    auto expr = NKernel::NOz::Int(types, value);
    expr->Type = types.MakeInteger();
    return expr;
}

NQumir::NAst::TTypePtr Ptr(NQumir::NAst::TTypeFactory& types, NQumir::NAst::TTypePtr type) {
    return types.MakePointer(std::move(type));
}

NQumir::NAst::TExprPtr Cast(
    NQumir::NAst::TExprPtr expr,
    NQumir::NAst::TTypePtr type)
{
    return NQumir::MakeIntrusive<NQumir::NAst::TCastExpr>(
        NQumir::TLocation{}, std::move(expr), std::move(type));
}

NQumir::NAst::TExprPtr BuildRowIdSortCall(
    NQumir::NAst::TTypeFactory& types,
    const TSortRadixKeyInput& key,
    bool nullable,
    NQumir::NAst::TExprPtr desc,
    NQumir::NAst::TExprPtr nullsFirst,
    std::string storeName)
{
    using namespace NQumir::NAst;
    namespace Oz = NKernel::NOz;
    using EKind = TRowIdSort::EKind;

    const auto value = ValueTypeOf(key.Type);
    if (!value) {
        throw NQumir::TError("sort: unsupported key type " + SqlTypeName(key.Type));
    }
    const auto sort = RowIdSortOf(*value);
    auto columnIndex = Int64Literal(types, key.ColumnIndex);
    auto ptrU64 = Ptr(types, types.MakeInteger(TIntegerType::U64));

    if (sort.Kind == EKind::String) {
        std::vector<TExprPtr> args{
            Oz::Ident(storeName),
            std::move(columnIndex),
            Oz::Ident("row_ids"),
            Cast(Oz::Ident("work"), ptrU64),
            Oz::Ident("counts"),
            Oz::Ident("n"),
            std::move(desc),
        };
        if (nullable) {
            args.push_back(std::move(nullsFirst));
        }
        return Oz::Call(
            nullable ? "sort_string_rowids_nullable" : "sort_string_rowids",
            std::move(args));
    }
    if (sort.Kind == EKind::Bool) {
        std::vector<TExprPtr> args{
            Oz::Ident(storeName),
            std::move(columnIndex),
            Oz::Ident("row_ids"),
            Oz::Ident("work"),
            Oz::Ident("counts"),
            Oz::Ident("n"),
            std::move(desc),
        };
        if (nullable) {
            args.push_back(std::move(nullsFirst));
        }
        return Oz::Call(
            nullable ? "sort_bool_rowids_nullable" : "sort_bool_rowids",
            std::move(args));
    }

    if (sort.Kind == EKind::BinInt) {
        // 128-bit decimal: two-word radix (Lo then Hi) inside sort_binint_rowids.
        std::vector<TExprPtr> args{
            Oz::Ident(storeName),
            std::move(columnIndex),
            Oz::Ident("row_ids"),
            Oz::Ident("work"),
            Oz::Ident("counts"),
            Oz::Ident("n"),
            std::move(desc),
        };
        if (nullable) {
            args.push_back(std::move(nullsFirst));
        }
        return Oz::Call(
            nullable ? "sort_binint_rowids_nullable" : "sort_binint_rowids",
            std::move(args));
    }

    auto coreType = SortCoreType(types, key.Type);
    const int64_t keyBits = SortRadixKeyBits(types, key.Type);
    if (!coreType || keyBits == 0) {
        throw NQumir::TError("sort: unsupported key type " + SqlTypeName(key.Type));
    }
    std::vector<TExprPtr> args{
        Oz::Ident(storeName),
        std::move(columnIndex),
        Oz::Ident("row_ids"),
        Cast(Oz::Ident("work"), ptrU64),
        Oz::Ident("counts"),
        Oz::Ident("n"),
        Int64Literal(types, keyBits),
        std::move(desc),
    };
    if (nullable) {
        args.push_back(std::move(nullsFirst));
    }
    args.push_back(Cast(Int64Literal(types, 0), Ptr(types, std::move(coreType))));
    const auto keyType = types.MakeInteger(sort.KeyBytes == 4 ? TIntegerType::U32 : TIntegerType::U64);
    args.push_back(Cast(Int64Literal(types, 0), Ptr(types, keyType)));
    args.push_back(Int64Literal(types, sort.KeyBytes));
    return Oz::Call(
        nullable ? "sort_fixed_rowids_nullable" : "sort_fixed_rowids",
        std::move(args));
}

NQumir::NAst::TExprPtr Field(
    NQumir::NAst::TExprPtr object,
    std::string field)
{
    return NQumir::MakeIntrusive<NQumir::NAst::TFieldAccessExpr>(
        NQumir::TLocation{}, std::move(object), std::move(field));
}

NQumir::NAst::TExprPtr Unary(
    std::string op,
    NQumir::NAst::TExprPtr value)
{
    return NQumir::MakeIntrusive<NQumir::NAst::TUnaryExpr>(
        NQumir::TLocation{}, NQumir::NAst::TOperator(op), std::move(value));
}

NQumir::NAst::TExprPtr ArrayAssign(
    std::string name,
    NQumir::NAst::TExprPtr index,
    NQumir::NAst::TExprPtr value)
{
    std::vector<NQumir::NAst::TExprPtr> indices;
    indices.push_back(std::move(index));
    return NQumir::MakeIntrusive<NQumir::NAst::TArrayAssignExpr>(
        NQumir::TLocation{}, std::move(name), std::move(indices), std::move(value));
}

NQumir::NAst::TExprPtr TypedInt(
    NQumir::NAst::TTypeFactory& types,
    int64_t value,
    NQumir::NAst::TTypePtr type)
{
    auto expr = NQumir::MakeIntrusive<NQumir::NAst::TNumberExpr>(
        NQumir::TLocation{}, value, types);
    expr->Type = std::move(type);
    return expr;
}

NQumir::NAst::TExprPtr BoolConst(NQumir::NAst::TTypeFactory& types, bool value) {
    return NKernel::NOz::Bool(types, value);
}

NQumir::NAst::TExprPtr Deref(NQumir::NAst::TTypeFactory& types, NQumir::NAst::TExprPtr ptr) {
    return NKernel::NOz::Index(std::move(ptr), Int64Literal(types, 0));
}

NQumir::NAst::TExprPtr Low32(NQumir::NAst::TTypeFactory& types, NQumir::NAst::TExprPtr value) {
    return NKernel::NOz::Bin(
        NQumir::NAst::TOperator("&"),
        std::move(value),
        Int64Literal(types, 4294967295LL));
}

void AppendSetup(
    NKernel::NOz::TFunBuilder& builder,
    std::vector<NQumir::NAst::TExprPtr>& setup)
{
    for (auto& stmt : setup) {
        builder.Stmt(std::move(stmt));
    }
}

// FALSE < TRUE as 0 < 1; Qumir's cast of TRUE to a number is -1.
NQumir::NAst::TExprPtr ComparableValue(const NKernel::TColumnValueAst& value) {
    using namespace NQumir::NAst;
    if (TMaybeType<TBoolType>(UnwrapNamedValueType(value.ValueType))) {
        return NKernel::NOz::Call("qdb_bool_to_i64", {value.Value});
    }
    return value.Value;
}

void AppendSortLessBody(
    NQumir::NAst::TTypeFactory& types,
    NKernel::NOz::TFunBuilder& builder,
    const std::vector<TSortRadixKeyInput>& keys,
    const std::string& leftColumns,
    const std::string& leftRow,
    const std::string& rightColumns,
    const std::string& rightRow,
    NQumir::NAst::TExprPtr equalResult)
{
    using namespace NQumir::NAst;
    namespace Oz = NKernel::NOz;

    auto columnType = QumirDbNamedType(types, "TColumn");
    auto stringViewType = QumirDbNamedType(types, "StringView");

    for (size_t k = 0; k < keys.size(); ++k) {
        const auto& key = keys[k];
        const std::string suffix = std::to_string(k);
        const std::string leftCol = "left_col_" + suffix;
        const std::string rightCol = "right_col_" + suffix;

        builder
            .Var(leftCol, columnType)
            .Assign(leftCol,
                Oz::Index(leftColumns, Int64Literal(types, key.ColumnIndex)))
            .Var(rightCol, columnType)
            .Assign(rightCol,
                Oz::Index(rightColumns, Int64Literal(types, key.ColumnIndex)));

        auto leftValue = NKernel::BuildColumnValueAst(
            types, leftCol, leftRow, "left_key_" + suffix,
            key.Type, stringViewType);
        auto rightValue = NKernel::BuildColumnValueAst(
            types, rightCol, rightRow, "right_key_" + suffix,
            key.Type, stringViewType);
        AppendSetup(builder, leftValue.Setup);
        AppendSetup(builder, rightValue.Setup);

        auto anyInvalid = Oz::Bin(TOperator("||"),
            Unary("!", leftValue.IsValid),
            Unary("!", rightValue.IsValid));
        auto validityDiffers = Oz::Bin(TOperator("!="),
            leftValue.IsValid, rightValue.IsValid);
        auto leftBeforeByNull = key.NullsFirst
            ? Unary("!", leftValue.IsValid)
            : leftValue.IsValid;
        builder.Stmt(Oz::If(
            std::move(anyInvalid),
            Oz::Block({
                Oz::If(std::move(validityDiffers),
                    Oz::Block({Oz::Return(std::move(leftBeforeByNull))}))
            })));

        auto leftComparable = ComparableValue(leftValue);
        auto rightComparable = ComparableValue(rightValue);
        builder.Stmt(Oz::If(
            Oz::Bin(TOperator("<"), leftComparable, rightComparable),
            Oz::Block({Oz::Return(BoolConst(types, !key.Desc))})));
        builder.Stmt(Oz::If(
            Oz::Bin(TOperator("<"), rightComparable, leftComparable),
            Oz::Block({Oz::Return(BoolConst(types, key.Desc))})));
        if (TMaybeType<TFloatType>(UnwrapNamedValueType(leftValue.ValueType))) {
            // Neither is less: equal (-0 and +0 too) or a NaN, which sorts above
            // every number as in qumir_radix_key. `<` first keeps top-N fast.
            auto isNan = [](const NQumir::NAst::TExprPtr& value) {
                return Oz::Bin(TOperator("!="), value, value);
            };
            builder.Stmt(Oz::If(
                Oz::Bin(TOperator("&&"), isNan(leftComparable), Unary("!", isNan(rightComparable))),
                Oz::Block({Oz::Return(BoolConst(types, key.Desc))})));
            builder.Stmt(Oz::If(
                Oz::Bin(TOperator("&&"), Unary("!", isNan(leftComparable)), isNan(rightComparable)),
                Oz::Block({Oz::Return(BoolConst(types, !key.Desc))})));
        }
    }

    builder.Stmt(Oz::Return(std::move(equalResult)));
}

NQumir::NAst::TExprPtr BuildTopSortTempBeforeStateAst(
    NQumir::NAst::TTypeFactory& types,
    const std::vector<TSortRadixKeyInput>& keys)
{
    using namespace NQumir::NAst;
    namespace Oz = NKernel::NOz;

    auto i64Type = types.MakeInteger();
    auto rowSetType = QumirDbNamedType(types, "TRowSet");
    auto rowSetPtrType = Ptr(types, rowSetType);
    auto columnType = QumirDbNamedType(types, "TColumn");
    auto columnPtrType = Ptr(types, columnType);

    Oz::TFunBuilder builder("qdb_top_sort_temp_before_state");
    builder
        .Param("state", rowSetPtrType)
        .Param("batch", rowSetPtrType)
        .Param("state_row", i64Type)
        .Param("temp_row", i64Type)
        .Return(types.Make<TBoolType>())
        .Var("state_rs", rowSetType)
        .Assign("state_rs", Deref(types, Oz::Ident("state")))
        .Var("batch_rs", rowSetType)
        .Assign("batch_rs", Deref(types, Oz::Ident("batch")))
        .Var("state_cols", columnPtrType)
        .Assign("state_cols", Field(Oz::Ident("state_rs"), "Columns"))
        .Var("batch_cols", columnPtrType)
        .Assign("batch_cols", Field(Oz::Ident("batch_rs"), "Columns"));

    AppendSortLessBody(
        types, builder, keys,
        "batch_cols", "temp_row",
        "state_cols", "state_row",
        BoolConst(types, false));
    return std::move(builder).Build();
}

NQumir::NAst::TExprPtr BuildTopSortMergePicksAst(NQumir::NAst::TTypeFactory& types)
{
    using namespace NQumir::NAst;
    namespace Oz = NKernel::NOz;

    auto i64Type = types.MakeInteger();
    auto u8Type = types.MakeInteger(TIntegerType::U8);
    auto u32Type = types.MakeInteger(TIntegerType::U32);
    auto rowSetPtrType = Ptr(types, QumirDbNamedType(types, "TRowSet"));
    auto ptrI64Type = Ptr(types, i64Type);
    auto ptrU8Type = Ptr(types, u8Type);
    auto ptrU32Type = Ptr(types, u32Type);

    auto makePickState = [&]() {
        return Oz::Block({
            ArrayAssign("pick_src", Oz::Ident("out"), TypedInt(types, 0, u8Type)),
            ArrayAssign("pick_idx", Oz::Ident("out"),
                Cast(Oz::Ident("left"), u32Type)),
            Oz::Assign("left", Oz::Add(Oz::Ident("left"), Int64Literal(types, 1))),
        });
    };
    auto makePickTemp = [&]() {
        return Oz::Block({
            Oz::Assign("temp_id", Oz::Index("temp_row_ids", Oz::Ident("right"))),
            Oz::Assign("temp_row", Low32(types, Oz::Ident("temp_id"))),
            ArrayAssign("pick_src", Oz::Ident("out"), TypedInt(types, 1, u8Type)),
            ArrayAssign("pick_idx", Oz::Ident("out"),
                Cast(Oz::Ident("temp_row"), u32Type)),
            Oz::Assign("right", Oz::Add(Oz::Ident("right"), Int64Literal(types, 1))),
        });
    };

    Oz::TFunBuilder builder("qdb_top_sort_merge_picks");
    builder
        .Param("state", rowSetPtrType)
        .Param("batch", rowSetPtrType)
        .Param("temp_row_ids", ptrI64Type)
        .Param("temp_n", i64Type)
        .Param("pick_src", ptrU8Type)
        .Param("pick_idx", ptrU32Type)
        .Param("limit", i64Type)
        .Return(i64Type)
        .Var("state_rs", QumirDbNamedType(types, "TRowSet"))
        .Assign("state_rs", Deref(types, Oz::Ident("state")))
        .Var("state_n", i64Type)
        .Assign("state_n", Field(Oz::Ident("state_rs"), "RowCount"))
        .Var("left", i64Type)
        .Assign("left", Int64Literal(types, 0))
        .Var("right", i64Type)
        .Assign("right", Int64Literal(types, 0))
        .Var("out", i64Type)
        .Assign("out", Int64Literal(types, 0))
        .Var("temp_id", i64Type)
        .Assign("temp_id", Int64Literal(types, 0))
        .Var("temp_row", i64Type)
        .Assign("temp_row", Int64Literal(types, 0));

    auto hasOutputRoom = Oz::Bin(TOperator("<"), Oz::Ident("out"), Oz::Ident("limit"));
    auto hasState = Oz::Bin(TOperator("<"), Oz::Ident("left"), Oz::Ident("state_n"));
    auto hasTemp = Oz::Bin(TOperator("<"), Oz::Ident("right"), Oz::Ident("temp_n"));
    auto loopCond = Oz::Bin(TOperator("&&"), std::move(hasOutputRoom),
        Oz::Bin(TOperator("||"), std::move(hasState), std::move(hasTemp)));
    auto tempBeforeState = Oz::Call("qdb_top_sort_temp_before_state", {
        Oz::Ident("state"),
        Oz::Ident("batch"),
        Oz::Ident("left"),
        Oz::Ident("temp_row"),
    });
    auto chooseByCompare = Oz::Block({
        Oz::Assign("temp_id", Oz::Index("temp_row_ids", Oz::Ident("right"))),
        Oz::Assign("temp_row", Low32(types, Oz::Ident("temp_id"))),
        Oz::If(std::move(tempBeforeState), makePickTemp(), makePickState()),
    });
    auto loopBody = Oz::Block({
        Oz::If(
            Oz::Bin(TOperator("=="), Oz::Ident("right"), Oz::Ident("temp_n")),
            makePickState(),
            Oz::If(
                Oz::Bin(TOperator("=="), Oz::Ident("left"), Oz::Ident("state_n")),
                makePickTemp(),
                std::move(chooseByCompare))),
        Oz::Assign("out", Oz::Add(Oz::Ident("out"), Int64Literal(types, 1))),
    });
    builder.Stmt(Oz::While(std::move(loopCond), std::move(loopBody)));
    builder.Stmt(Oz::Return(Oz::Ident("out")));
    return std::move(builder).Build();
}

NQumir::NAst::TExprPtr BuildTopSortUpdateAst(
    NQumir::NAst::TTypeFactory& types,
    const std::vector<TSortRadixKeyInput>& keys)
{
    using namespace NQumir::NAst;
    namespace Oz = NKernel::NOz;

    auto i64Type = types.MakeInteger();
    auto i8Type = types.MakeInteger(TIntegerType::I8);
    auto u8Type = types.MakeInteger(TIntegerType::U8);
    auto u32Type = types.MakeInteger(TIntegerType::U32);
    auto rowSetType = QumirDbNamedType(types, "TRowSet");
    auto rowSetPtrType = Ptr(types, rowSetType);
    auto rowSetRefType = types.MakeReference(rowSetType);
    auto ptrI64Type = Ptr(types, i64Type);
    auto ptrU32Type = Ptr(types, u32Type);
    auto ptrU8Type = Ptr(types, u8Type);
    auto boolType = types.Make<TBoolType>();

    bool anyNullableKey = false;
    for (const auto& key : keys) {
        anyNullableKey = anyNullableKey || IsNullableType(key.Type);
    }

    Oz::TFunBuilder builder("sort_update");
    builder
        .Param("state", rowSetPtrType)
        .Param("batch", rowSetPtrType)
        .Param("row_ids", ptrI64Type)
        .Param("work", ptrI64Type)
        .Param("counts", ptrU32Type)
        .Param("n", i64Type)
        .Param("sort_input", boolType)
        .Param("pick_src", ptrU8Type)
        .Param("pick_idx", ptrU32Type)
        .Param("limit", i64Type)
        .Param("out_rowset", rowSetRefType)
        .Return(i64Type);

    std::vector<TExprPtr> sortStmts;
    for (size_t k = keys.size(); k > 0; --k) {
        const size_t keyIdx = k - 1;
        sortStmts.push_back(BuildRowIdSortCall(
            types, keys[keyIdx],
            anyNullableKey,
            BoolConst(types, keys[keyIdx].Desc),
            BoolConst(types, keys[keyIdx].NullsFirst),
            "batch"));
    }
    builder.Stmt(Oz::If(
        Oz::Ident("sort_input"), Oz::Block(std::move(sortStmts))));
    builder
        .Var("out_count", i64Type)
        .Assign("out_count", Oz::Call("qdb_top_sort_merge_picks", {
            Oz::Ident("state"),
            Oz::Ident("batch"),
            Oz::Ident("row_ids"),
            Oz::Ident("n"),
            Oz::Ident("pick_src"),
            Oz::Ident("pick_idx"),
            Oz::Ident("limit"),
        }));
    builder.Stmt(Oz::If(
        Oz::Bin(TOperator("<="), Oz::Ident("out_count"), Int64Literal(types, 0)),
        Oz::Block({Oz::Return(Int64Literal(types, 0))})));
    builder
        .Var("materialize_store", rowSetPtrType)
        .Assign("materialize_store", Oz::Cast(
            Oz::Call("qdb_alloc", {Oz::Mul(Int64Literal(types, 2),
                Oz::Call("builtin::sizeof", {Oz::Cast(Int64Literal(types, 0), rowSetPtrType)}))}),
            rowSetPtrType))
        .Stmt(Oz::ArrayAssign("materialize_store", Int64Literal(types, 0), Deref(types, Oz::Ident("state"))))
        .Stmt(Oz::ArrayAssign("materialize_store", Int64Literal(types, 1), Deref(types, Oz::Ident("batch"))))
        .Var("i", i64Type)
        .Assign("i", Int64Literal(types, 0))
        .Stmt(Oz::While(
            Oz::Bin(TOperator("<"), Oz::Ident("i"), Oz::Ident("out_count")),
            Oz::Block({
                Oz::ArrayAssign("row_ids", Oz::Ident("i"),
                    Oz::Bin(TOperator("|"),
                        Oz::Bin(TOperator("<<"),
                            Oz::Cast(Oz::Index("pick_src", Oz::Ident("i")), i64Type),
                            Int64Literal(types, 32)),
                        Oz::Cast(Oz::Index("pick_idx", Oz::Ident("i")), i64Type))),
                Oz::Assign("i", Oz::Add(Oz::Ident("i"), Int64Literal(types, 1))),
            })))
        .Var("materialized", i64Type)
        .Assign("materialized", Oz::Call("sort_materialize_row_ids", {
            Oz::Ident("materialize_store"),
            Oz::Ident("row_ids"),
            Int64Literal(types, 0),
            Oz::Ident("out_count"),
            Oz::Ident("out_rowset"),
        }))
        .Stmt(Oz::Call("qdb_free", {
            Oz::Cast(Oz::Ident("materialize_store"), Ptr(types, i8Type)),
        }))
        .Stmt(Oz::Return(Oz::Ident("materialized")));
    return std::move(builder).Build();
}

// Only integer and float columns take the fixed-column materialize path.
int64_t MaterializeFixedWidth(NQumir::NAst::TTypeFactory& types, const NQumir::NAst::TTypePtr& type) {
    return SortCoreType(types, type) ? NKernel::FixedValueWidth(type) : 0;
}

// Emits an entry that gathers `inputType`'s columns from a sorted row-id slice.
// `entryName` names it. Callers may append computed columns (e.g. window
// functions): reserve `extraColumnCount` column slots and `extraOwnerCount`
// owner slots, and pass `emitExtraColumns` to fill them - it receives the
// builder, the column-slot accessor, and the next free owner index (updated in
// place). Shared by sort (sort_materialize_row_ids) and window.
using TExtraColumnEmitter = std::function<void(
    NKernel::NOz::TFunBuilder&,
    const std::function<NQumir::NAst::TExprPtr(size_t)>&,
    int64_t&)>;

NQumir::NAst::TExprPtr BuildSortMaterializeWrapperAst(
    NQumir::NAst::TTypeFactory& types,
    const NQumir::NAst::TStructType& inputType,
    const std::string& entryName = "sort_materialize_row_ids",
    int64_t extraColumnCount = 0,
    int64_t extraOwnerCount = 0,
    const TExtraColumnEmitter& emitExtraColumns = {},
    const std::vector<std::pair<std::string, NQumir::NAst::TTypePtr>>& extraParams = {})
{
    using namespace NQumir::NAst;
    namespace Oz = NKernel::NOz;

    auto i64Type = types.MakeInteger();
    auto rowSetType = QumirDbNamedType(types, "TRowSet");
    auto columnType = QumirDbNamedType(types, "TColumn");
    auto rowSetPtrType = Ptr(types, rowSetType);
    auto rowSetRefType = types.MakeReference(rowSetType);
    auto columnPtrType = Ptr(types, columnType);
    auto ptrI64Type = Ptr(types, i64Type);

    const int64_t columnCount =
        static_cast<int64_t>(inputType.Fields.size()) + extraColumnCount;
    int64_t ownedPtrCount = 0; // Buffers after the columns.
    for (const auto& field : inputType.Fields) {
        ownedPtrCount += SortKeyIsString(field.second) ? 3 : 2;
    }
    ownedPtrCount += extraOwnerCount;

    auto column = [&](size_t idx) -> TExprPtr {
        return Oz::Index("columns", Int64Literal(types, static_cast<int64_t>(idx)));
    };

    Oz::TFunBuilder builder(entryName);
    builder
        .Param("store", rowSetPtrType)
        .Param("row_ids", ptrI64Type)
        .Param("start", i64Type)
        .Param("limit", i64Type);
    for (const auto& [name, type] : extraParams) {
        builder.Param(name, type);
    }
    builder
        .Param("out_rowset", rowSetRefType)
        .Return(i64Type)
        .Var("n", i64Type)
        .Assign("n", Oz::Ident("limit"))
        .Stmt(Oz::If(
            Oz::Bin(TOperator("<="), Oz::Ident("n"), Int64Literal(types, 0)),
            Oz::Block({Oz::Return(Int64Literal(types, 0))})))
        .Var("columns", columnPtrType)
        .Assign("columns", Oz::Call("qdb_rowset_begin", {
            Oz::Ident("out_rowset"),
            Int64Literal(types, columnCount),
            Oz::Ident("n"),
            Int64Literal(types, ownedPtrCount),
            Int64Literal(types, 0),
        }));

    int64_t ownerIdx = 1;
    for (size_t c = 0; c < inputType.Fields.size(); ++c) {
        const auto& type = inputType.Fields[c].second;
        const auto srcCol = Int64Literal(types, static_cast<int64_t>(c));
        if (SortKeyIsString(type)) {
            const int64_t offsetsOwner = ownerIdx++;
            const int64_t dataOwner = ownerIdx++;
            const int64_t maskOwner = ownerIdx++;
            builder.Stmt(Oz::Call("sort_materialize_string_column", {
                Oz::Ident("store"),
                Oz::Ident("row_ids"),
                Oz::Ident("start"),
                Oz::Ident("n"),
                srcCol,
                column(c),
                Oz::Ident("out_rowset"),
                Int64Literal(types, offsetsOwner),
                Int64Literal(types, dataOwner),
                Int64Literal(types, maskOwner),
            }));
            continue;
        }
        const int64_t dataOwner = ownerIdx++;
        const int64_t maskOwner = ownerIdx++;
        if (SortKeyIsBool(type)) {
            builder.Stmt(Oz::Call("sort_materialize_bool_column", {
                Oz::Ident("store"),
                Oz::Ident("row_ids"),
                Oz::Ident("start"),
                Oz::Ident("n"),
                srcCol,
                column(c),
                Oz::Ident("out_rowset"),
                Int64Literal(types, dataOwner),
                Int64Literal(types, maskOwner),
            }));
            continue;
        }
        if (SortValueIsBinInt(type)) {
            builder.Stmt(Oz::Call("sort_materialize_binint_column", {
                Oz::Ident("store"),
                Oz::Ident("row_ids"),
                Oz::Ident("start"),
                Oz::Ident("n"),
                srcCol,
                column(c),
                Oz::Ident("out_rowset"),
                Int64Literal(types, dataOwner),
                Int64Literal(types, maskOwner),
            }));
            continue;
        }
        auto coreType = SortCoreType(types, type);
        const int64_t width = MaterializeFixedWidth(types, type);
        if (!coreType || width == 0) {
            throw NQumir::TError(
                "BuildSortMaterializeWrapperAst: unsupported column type " +
                SqlTypeName(type));
        }
        builder.Stmt(Oz::Call("sort_materialize_fixed_column", {
            Oz::Ident("store"),
            Oz::Ident("row_ids"),
            Oz::Ident("start"),
            Oz::Ident("n"),
            srcCol,
            column(c),
            Oz::Ident("out_rowset"),
            Int64Literal(types, dataOwner),
            Int64Literal(types, maskOwner),
            Int64Literal(types, width),
            Cast(Int64Literal(types, 0), Ptr(types, std::move(coreType))),
        }));
    }
    if (emitExtraColumns) {
        emitExtraColumns(builder, column, ownerIdx);
    }
    builder.Stmt(Oz::Return(Oz::Ident("n")));
    return std::move(builder).Build();
}

// The calls that sort `row_ids` by `keys`, least significant key first.
std::vector<NQumir::NAst::TExprPtr> BuildRowIdSortStmts(
    NQumir::NAst::TTypeFactory& types,
    const std::vector<TSortRadixKeyInput>& keys,
    bool nullable)
{
    namespace Oz = NKernel::NOz;
    std::vector<NQumir::NAst::TExprPtr> sortStmts;
    for (size_t k = keys.size(); k > 0; --k) {
        const size_t keyIdx = k - 1;
        auto desc = Oz::Index("descs", Int64Literal(types, static_cast<int64_t>(keyIdx)));
        auto nullsFirst = Oz::Index(
            "nulls_firsts", Int64Literal(types, static_cast<int64_t>(keyIdx)));
        sortStmts.push_back(BuildRowIdSortCall(
            types, keys[keyIdx], nullable, std::move(desc), std::move(nullsFirst), "store"));
    }
    return sortStmts;
}

// Builds a `runName` stage entry (sort ABI): optionally sorts the row-ids by
// `keys`, then materializes the [start, limit) slice via `materializeEntry`.
NQumir::NAst::TExprPtr BuildSortRunWrapperAst(
    NQumir::NAst::TTypeFactory& types,
    const std::string& runName,
    const std::vector<TSortRadixKeyInput>& keys,
    bool nullable,
    const std::string& materializeEntry)
{
    using namespace NQumir::NAst;
    namespace Oz = NKernel::NOz;

    auto i64Type = types.MakeInteger();
    auto u32Type = types.MakeInteger(TIntegerType::U32);
    auto boolType = types.Make<TBoolType>();
    auto rowSetPtrType = Ptr(types, QumirDbNamedType(types, "TRowSet"));
    auto rowSetRefType = types.MakeReference(QumirDbNamedType(types, "TRowSet"));
    auto ptrI64Type = Ptr(types, i64Type);
    auto ptrU32Type = Ptr(types, u32Type);
    auto ptrBoolType = Ptr(types, boolType);

    Oz::TFunBuilder builder(runName);
    builder
        .Param("store", rowSetPtrType)
        .Param("row_ids", ptrI64Type)
        .Param("work", ptrI64Type)
        .Param("counts", ptrU32Type)
        .Param("n", i64Type)
        .Param("descs", ptrBoolType)
        .Param("nulls_firsts", ptrBoolType)
        .Param("do_sort", boolType)
        .Param("start", i64Type)
        .Param("limit", i64Type)
        .Param("out_rowset", rowSetRefType)
        .Return(i64Type);

    builder.Stmt(Oz::If(Oz::Ident("do_sort"), Oz::Block(BuildRowIdSortStmts(types, keys, nullable))));
    builder.Stmt(Oz::If(
        Oz::Bin(TOperator("<="), Oz::Ident("limit"), Int64Literal(types, 0)),
        Oz::Block({Oz::Return(Int64Literal(types, 0))})));
    builder.Stmt(Oz::Return(Oz::Call(materializeEntry, {
        Oz::Ident("store"),
        Oz::Ident("row_ids"),
        Oz::Ident("start"),
        Oz::Ident("limit"),
        Oz::Ident("out_rowset"),
    })));
    return std::move(builder).Build();
}

// window_run, the Run slot of kernel/state/window.oz: sorts the n row ids when
// do_sort, folds the partial carries of a key range and materializes every row.
NQumir::NAst::TExprPtr BuildWindowRunAst(
    NQumir::NAst::TTypeFactory& types,
    const std::vector<TSortRadixKeyInput>& keys,
    bool nullable)
{
    using namespace NQumir::NAst;
    namespace Oz = NKernel::NOz;

    auto i64Type = types.MakeInteger();
    auto boolType = types.Make<TBoolType>();
    auto rowSetPtrType = Ptr(types, QumirDbNamedType(types, "TRowSet"));
    auto rowSetRefType = types.MakeReference(QumirDbNamedType(types, "TRowSet"));

    Oz::TFunBuilder builder("window_run");
    builder
        .Param("store", rowSetPtrType)
        .Param("row_ids", Ptr(types, i64Type))
        .Param("work", Ptr(types, i64Type))
        .Param("counts", Ptr(types, types.MakeInteger(TIntegerType::U32)))
        .Param("n", i64Type)
        .Param("descs", Ptr(types, boolType))
        .Param("nulls_firsts", Ptr(types, boolType))
        .Param("do_sort", boolType)
        .Param("carries", rowSetPtrType)
        .Param("carry_count", i64Type)
        .Param("out_rowset", rowSetRefType)
        .Return(i64Type);
    builder.Stmt(Oz::If(Oz::Ident("do_sort"), Oz::Block(BuildRowIdSortStmts(types, keys, nullable))));
    builder.Stmt(Oz::Return(Oz::Call("window_materialize_row_ids", {
        Oz::Ident("store"),
        Oz::Ident("row_ids"),
        Int64Literal(types, 0),
        Oz::Ident("n"),
        Oz::Ident("carries"),
        Oz::Ident("carry_count"),
        Oz::Ident("out_rowset"),
    })));
    return std::move(builder).Build();
}

// The parameters of window_top, the Top slot of kernel/state/window.oz.
std::vector<std::pair<std::string, NQumir::NAst::TTypePtr>> WindowTopParams(
    NQumir::NAst::TTypeFactory& types)
{
    using namespace NQumir::NAst;
    auto i64Type = types.MakeInteger();
    auto boolType = types.Make<TBoolType>();
    return {
        {"store", Ptr(types, QumirDbNamedType(types, "TRowSet"))},
        {"row_ids", Ptr(types, i64Type)},
        {"work", Ptr(types, i64Type)},
        {"counts", Ptr(types, types.MakeInteger(TIntegerType::U32))},
        {"n", i64Type},
        {"descs", Ptr(types, boolType)},
        {"nulls_firsts", Ptr(types, boolType)},
        {"k", i64Type},
    };
}

// window_top: a bounded window's compaction. Sorts the n row ids and keeps
// those ranked at most k (window_keep_top); returns their count.
NQumir::NAst::TExprPtr BuildWindowTopAst(
    NQumir::NAst::TTypeFactory& types,
    const std::vector<TSortRadixKeyInput>& keys,
    bool nullable,
    bool byPosition)
{
    namespace Oz = NKernel::NOz;

    Oz::TFunBuilder builder("window_top");
    for (auto& [name, type] : WindowTopParams(types)) {
        builder.Param(name, type);
    }
    builder.Return(types.MakeInteger());
    for (auto& stmt : BuildRowIdSortStmts(types, keys, nullable)) {
        builder.Stmt(std::move(stmt));
    }
    builder.Stmt(Oz::Return(Oz::Call("window_keep_top", {
        Oz::Ident("store"),
        Oz::Ident("row_ids"),
        Oz::Ident("n"),
        Oz::Bool(types, byPosition),
        Oz::Ident("k"),
    })));
    return std::move(builder).Build();
}

NQumir::NAst::TExprPtr FunctionSlot(const std::string& function)
{
    using namespace NQumir::NAst::NLiterals;
    return NKernel::NOz::Unary("fnptr"_op, NKernel::NOz::Ident(function));
}

// The Top slot of kernel/state/window.oz: window_top of a bounded window, else null.
NQumir::NAst::TExprPtr WindowTopSlot(NQumir::NAst::TTypeFactory& types, bool top)
{
    if (top) {
        return FunctionSlot("window_top");
    }
    std::vector<NQumir::NAst::TTypePtr> params;
    for (auto& [name, type] : WindowTopParams(types)) {
        params.push_back(type);
    }
    return NKernel::NOz::NullPtr(types, Ptr(types, types.MakeFunction(std::move(params), types.MakeInteger())));
}

// Appends the statements of the kernel library `kind`/`name` to `program`. A
// program that already carries an earlier library of the same set asks for its
// `use` statements to be skipped. A missing library throws, naming `caller`.
void AppendKernelLibrary(
    NKernel::TQueryModules& modules,
    std::vector<NQumir::NAst::TExprPtr>& program,
    const std::string& kind,
    const std::string& name,
    const std::string& caller,
    bool skipUse = false)
{
    using namespace NQumir::NAst;
    auto library = modules.KernelLibrary(kind, name);
    if (!library) {
        throw NQumir::TError(caller + ": " + library.error().ToString());
    }
    for (auto& stmt : *library) {
        if (skipUse && TMaybeNode<TUseExpr>(stmt)) {
            continue;
        }
        program.push_back(std::move(stmt));
    }
}

// The names of the stage entries of `op` (GenStageEntriesAst), in the order of the kernel ABI.
std::vector<std::string> StageEntrypoints(const std::string& op)
{
    return {op + "_create", op + "_execute", op + "_flush"};
}

// Appends the stage entries of `op` (GenStageEntriesAst) to `program`.
void AppendStageEntries(
    NQumir::NAst::TTypeFactory& types,
    std::vector<NQumir::NAst::TExprPtr>& program,
    const std::string& op,
    std::vector<NQumir::NAst::TExprPtr> slots,
    bool watermarks)
{
    for (auto& entry : NKernel::GenStageEntriesAst(types, op, std::move(slots), watermarks)) {
        program.push_back(std::move(entry));
    }
}

void AddSortMaterializeLibrary(
    NKernel::TQueryModules& modules,
    std::vector<NQumir::NAst::TExprPtr>& programStmts,
    const char* errorPrefix)
{
    AppendKernelLibrary(modules, programStmts, "sort", "materialize.oz", errorPrefix, true);
    AppendKernelLibrary(modules, programStmts, "aggregation", "string_ops.oz", errorPrefix, true);
}

// The accumulator of a sum or max window filler: decimal sums and BinInt maxima
// keep BinInt, integer sums widen to i64 and float sums to f64 (as
// AggregateResultType); otherwise the argument's own type.
struct TWindowAccumulator {
    bool BinInt = false;
    // The argument as the filler loads it.
    NQumir::NAst::TTypePtr Arg = nullptr;
    NQumir::NAst::TTypePtr Acc = nullptr;
    int64_t Width = 0;
};

TWindowAccumulator WindowAccumulator(
    NQumir::NAst::TTypeFactory& types,
    const NQumir::NAst::TTypePtr& argType,
    bool sum)
{
    if (SortValueIsBinInt(argType) || (sum && IsDecimalType(argType))) {
        return {
            .BinInt = true,
            .Arg = sum ? WindowDecimalArgType(types, argType) : BinIntStorageType(types),
            .Acc = BinIntStorageType(types),
            .Width = 16,
        };
    }
    auto arg = SortCoreType(types, argType);
    const int64_t width = MaterializeFixedWidth(types, argType);
    if (!arg || width == 0) {
        throw NQumir::TError("unsupported window argument type " + SqlTypeName(argType));
    }
    TWindowAccumulator accumulator{.Arg = arg, .Acc = arg, .Width = width};
    if (sum && SortValueIsInteger(types, argType)) {
        accumulator.Acc = types.MakeInteger();
        accumulator.Width = 8;
    } else if (sum && NQumir::NAst::TMaybeType<NQumir::NAst::TFloatType>(PhysicalValueType(types, argType))) {
        accumulator.Acc = types.MakeFloat();
        accumulator.Width = 8;
    }
    return accumulator;
}

// The state of a running window function carried between key ranges
// (window_carry.oz): its value in table column Column, its count in Column + 1.
struct TWindowCarry {
    size_t Func = 0;
    int64_t Column = 0;
    bool Max = false;
    TWindowAccumulator Accumulator;
};

std::vector<TWindowCarry> WindowCarries(
    NQumir::NAst::TTypeFactory& types,
    const NQumir::NAst::TStructType& inputType,
    const std::vector<TWindowFuncInput>& funcs)
{
    std::vector<TWindowCarry> carries;
    int64_t column = 1;
    for (size_t f = 0; f < funcs.size(); ++f) {
        const bool sum = funcs[f].Func == "sum_prefix";
        if (!sum && funcs[f].Func != "max_prefix") {
            continue;
        }
        const auto& argType = inputType.Fields[static_cast<size_t>(funcs[f].ArgColumn)].second;
        carries.push_back({
            .Func = f,
            .Column = column,
            .Max = !sum,
            .Accumulator = WindowAccumulator(types, argType, sum),
        });
        column += 2;
    }
    return carries;
}

} // namespace

std::vector<int32_t> WindowCarryWidths(
    NQumir::NAst::TTypeFactory& types,
    const NQumir::NAst::TStructType& inputType,
    const std::vector<TWindowFuncInput>& funcs)
{
    std::vector<int32_t> widths = {8};
    for (const auto& carry : WindowCarries(types, inputType, funcs)) {
        widths.push_back(static_cast<int32_t>(carry.Accumulator.Width));
        widths.push_back(8);
    }
    return widths;
}

namespace {

NQumir::NAst::TExprPtr LoadFixed(
    NQumir::NAst::TTypeFactory& types,
    const std::string& store,
    NQumir::NAst::TExprPtr rowId,
    int64_t column,
    const NQumir::NAst::TTypePtr& type)
{
    namespace Oz = NKernel::NOz;
    return Oz::Call("sr_load_fixed_key", {
        Oz::Ident(store), std::move(rowId), Int64Literal(types, column),
        Cast(Int64Literal(types, 0), Ptr(types, type)),
    });
}

// window_range_tail_add(store, row_id, tails, target): adds row row_id of store
// to row target of the tails table.
NQumir::NAst::TExprPtr BuildWindowTailAddAst(
    NQumir::NAst::TTypeFactory& types,
    const NQumir::NAst::TStructType& inputType,
    const std::vector<TWindowFuncInput>& funcs)
{
    using namespace NQumir::NAst;
    namespace Oz = NKernel::NOz;
    auto i64Type = types.MakeInteger();
    auto rowSetPtrType = Ptr(types, QumirDbNamedType(types, "TRowSet"));

    Oz::TFunBuilder builder("window_range_tail_add");
    builder
        .Param("store", rowSetPtrType)
        .Param("row_id", i64Type)
        .Param("tails", rowSetPtrType)
        .Param("target", i64Type)
        .Return(types.Make<TVoidType>());
    builder.Stmt(Oz::Call("window_carry_rows", {Oz::Ident("tails"), Oz::Ident("target"), Int64Literal(types, 1)}));
    for (const auto& carry : WindowCarries(types, inputType, funcs)) {
        const auto& accumulator = carry.Accumulator;
        const auto argColumn = static_cast<int64_t>(funcs[carry.Func].ArgColumn);
        auto value = LoadFixed(types, "store", Oz::Ident("row_id"), argColumn, accumulator.Arg);
        if (!carry.Max && accumulator.BinInt) {
            value = Oz::Call("qdb_decimal_wide", {std::move(value)});
        } else if (!carry.Max) {
            value = Cast(std::move(value), accumulator.Acc);
        }
        builder.Stmt(Oz::If(
            Oz::Call("sr_row_valid", {Oz::Ident("store"), Oz::Ident("row_id"), Int64Literal(types, argColumn)}),
            Oz::Block({Oz::Call(carry.Max ? "window_carry_max" : "window_carry_sum", {
                Oz::Ident("tails"), Oz::Ident("target"), Int64Literal(types, carry.Column),
                Cast(Int64Literal(types, 0), Ptr(types, accumulator.Acc)), std::move(value), Int64Literal(types, 1),
            })})));
    }
    return std::move(builder).Build();
}

// window_range_carry_step(tails, carries, j, same): row j + 1 of the carries
// table is row j of the tails, plus row j of the carries when splitters j - 1
// and j share a partition.
NQumir::NAst::TExprPtr BuildWindowCarryStepAst(
    NQumir::NAst::TTypeFactory& types,
    const NQumir::NAst::TStructType& inputType,
    const std::vector<TWindowFuncInput>& funcs)
{
    using namespace NQumir::NAst;
    namespace Oz = NKernel::NOz;
    auto i64Type = types.MakeInteger();
    auto rowSetPtrType = Ptr(types, QumirDbNamedType(types, "TRowSet"));
    const auto carries = WindowCarries(types, inputType, funcs);

    Oz::TFunBuilder builder("window_range_carry_step");
    builder
        .Param("tails", rowSetPtrType)
        .Param("carries", rowSetPtrType)
        .Param("j", i64Type)
        .Param("same", types.Make<TBoolType>())
        .Return(types.Make<TVoidType>())
        .Var("next", i64Type)
        .Assign("next", Oz::Add(Oz::Ident("j"), Int64Literal(types, 1)));
    auto addRow = [&](const std::string& from) {
        std::vector<TExprPtr> stmts;
        stmts.push_back(Oz::Call("window_carry_rows", {
            Oz::Ident("carries"), Oz::Ident("next"), LoadFixed(types, from, Oz::Ident("j"), 0, i64Type),
        }));
        for (const auto& carry : carries) {
            stmts.push_back(Oz::Call(carry.Max ? "window_carry_max" : "window_carry_sum", {
                Oz::Ident("carries"), Oz::Ident("next"), Int64Literal(types, carry.Column),
                Cast(Int64Literal(types, 0), Ptr(types, carry.Accumulator.Acc)),
                LoadFixed(types, from, Oz::Ident("j"), carry.Column, carry.Accumulator.Acc),
                LoadFixed(types, from, Oz::Ident("j"), carry.Column + 1, i64Type),
            }));
        }
        return stmts;
    };
    for (auto& stmt : addRow("tails")) {
        builder.Stmt(std::move(stmt));
    }
    builder.Stmt(Oz::If(Oz::Ident("same"), Oz::Block(addRow("carries"))));
    return std::move(builder).Build();
}

// Like BuildSortMaterializeWrapperAst, but the output rowset carries the input
// columns (in sorted order) followed by one computed column per window function
// (entry window_materialize_row_ids). Each window column is filled by a scan
// over the sorted row-id slice (window.oz). The first partition starts from the
// folded carries of the range scheme, one row per carries batch.
NQumir::NAst::TExprPtr BuildWindowMaterializeWrapperAst(
    NQumir::NAst::TTypeFactory& types,
    const NQumir::NAst::TStructType& inputType,
    const std::vector<TWindowFuncInput>& funcs,
    bool rangeEntries)
{
    using namespace NQumir::NAst;
    namespace Oz = NKernel::NOz;
    const auto carries = WindowCarries(types, inputType, funcs);
    auto carryOf = [&](size_t f) {
        return std::ranges::find(carries, f, &TWindowCarry::Func);
    };

    const int64_t inputColumnCount = static_cast<int64_t>(inputType.Fields.size());
    int64_t extraOwnerCount = 0;
    for (const auto& func : funcs) {
        // data; plus Mask for aggregates.
        extraOwnerCount += func.Func == "rank" || func.Func == "row_number" ? 1 : 2;
    }

    auto emitWindowColumns = [&](
        Oz::TFunBuilder& builder,
        const std::function<TExprPtr(size_t)>& column,
        int64_t& ownerIdx)
    {
        auto i64Type = types.MakeInteger();
        builder.Var("rows_before", i64Type).Assign("rows_before", Int64Literal(types, 0));
        for (const auto& carry : carries) {
            const auto f = std::to_string(carry.Func);
            const auto& accumulator = carry.Accumulator;
            builder.Var("init_acc_" + f, accumulator.Acc).Assign("init_acc_" + f,
                accumulator.BinInt ? Oz::Call("qdb_decimal_wide", {Int64Literal(types, 0)})
                                   : Cast(Int64Literal(types, 0), accumulator.Acc));
            builder.Var("init_count_" + f, i64Type).Assign("init_count_" + f, Int64Literal(types, 0));
        }
        if (rangeEntries) {
            // Every row of every carries batch is one lane's partial carry.
            std::vector<TExprPtr> fold;
            fold.push_back(Oz::Var("carry_id", i64Type));
            fold.push_back(Oz::Assign("carry_id", Oz::Bin(TOperator("|"),
                Oz::Bin(TOperator("<<"), Oz::Ident("carry_b"), Int64Literal(types, 32)),
                Oz::Ident("carry_r"))));
            fold.push_back(Oz::Assign("rows_before", Oz::Add(Oz::Ident("rows_before"),
                LoadFixed(types, "carries", Oz::Ident("carry_id"), 0, i64Type))));
            for (const auto& carry : carries) {
                const auto f = std::to_string(carry.Func);
                auto acc = LoadFixed(types, "carries", Oz::Ident("carry_id"), carry.Column, carry.Accumulator.Acc);
                auto count = [&] {
                    return LoadFixed(types, "carries", Oz::Ident("carry_id"), carry.Column + 1, i64Type);
                };
                fold.push_back(Oz::Assign("init_acc_" + f, carry.Max
                    ? Oz::Call("window_max_merge", {
                        Oz::Ident("init_acc_" + f), Oz::Ident("init_count_" + f), std::move(acc), count()})
                    : Oz::Add(Oz::Ident("init_acc_" + f), std::move(acc))));
                fold.push_back(Oz::Assign("init_count_" + f, Oz::Add(Oz::Ident("init_count_" + f), count())));
            }
            fold.push_back(Oz::Assign("carry_r", Oz::Add(Oz::Ident("carry_r"), Int64Literal(types, 1))));
            auto rowSetType = QumirDbNamedType(types, "TRowSet");
            builder.Var("carry_b", i64Type).Assign("carry_b", Int64Literal(types, 0));
            builder.Stmt(Oz::While(
                Oz::Bin(TOperator("<"), Oz::Ident("carry_b"), Oz::Ident("carry_count")),
                Oz::Block({
                    Oz::Var("carry_set", rowSetType),
                    Oz::Assign("carry_set", Oz::Index("carries", Oz::Ident("carry_b"))),
                    Oz::Var("carry_r", i64Type),
                    Oz::Assign("carry_r", Int64Literal(types, 0)),
                    Oz::While(
                        Oz::Bin(TOperator("<"), Oz::Ident("carry_r"), Oz::Field(Oz::Ident("carry_set"), "RowCount")),
                        Oz::Block(std::move(fold))),
                    Oz::Assign("carry_b", Oz::Add(Oz::Ident("carry_b"), Int64Literal(types, 1))),
                })));
        }
        auto initArgs = [&](size_t f, std::vector<TExprPtr>& args) {
            if (carryOf(f) != carries.end()) {
                args.push_back(Oz::Ident("init_acc_" + std::to_string(f)));
                args.push_back(Oz::Ident("init_count_" + std::to_string(f)));
            }
        };
        for (size_t f = 0; f < funcs.size(); ++f) {
            const int64_t dataOwner = ownerIdx++;
            if (funcs[f].Func == "rank" || funcs[f].Func == "row_number") {
                const char* filler = funcs[f].Func == "rank"
                    ? "window_fill_rank"
                    : "window_fill_row_number";
                builder.Stmt(Oz::Call(filler, {
                    Oz::Ident("store"), Oz::Ident("row_ids"), Oz::Ident("start"),
                    Oz::Ident("n"),
                    column(static_cast<size_t>(inputColumnCount) + f),
                    Oz::Ident("out_rowset"), Int64Literal(types, dataOwner),
                    Oz::Ident("rows_before"),
                }));
            } else if (funcs[f].Func == "avg_partition") {
                const int64_t maskOwner = ownerIdx++;
                const auto& argType =
                    inputType.Fields[static_cast<size_t>(funcs[f].ArgColumn)].second;
                if (SortValueIsBinInt(argType) || IsDecimalType(argType)) {
                    // Scale the sum up to the result decimal's scale before dividing
                    // by the count, so the quotient keeps fractional precision. The
                    // delta is exactly the scale the result type added over the arg.
                    auto argSpec = DecimalSpecOfValueType(UnwrapNullableType(argType));
                    auto resSpec = DecimalSpecOfValueType(
                        UnwrapNullableType(funcs[f].ResultType));
                    const int64_t scaleDelta =
                        (argSpec && resSpec) ? (resSpec->Scale - argSpec->Scale) : 0;
                    auto outType = resSpec
                        ? DecimalStorageType(types, *resSpec)
                        : BinIntStorageType(types);
                    const int64_t outBytes = resSpec
                        ? DecimalStorageBytes(*resSpec)
                        : 16;
                    builder.Stmt(Oz::Call("window_fill_partition_avg_binint", {
                        Oz::Ident("store"), Oz::Ident("row_ids"), Oz::Ident("start"),
                        Oz::Ident("n"),
                        Int64Literal(types, static_cast<int64_t>(funcs[f].ArgColumn)),
                        Cast(Int64Literal(types, 0), Ptr(types, WindowDecimalArgType(types, argType))),
                        Cast(Int64Literal(types, 0), Ptr(types, std::move(outType))),
                        Int64Literal(types, outBytes),
                        column(static_cast<size_t>(inputColumnCount) + f),
                        Oz::Ident("out_rowset"), Int64Literal(types, dataOwner),
                        Int64Literal(types, maskOwner),
                        Int64Literal(types, scaleDelta),
                    }));
                    continue;
                }
                auto argCoreType = SortCoreType(types, argType);
                if (!argCoreType) {
                    throw NQumir::TError(
                        "BuildWindowMaterializeWrapperAst: unsupported avg argument type " +
                        SqlTypeName(argType));
                }
                builder.Stmt(Oz::Call("window_fill_partition_avg_f64", {
                    Oz::Ident("store"), Oz::Ident("row_ids"), Oz::Ident("start"),
                    Oz::Ident("n"),
                    Int64Literal(types, static_cast<int64_t>(funcs[f].ArgColumn)),
                    Cast(Int64Literal(types, 0), Ptr(types, std::move(argCoreType))),
                    column(static_cast<size_t>(inputColumnCount) + f),
                    Oz::Ident("out_rowset"), Int64Literal(types, dataOwner),
                    Int64Literal(types, maskOwner),
                }));
            } else if (funcs[f].Func == "sum_prefix" ||
                       funcs[f].Func == "sum_partition" ||
                       funcs[f].Func == "max_prefix")
            {
                const int64_t maskOwner = ownerIdx++;
                const auto& argType =
                    inputType.Fields[static_cast<size_t>(funcs[f].ArgColumn)].second;
                const bool isSum = funcs[f].Func != "max_prefix";
                const bool isPrefix = funcs[f].Func != "sum_partition";
                const auto accumulator = WindowAccumulator(types, argType, isSum);
                if (accumulator.BinInt) {
                    const char* filler = funcs[f].Func == "sum_prefix"
                        ? "window_fill_prefix_sum_binint"
                        : funcs[f].Func == "sum_partition"
                            ? "window_fill_partition_sum_binint"
                            : "window_fill_prefix_max_binint";
                    std::vector<TExprPtr> args = {
                        Oz::Ident("store"), Oz::Ident("row_ids"), Oz::Ident("start"),
                        Oz::Ident("n"),
                        Int64Literal(types, static_cast<int64_t>(funcs[f].ArgColumn)),
                    };
                    if (isSum) {
                        args.push_back(Cast(Int64Literal(types, 0), Ptr(types, accumulator.Arg)));
                    }
                    args.insert(args.end(), {
                        column(static_cast<size_t>(inputColumnCount) + f),
                        Oz::Ident("out_rowset"), Int64Literal(types, dataOwner),
                        Int64Literal(types, maskOwner),
                    });
                    if (isPrefix) {
                        args.push_back(Oz::Bool(types, funcs[f].PeerInclusive));
                    }
                    initArgs(f, args);
                    builder.Stmt(Oz::Call(filler, std::move(args)));
                    continue;
                }
                const char* filler = funcs[f].Func == "sum_prefix"
                    ? "window_fill_prefix_sum_fixed"
                    : funcs[f].Func == "sum_partition"
                        ? "window_fill_partition_sum_fixed"
                        : "window_fill_prefix_max_fixed";
                std::vector<TExprPtr> args = {
                    Oz::Ident("store"), Oz::Ident("row_ids"), Oz::Ident("start"),
                    Oz::Ident("n"), Int64Literal(types, static_cast<int64_t>(funcs[f].ArgColumn)),
                    Cast(Int64Literal(types, 0), Ptr(types, accumulator.Arg)),
                };
                if (isSum) {
                    args.push_back(Cast(Int64Literal(types, 0), Ptr(types, accumulator.Acc)));
                }
                args.push_back(Int64Literal(types, accumulator.Width));
                args.push_back(column(static_cast<size_t>(inputColumnCount) + f));
                args.push_back(Oz::Ident("out_rowset"));
                args.push_back(Int64Literal(types, dataOwner));
                args.push_back(Int64Literal(types, maskOwner));
                if (isPrefix) {
                    args.push_back(Oz::Bool(types, funcs[f].PeerInclusive));
                }
                initArgs(f, args);
                builder.Stmt(Oz::Call(filler, std::move(args)));
            } else {
                throw NQumir::TError(
                    "BuildWindowMaterializeWrapperAst: unsupported window function " +
                    funcs[f].Func);
            }
        }
    };

    return BuildSortMaterializeWrapperAst(
        types, inputType,
        "window_materialize_row_ids",
        static_cast<int64_t>(funcs.size()),
        extraOwnerCount,
        emitWindowColumns,
        {
            {"carries", Ptr(types, QumirDbNamedType(types, "TRowSet"))},
            {"carry_count", types.MakeInteger()},
        });
}

NQumir::NAst::TExprPtr BuildWindowKeyComparatorAst(
    NQumir::NAst::TTypeFactory& types,
    std::string name,
    const std::vector<TSortRadixKeyInput>& keys)
{
    using namespace NQumir::NAst;
    namespace Oz = NKernel::NOz;

    auto i64Type = types.MakeInteger();
    auto boolType = types.Make<TBoolType>();
    auto rowSetPtrType = Ptr(types, QumirDbNamedType(types, "TRowSet"));

    Oz::TFunBuilder builder(std::move(name));
    builder
        .Param("store", rowSetPtrType)
        .Param("left_row_id", i64Type)
        .Param("right_row_id", i64Type)
        .Return(boolType);

    for (size_t i = 0; i < keys.size(); ++i) {
        const auto& key = keys[i];
        const auto columnIdx = Int64Literal(types, static_cast<int64_t>(key.ColumnIndex));
        const std::string leftValid = "left_valid_" + std::to_string(i);
        const std::string rightValid = "right_valid_" + std::to_string(i);

        builder
            .Var(leftValid, boolType)
            .Assign(leftValid, Oz::Call("sr_row_valid", {
                Oz::Ident("store"), Oz::Ident("left_row_id"), columnIdx,
            }))
            .Var(rightValid, boolType)
            .Assign(rightValid, Oz::Call("sr_row_valid", {
                Oz::Ident("store"), Oz::Ident("right_row_id"),
                Int64Literal(types, static_cast<int64_t>(key.ColumnIndex)),
            }))
            .Stmt(Oz::If(
                Oz::Bin(TOperator("!="), Oz::Ident(leftValid), Oz::Ident(rightValid)),
                Oz::Block({Oz::Return(Oz::Bool(types, false))})));

        std::vector<TExprPtr> compareStmts;
        if (SortKeyIsString(key.Type)) {
            compareStmts.push_back(Oz::If(
                Oz::Bin(TOperator("!="),
                    Oz::Call("sr_sort_compare", {
                        Oz::Ident("store"),
                        Int64Literal(types, static_cast<int64_t>(key.ColumnIndex)),
                        Oz::Ident("left_row_id"),
                        Oz::Ident("right_row_id"),
                        Int64Literal(types, 0),
                    }),
                    Int64Literal(types, 0)),
                Oz::Block({Oz::Return(Oz::Bool(types, false))})));
        } else if (SortKeyIsBool(key.Type)) {
            compareStmts.push_back(Oz::If(
                Oz::Bin(TOperator("!="),
                    Oz::Call("sr_load_bool_key", {
                        Oz::Ident("store"),
                        Oz::Ident("left_row_id"),
                        Int64Literal(types, static_cast<int64_t>(key.ColumnIndex)),
                    }),
                    Oz::Call("sr_load_bool_key", {
                        Oz::Ident("store"),
                        Oz::Ident("right_row_id"),
                        Int64Literal(types, static_cast<int64_t>(key.ColumnIndex)),
                    })),
                Oz::Block({Oz::Return(Oz::Bool(types, false))})));
        } else {
            auto coreType = SortValueIsBinInt(key.Type)
                ? BinIntStorageType(types)
                : SortCoreType(types, key.Type);
            if (!coreType) {
                throw NQumir::TError(
                    "BuildWindowKeyComparatorAst: unsupported key type " +
                    SqlTypeName(key.Type));
            }
            auto witness = [&]() {
                return Cast(Int64Literal(types, 0), Ptr(types, coreType));
            };
            compareStmts.push_back(Oz::If(
                Oz::Bin(TOperator("!="),
                    Oz::Call("sr_load_fixed_key", {
                        Oz::Ident("store"),
                        Oz::Ident("left_row_id"),
                        Int64Literal(types, static_cast<int64_t>(key.ColumnIndex)),
                        witness(),
                    }),
                    Oz::Call("sr_load_fixed_key", {
                        Oz::Ident("store"),
                        Oz::Ident("right_row_id"),
                        Int64Literal(types, static_cast<int64_t>(key.ColumnIndex)),
                        witness(),
                    })),
                Oz::Block({Oz::Return(Oz::Bool(types, false))})));
        }
        builder.Stmt(Oz::If(
            Oz::Ident(leftValid),
            Oz::Block(std::move(compareStmts))));
    }

    builder.Stmt(Oz::Return(Oz::Bool(types, true)));
    return std::move(builder).Build();
}

NQumir::NAst::TExprPtr BuildHeapTopKEntryAst(NQumir::NAst::TTypeFactory& types)
{
    using namespace NQumir::NAst;
    namespace Oz = NKernel::NOz;

    auto i64Type = types.MakeInteger();
    Oz::TFunBuilder builder("sort_select");
    builder
        .Param("store", Ptr(types, QumirDbNamedType(types, "TRowSet")))
        .Param("row_ids", Ptr(types, i64Type))
        .Param("size", i64Type)
        .Param("limit", i64Type)
        .Return(i64Type)
        .Stmt(Oz::Return(Oz::Call("heap_top_k", {
            Oz::Ident("row_ids"),
            Oz::Ident("size"),
            Oz::Ident("limit"),
            Oz::Ident("store"),
        })));
    return std::move(builder).Build();
}

// The two struct input schemas of a binary join kernel spec.
std::pair<const NQumir::NAst::TStructType*, const NQumir::NAst::TStructType*>
JoinInputTypes(
    const NKernel::TOperatorKernelSpec& spec,
    const std::string& caller,
    std::string_view operatorName = "join")
{
    using namespace NQumir::NAst;
    if (spec.Kind != NKernel::EOperatorKernelKind::Binary || spec.OperatorName != operatorName) {
        throw NQumir::TError(caller + ": expected " + std::string(operatorName) + " kernel spec");
    }
    if (spec.InputSchemas.size() != 2) {
        throw NQumir::TError(caller + ": expected two input schemas");
    }
    auto leftType = TMaybeType<TStructType>(spec.InputSchemas[0]);
    auto rightType = TMaybeType<TStructType>(spec.InputSchemas[1]);
    if (!leftType || !rightType) {
        throw NQumir::TError(caller + ": input schemas must be structs");
    }
    return {
        leftType.Cast(),
        rightType.Cast(),
    };
}

std::vector<TJoinKey> JoinKeysOf(const NKernel::TOperatorKernelSpec& spec) {
    std::vector<TJoinKey> keys;
    keys.reserve(spec.JoinKeys.size());
    for (const auto& key : spec.JoinKeys) {
        keys.push_back({key.Left.Name, key.Right.Name, key.NullsEqual});
    }
    return keys;
}

// The key descriptor of an equi-join, with each key's NULL-safe flag. Throws
// on incompatible types or missing columns.
NKernel::TJoinKeyDescriptor JoinKeyDescriptorOf(
    NQumir::NAst::TTypeFactory& types,
    const NQumir::NAst::TStructType& leftType,
    const NQumir::NAst::TStructType& rightType,
    const std::vector<TJoinKey>& keys)
{
    std::vector<std::pair<std::string, std::string>> keyNames;
    keyNames.reserve(keys.size());
    for (const auto& key : keys) {
        keyNames.emplace_back(key.Left, key.Right);
    }
    auto keyDesc = NKernel::BuildJoinKeyDescriptor(types, leftType, rightType, keyNames);
    for (size_t i = 0; i < keys.size(); ++i) {
        keyDesc.Fields[i].NullsEqual = keys[i].NullsEqual;
    }
    return keyDesc;
}

// The head of a join program: key type declarations, the string operations
// the key overloads call (when a key or the output has strings), then the
// per-key overloads (rh_hash, rh_key_equal).
void AppendJoinKeyDecls(
    NKernel::TQueryModules& modules,
    std::vector<NQumir::NAst::TExprPtr>& program,
    const NKernel::TJoinKeyDescriptor& keyDesc,
    bool hasString,
    const std::string& caller)
{
    for (auto& f : NKernel::GenJoinKeyTypeDecls(keyDesc)) {
        program.push_back(std::move(f));
    }
    if (hasString || keyDesc.HasDistinctLookupType()) {
        AppendKernelLibrary(modules, program, "aggregation", "string_ops.oz", caller);
    }
    for (auto& f : NKernel::GenJoinKeyOpsFunDecls(modules.Types(), keyDesc)) {
        program.push_back(std::move(f));
    }
}

} // namespace

namespace {

// `name`(store, left_id, right_id) -> bool: whether the left row comes first by
// `keys`. Equal keys compare by packed row id when rowIdTieBreak is set, else
// the left row does not come first.
NQumir::NAst::TExprPtr BuildRowIdLessAst(
    NQumir::NAst::TTypeFactory& types,
    const std::vector<TSortRadixKeyInput>& keys,
    std::string name,
    bool rowIdTieBreak)
{
    using namespace NQumir::NAst;
    namespace Oz = NKernel::NOz;

    auto i64Type = types.MakeInteger();
    auto rowSetType = QumirDbNamedType(types, "TRowSet");
    auto rowSetPtrType = Ptr(types, rowSetType);
    auto columnPtrType = Ptr(types, QumirDbNamedType(types, "TColumn"));

    Oz::TFunBuilder builder(std::move(name));
    builder
        .Param("store", rowSetPtrType)
        .Param("left_id", i64Type)
        .Param("right_id", i64Type)
        .Return(types.Make<TBoolType>())
        .Var("left_batch", i64Type)
        .Assign("left_batch", Oz::Bin(
            TOperator(">>"), Oz::Ident("left_id"), Int64Literal(types, 32)))
        .Var("right_batch", i64Type)
        .Assign("right_batch", Oz::Bin(
            TOperator(">>"), Oz::Ident("right_id"), Int64Literal(types, 32)))
        .Var("left_row", i64Type)
        .Assign("left_row", Low32(types, Oz::Ident("left_id")))
        .Var("right_row", i64Type)
        .Assign("right_row", Low32(types, Oz::Ident("right_id")))
        .Var("left_row_set", rowSetType)
        .Assign("left_row_set", Oz::Index("store", Oz::Ident("left_batch")))
        .Var("right_row_set", rowSetType)
        .Assign("right_row_set", Oz::Index("store", Oz::Ident("right_batch")))
        .Var("left_cols", columnPtrType)
        .Assign("left_cols", Field(Oz::Ident("left_row_set"), "Columns"))
        .Var("right_cols", columnPtrType)
        .Assign("right_cols", Field(Oz::Ident("right_row_set"), "Columns"));

    AppendSortLessBody(
        types, builder, keys,
        "left_cols", "left_row",
        "right_cols", "right_row",
        rowIdTieBreak
            ? Oz::Bin(TOperator("<"), Oz::Ident("left_id"), Oz::Ident("right_id"))
            : Oz::Bool(types, false));

    return std::move(builder).Build();
}

} // namespace

NQumir::NAst::TExprPtr BuildSortRowIdLessAst(
    NQumir::NAst::TTypeFactory& types,
    const std::vector<TSortRadixKeyInput>& keys)
{
    if (keys.empty()) {
        throw NQumir::TError("BuildSortRowIdLessAst: empty key list");
    }
    // Overloads heap_less on the store pointer, so the heap items stay bare
    // packed row ids instead of carrying the store in every element.
    return BuildRowIdLessAst(types, keys, "heap_less", true);
}

NQumir::NAst::TExprPtr BuildWindowProgramAst(
    NKernel::TQueryModules& modules,
    const std::vector<TSortRadixKeyInput>& keys,
    const NQumir::NAst::TStructType& inputType,
    const std::vector<TSortRadixKeyInput>& partitionKeys,
    const std::vector<TSortRadixKeyInput>& orderKeys,
    const std::vector<TWindowFuncInput>& funcs,
    bool rangeEntries,
    std::string_view topFunc)
{
    using namespace NQumir::NAst;
    using namespace NQumir::NAst::NLiterals;
    auto& types = modules.Types();
    if (keys.empty()) {
        throw NQumir::TError("BuildWindowProgramAst: empty key list");
    }
    std::vector<TExprPtr> programStmts;
    AppendKernelLibrary(modules, programStmts, "state", "window.oz", "BuildWindowProgramAst");
    AppendKernelLibrary(modules, programStmts, "sort", "radix.oz", "BuildWindowProgramAst", true);
    AppendKernelLibrary(modules, programStmts, "sort", "sort_rowids.oz", "BuildWindowProgramAst", true);
    AddSortMaterializeLibrary(modules, programStmts, "BuildWindowProgramAst");
    programStmts.push_back(BuildWindowKeyComparatorAst(
        types, "window_same_partition", partitionKeys));
    programStmts.push_back(BuildWindowKeyComparatorAst(
        types, "window_same_order", orderKeys));
    AppendKernelLibrary(modules, programStmts, "sort", "window.oz", "BuildWindowProgramAst", true);
    if (rangeEntries) {
        // The routing orders rows as the radix sort does, so a range holds
        // whole peer groups (wiki Window-parallelism).
        programStmts.push_back(BuildRowIdLessAst(types, keys, "window_key_less", false));
        AppendKernelLibrary(modules, programStmts, "sort", "window_carry.oz", "BuildWindowProgramAst", true);
        programStmts.push_back(BuildWindowTailAddAst(types, inputType, funcs));
        programStmts.push_back(BuildWindowCarryStepAst(types, inputType, funcs));
        AppendKernelLibrary(modules, programStmts, "sort", "window_range.oz", "BuildWindowProgramAst", true);
    }
    programStmts.push_back(BuildWindowMaterializeWrapperAst(
        types, inputType, funcs, rangeEntries));
    // Nullable keys need the null-aware radix (nulls segregated to FIRST/LAST);
    // the non-nullable variant would bucket NULL rows by raw value bytes and
    // scatter a partition.
    const bool nullable = std::any_of(keys.begin(), keys.end(),
        [](const TSortRadixKeyInput& key) { return IsNullableType(key.Type); });
    programStmts.push_back(BuildWindowRunAst(types, keys, nullable));
    if (rangeEntries) {
        programStmts.push_back(BuildSortMaterializeWrapperAst(
            types, inputType, "qdb_window_range_gather"));
    }
    if (!topFunc.empty()) {
        // window_keep_top keeps rank or row_number; a dense_rank bound would
        // need more rows than rank keeps.
        if (topFunc != "rank" && topFunc != "row_number") {
            throw NQumir::TError("BuildWindowProgramAst: no window top K for " + std::string(topFunc));
        }
        programStmts.push_back(BuildWindowTopAst(types, keys, nullable, topFunc == "row_number"));
    }
    AppendStageEntries(types, programStmts, "window",
        {FunctionSlot("window_run"), WindowTopSlot(types, !topFunc.empty())}, /*watermarks=*/false);
    return NQumir::MakeIntrusive<TBlockExpr>(NQumir::TLocation{}, std::move(programStmts));
}

namespace {

// The slots of the sort stage: sort_run, then a top-sort's update and select,
// null for a full sort, which generates neither.
std::vector<NQumir::NAst::TExprPtr> SortStageSlots(NQumir::NAst::TTypeFactory& types, bool top)
{
    using namespace NQumir::NAst;
    namespace Oz = NKernel::NOz;

    std::vector<TExprPtr> slots = {FunctionSlot("sort_run")};
    if (top) {
        slots.push_back(FunctionSlot("sort_update"));
        slots.push_back(FunctionSlot("sort_select"));
        return slots;
    }
    auto i64Type = types.MakeInteger();
    auto rowSetType = QumirDbNamedType(types, "TRowSet");
    auto rowSetPtr = Ptr(types, rowSetType);
    auto i64Ptr = Ptr(types, i64Type);
    auto u32Ptr = Ptr(types, types.MakeInteger(TIntegerType::U32));
    auto u8Ptr = Ptr(types, types.MakeInteger(TIntegerType::U8));
    auto update = Ptr(types, types.MakeFunction(
        {rowSetPtr, rowSetPtr, i64Ptr, i64Ptr, u32Ptr, i64Type, types.Make<TBoolType>(),
         u8Ptr, u32Ptr, i64Type, types.MakeReference(rowSetType)},
        i64Type));
    auto select = Ptr(types, types.MakeFunction({rowSetPtr, i64Ptr, i64Type, i64Type}, i64Type));
    slots.push_back(Oz::Cast(Oz::TypedInt(types, 0, i64Type), update));
    slots.push_back(Oz::Cast(Oz::TypedInt(types, 0, i64Type), select));
    return slots;
}

} // namespace

NQumir::NAst::TExprPtr BuildSortProgramAst(
    NKernel::TQueryModules& modules,
    const std::vector<TSortRadixKeyInput>& keys,
    const NQumir::NAst::TStructType& inputType,
    bool top)
{
    using namespace NQumir::NAst;
    auto& types = modules.Types();
    if (keys.empty()) {
        throw NQumir::TError("BuildSortProgramAst: empty key list");
    }
    // Nullable keys need the null-aware radix order for every key.
    const bool nullable = std::any_of(keys.begin(), keys.end(),
        [](const TSortRadixKeyInput& key) { return IsNullableType(key.Type); });
    std::vector<TExprPtr> program;
    AppendKernelLibrary(modules, program, "state", "sort.oz", "BuildSortProgramAst");
    AppendKernelLibrary(modules, program, "sort", "radix.oz", "BuildSortProgramAst", true);
    AppendKernelLibrary(modules, program, "sort", "sort_rowids.oz", "BuildSortProgramAst", true);
    AddSortMaterializeLibrary(modules, program, "BuildSortProgramAst");
    program.push_back(BuildSortMaterializeWrapperAst(types, inputType));
    program.push_back(BuildSortRunWrapperAst(types, "sort_run", keys, nullable, "sort_materialize_row_ids"));
    if (top) {
        program.push_back(BuildTopSortTempBeforeStateAst(types, keys));
        program.push_back(BuildTopSortMergePicksAst(types));
        program.push_back(BuildTopSortUpdateAst(types, keys));
        AppendKernelLibrary(modules, program, "sort", "heap.oz", "BuildSortProgramAst", true);
        program.push_back(BuildSortRowIdLessAst(types, keys));
        program.push_back(BuildHeapTopKEntryAst(types));
    }
    AppendStageEntries(types, program, "sort", SortStageSlots(types, top), /*watermarks=*/false);
    return NQumir::MakeIntrusive<TBlockExpr>(NQumir::TLocation{}, std::move(program));
}

TGeneratedKernel TKernelCompiler::CompileRuntimeFilter() {
    using namespace NQumir::NAst;
    // Type declarations go first, as in a source file.
    std::vector<TExprPtr> programStmts;
    std::vector<TExprPtr> functions;
    for (const auto& [kind, name] : {
        std::pair{"sort", "radix.oz"},
        std::pair{"aggregation", "swiss_group.oz"},
        std::pair{"join", "runtime_filter.oz"}})
    {
        auto library = Annotation_.Modules->KernelLibrary(kind, name);
        if (!library) {
            throw NQumir::TError("CompileRuntimeFilter: " + library.error().ToString());
        }
        for (auto& stmt : *library) {
            (TMaybeNode<TTypeDeclStmt>(stmt) ? programStmts : functions)
                .push_back(std::move(stmt));
        }
    }
    programStmts.insert(programStmts.end(),
        std::make_move_iterator(functions.begin()), std::make_move_iterator(functions.end()));
    auto ast = NQumir::MakeIntrusive<TBlockExpr>(
        NQumir::TLocation{}, std::move(programStmts));
    PrintKernelAst(Diagnostics_, "runtime-filter", ast);
    auto kernel = EmitKernel("runtime-filter",
        {RuntimeFilterKernelEntrypoints.begin(), RuntimeFilterKernelEntrypoints.end()},
        std::move(ast));
    FinishKernelDiagnostics(Diagnostics_);

    return kernel;
}

NQumir::NAst::TExprPtr TKernelCompiler::BuildFilterProgram(
    const NKernel::TOperatorKernelSpec& spec)
{
    auto& types = *Types_;
    using namespace NQumir::NAst;

    if (spec.InputSchemas.empty() || spec.Expressions.empty()) {
        throw std::logic_error("filter kernel spec is incomplete");
    }
    auto inputType = TMaybeType<TStructType>(spec.InputSchemas[0]);
    if (!inputType) {
        throw std::logic_error("filter kernel input must have TStructType");
    }
    const auto& fields = inputType.Cast()->Fields;

    std::unordered_map<std::string, int32_t> fieldIndices;
    for (int32_t i = 0; i < static_cast<int32_t>(fields.size()); ++i) {
        fieldIndices[fields[i].first] = i;
    }

    auto columnType = QumirDbNamedType(types, "TColumn");
    auto rowSetType = QumirDbNamedType(types, "TRowSet");
    auto stringViewType = QumirDbNamedType(types, "StringView");

    std::vector<TExprPtr> conjuncts;
    conjuncts.reserve(spec.Expressions.size());
    for (const auto& conjunct : spec.Expressions) {
        conjuncts.push_back(ClonePredicate(conjunct));
    }
    auto kernelAst = NKernel::BuildFilterProgramAst(
        types, std::move(conjuncts), *inputType.Cast(), fieldIndices, columnType,
        rowSetType, stringViewType, spec.DictTables);
    if (!kernelAst) {
        throw NQumir::TError(
            "CompilePipeline: " + kernelAst.error().ToString());
    }

    if (Diagnostics_) {
        NKernel::PrintKernelSpec(*Diagnostics_, spec);
    }
    PrintKernelAst(Diagnostics_, "filter", *kernelAst);
    return *kernelAst;
}

NQumir::NAst::TExprPtr TKernelCompiler::BuildProjectProgram(
    const NKernel::TOperatorKernelSpec& spec)
{
    auto& types = *Types_;
    using namespace NQumir::NAst;

    if (spec.InputSchemas.empty()) {
        throw std::logic_error("project kernel spec is missing input schema");
    }
    auto inputType = TMaybeType<TStructType>(spec.InputSchemas[0]);
    if (!inputType) {
        throw std::logic_error("project kernel input must have TStructType");
    }
    auto outputType = TMaybeType<TStructType>(spec.OutputSchema);
    if (!outputType) {
        throw std::logic_error("project kernel output must have TStructType");
    }
    const auto& fields = inputType.Cast()->Fields;
    std::vector<NQumir::NAst::TTypePtr> computedTypes;
    computedTypes.reserve(outputType.Cast()->Fields.size());
    for (const auto& field : outputType.Cast()->Fields) {
        computedTypes.push_back(field.second);
    }

    std::unordered_map<std::string, int32_t> fieldIndices;
    for (int32_t i = 0; i < static_cast<int32_t>(fields.size()); ++i) {
        fieldIndices[fields[i].first] = i;
    }

    auto columnType = QumirDbNamedType(types, "TColumn");
    auto rowSetType = QumirDbNamedType(types, "TRowSet");
    auto stringViewType = QumirDbNamedType(types, "StringView");

    std::vector<NQumir::NAst::TExprPtr> cloned;
    cloned.reserve(spec.Expressions.size());
    for (const auto& expr : spec.Expressions) {
        cloned.push_back(ClonePredicate(expr));
    }

    auto kernelAst = NKernel::GenProjectKernelAst(
        types, std::move(cloned), computedTypes, *inputType.Cast(), fieldIndices,
        columnType, rowSetType, stringViewType, spec.DictTables);

    if (Diagnostics_) {
        NKernel::PrintKernelSpec(*Diagnostics_, spec);
    }
    PrintKernelAst(Diagnostics_, "project", kernelAst);
    return kernelAst;
}

TPipelineKernel TKernelCompiler::CompilePipeline(
    const std::vector<TPipelineStepSpec>& steps, const TPipelineSinkSpec* sink)
{
    using namespace NQumir::NAst;
    auto& types = *Types_;
    // A step's program: its entry point, and the function that fills its dictionary tables.
    auto stepProgram = [&](EPipelineStepKind kind, const NKernel::TOperatorKernelSpec& spec) {
        const std::string name = kind == EPipelineStepKind::Filter ? "filter" : "project";
        TGeneratedKernel program{
            .Name = name,
            .Entrypoints = {name + "_entry"},
            .Ast = kind == EPipelineStepKind::Filter ? BuildFilterProgram(spec) : BuildProjectProgram(spec),
        };
        if (!spec.DictTables.empty()) {
            program.Entrypoints.push_back(name + "_tables");
        }
        return program;
    };
    std::vector<TGeneratedKernel> programs;
    for (const auto& step : steps) {
        programs.push_back(stepProgram(step.Kind, *step.Spec));
    }
    const bool partial = sink && sink->Kind == EPipelineSinkKind::PartialAggregate;
    const bool windowed = sink && sink->Kind == EPipelineSinkKind::WindowedAggregate;
    const std::string sinkOp = partial ? "partial_aggregate" : windowed ? "windowed_aggregate" : "aggregate";
    std::optional<TAggregateKernelMeta> table;
    if (sink) {
        auto program = BuildAggregateProgram(*sink->Spec, sinkOp);
        programs.push_back({
            .Name = "aggregate",
            .Entrypoints = {"aggregate_dispatch", "aggregate_finalize"},
            .Ast = std::move(program.Ast),
        });
        table = std::move(program.Meta);
        if (sink->PassThrough) {
            programs.push_back(stepProgram(EPipelineStepKind::Project, *sink->PassThrough));
        }
    }
    std::vector<TGeneratedKernel*> kernels;
    for (auto& program : programs) {
        kernels.push_back(&program);
    }
    // The steps name their entry points alike: the fusion renames all but the first.
    auto fused = BuildFusedProgram(kernels, "__qdb_pl");
    auto& stmts = TMaybeNode<TBlockExpr>(fused.Program).Cast()->Stmts;
    AppendKernelLibrary(*Annotation_.Modules, stmts, "state", "pipeline.oz", "CompilePipeline", true);

    const auto ptrU8 = Ptr(types, types.MakeInteger(TIntegerType::U8));
    const auto rowSet = QumirDbNamedType(types, "TRowSet");
    NKernel::NOz::TFunBuilder create("pipeline_create");
    create
        .Param("params", Ptr(types, QumirDbNamedType(types, "KernelParams")))
        .Return(ptrU8)
        .Var("pipeline", ptrU8)
        .Assign("pipeline", NKernel::NOz::Call("qdb_pipeline_create", {NKernel::NOz::Ident("params")}));
    const auto ptrI8 = Ptr(types, types.MakeInteger(TIntegerType::I8));
    const auto tablesType = Ptr(types, types.MakeFunction(
        {types.MakeReference(rowSet), ptrI8, Ptr(types, ptrI8), Ptr(types, ptrU8)}, types.Make<TVoidType>()));
    auto addStep = [&](EPipelineStepKind kind, const std::vector<std::string>& entries, size_t tables) {
        create.Stmt(NKernel::NOz::Call(
            kind == EPipelineStepKind::Filter ? "qdb_pipeline_filter" : "qdb_pipeline_project",
            {NKernel::NOz::Ident("pipeline"), FunctionSlot(entries[0]),
             entries.size() > 1 ? FunctionSlot(entries[1]) : NKernel::NOz::NullPtr(types, tablesType),
             NKernel::NOz::Int(types, static_cast<int64_t>(tables))}));
    };
    for (size_t i = 0; i < steps.size(); ++i) {
        addStep(steps[i].Kind, fused.UniqueEntrypoints[i], steps[i].Spec->DictTables.size());
    }
    if (sink) {
        AppendKernelLibrary(*Annotation_.Modules, stmts, "state", "aggregate.oz", "CompilePipeline", true);
        const auto& tableEntries = fused.UniqueEntrypoints[steps.size()];
        AppendStageEntries(types, stmts, sinkOp, {FunctionSlot(tableEntries[0]), FunctionSlot(tableEntries[1])},
            /*watermarks=*/windowed);
        auto passing = NKernel::NOz::NullPtr(
            types, Ptr(types, types.MakeFunction({ptrU8}, types.Make<TBoolType>())));
        if (partial) {
            NKernel::NOz::TFunBuilder forward("pipeline_sink_passing");
            forward
                .Param("state", ptrU8)
                .Return(types.Make<TBoolType>())
                .Stmt(NKernel::NOz::Return(NKernel::NOz::Call(
                    "qdb_partial_aggregate_passing", {NKernel::NOz::Ident("state")})));
            stmts.push_back(std::move(forward).Build());
            passing = FunctionSlot("pipeline_sink_passing");
        }
        create.Stmt(NKernel::NOz::Call("qdb_pipeline_sink", {
            NKernel::NOz::Ident("pipeline"),
            NKernel::NOz::Call(sinkOp + "_create",
                {NKernel::NOz::Call("qdb_pipeline_part", {NKernel::NOz::Ident("pipeline")})}),
            FunctionSlot(sinkOp + "_execute"),
            FunctionSlot(sinkOp + "_flush"),
            std::move(passing)}));
        if (sink->PassThrough) {
            addStep(EPipelineStepKind::Project, fused.UniqueEntrypoints.back(), sink->PassThrough->DictTables.size());
        }
    }
    create.Stmt(NKernel::NOz::Return(NKernel::NOz::Ident("pipeline")));
    stmts.push_back(std::move(create).Build());
    NKernel::NOz::TFunBuilder execute("pipeline_execute");
    execute
        .Param("state", ptrU8)
        .Param("port", types.MakeInteger())
        .Param("input", Ptr(types, rowSet))
        .Param("output", types.MakeReference(rowSet))
        .Return(types.MakeInteger())
        .Stmt(NKernel::NOz::Return(NKernel::NOz::Call("qdb_pipeline_execute", {
            NKernel::NOz::Ident("state"), NKernel::NOz::Ident("port"),
            NKernel::NOz::Ident("input"), NKernel::NOz::Ident("output")})));
    stmts.push_back(std::move(execute).Build());
    stmts.push_back(NKernel::GenStageFlushAst(types, "pipeline", /*watermarks=*/true));

    PrintKernelAst(Diagnostics_, "pipeline", fused.Program);
    auto kernel = EmitKernel("pipeline", StageEntrypoints("pipeline"), std::move(fused.Program));
    FinishKernelDiagnostics(Diagnostics_);
    if (table) {
        table->Kernel = kernel.Index;
        if (Sink_) {
            (*Sink_)[kernel.Index].AggStringMetadataBuffers = table->StringMetadataBuffers;
        }
    }
    return {.Kernel = std::move(kernel), .Sink = std::move(table)};
}

TGeneratedKernel TKernelCompiler::CompileSort(
    const std::vector<TSortRadixKeyInput>& keys,
    const NQumir::NAst::TStructType& inputType,
    bool top)
{
    auto program = BuildSortProgramAst(*Annotation_.Modules, keys, inputType, top);
    PrintKernelAst(Diagnostics_, "sort", program);
    auto kernel = EmitKernel("sort", StageEntrypoints("sort"), std::move(program));
    FinishKernelDiagnostics(Diagnostics_);
    return kernel;
}

TGeneratedKernel TKernelCompiler::CompileWindow(
    const std::vector<TSortRadixKeyInput>& keys,
    const NQumir::NAst::TStructType& inputType,
    const std::vector<TSortRadixKeyInput>& partitionKeys,
    const std::vector<TSortRadixKeyInput>& orderKeys,
    const std::vector<TWindowFuncInput>& funcs,
    bool rangeEntries,
    std::string_view topFunc)
{
    using namespace NQumir::NAst;
    if (keys.empty()) {
        throw NQumir::TError("CompileWindow: empty key list");
    }
    // A key range of the range scheme keeps no top K.
    if (rangeEntries && !topFunc.empty()) {
        throw NQumir::TError("CompileWindow: a bounded window has no range entries");
    }

    auto program = BuildWindowProgramAst(
        *Annotation_.Modules, keys, inputType, partitionKeys, orderKeys, funcs, rangeEntries, topFunc);
    PrintKernelAst(Diagnostics_, "window", program);

    auto entries = StageEntrypoints("window");
    if (rangeEntries) {
        // In TWindowRangeDispatch order.
        entries.insert(entries.end(), {
            "qdb_window_range_route",
            "qdb_window_range_carries",
            "qdb_window_range_gather",
        });
    }
    auto kernel = EmitKernel("window", std::move(entries), std::move(program));
    FinishKernelDiagnostics(Diagnostics_);
    return kernel;
}

TKernelCompiler::TWindowRangeDispatch BindWindowRange(std::shared_ptr<TKernelSlot> slot)
{
    return {.Slot = std::move(slot)};
}

int64_t TKernelCompiler::TWindowRangeDispatch::Route(
    TRowSet* store, int64_t* splitters, int64_t splitterCount, int64_t batch,
    int64_t* ranges, int64_t* offsets, int64_t* rowIds, TRowSet* tails) const
{
    using TFn = int64_t(*)(
        TRowSet*, int64_t*, int64_t, int64_t, int64_t*, int64_t*, int64_t*, TRowSet*);
    return Slot->Call<TFn>(3,
        store, splitters, splitterCount, batch, ranges, offsets, rowIds, tails);
}

int64_t TKernelCompiler::TWindowRangeDispatch::Carries(
    TRowSet* store, int64_t* splitters, int64_t splitterCount,
    TRowSet* tails, TRowSet* carries) const
{
    using TFn = int64_t(*)(TRowSet*, int64_t*, int64_t, TRowSet*, TRowSet*);
    return Slot->Call<TFn>(4, store, splitters, splitterCount, tails, carries);
}

int64_t TKernelCompiler::TWindowRangeDispatch::Gather(
    TRowSet* store, int64_t* rowIds, int64_t start, int64_t limit, TRowSet* output) const
{
    using TFn = int64_t(*)(TRowSet*, int64_t*, int64_t, int64_t, TRowSet*);
    return Slot->Call<TFn>(5, store, rowIds, start, limit, output);
}

namespace {

// hop_sort orders the row ids by the radix sort and gathers them through the row-id
// materializer of the sort operator, so a sorted batch has the layout of a sort's output.
NQumir::NAst::TExprPtr BuildHopProgramAst(
    NKernel::TQueryModules& modules,
    const NQumir::NAst::TStructType& inputType,
    int32_t timeColumn,
    const NQumir::NAst::TTypePtr& timeType)
{
    using namespace NQumir::NAst;
    using namespace NQumir::NAst::NLiterals;
    namespace Oz = NKernel::NOz;
    auto& types = modules.Types();

    auto i64Type = types.MakeInteger();
    auto ptrI8Type = Ptr(types, types.MakeInteger(TIntegerType::I8));
    auto ptrI64Type = Ptr(types, i64Type);
    auto ptrU32Type = Ptr(types, types.MakeInteger(TIntegerType::U32));
    auto rowSetType = QumirDbNamedType(types, "TRowSet");

    std::vector<TExprPtr> program;
    AppendKernelLibrary(modules, program, "sort", "radix.oz", "BuildHopProgramAst");
    AppendKernelLibrary(modules, program, "sort", "sort_rowids.oz", "BuildHopProgramAst", true);
    AddSortMaterializeLibrary(modules, program, "BuildHopProgramAst");
    AppendKernelLibrary(modules, program, ".", "hop.oz", "BuildHopProgramAst", true);
    program.push_back(BuildSortMaterializeWrapperAst(types, inputType, "hop_gather"));

    Oz::TFunBuilder fill("hop_window_start");
    fill
        .Param("out", ptrI8Type)
        .Param("rows", i64Type)
        .Param("start", i64Type)
        .Return(types.Make<TVoidType>())
        .Stmt(Oz::Call("hop_fill_window_start", {
            Oz::Cast(Oz::Ident("out"), Ptr(types, timeType)),
            Oz::Ident("rows"),
            Oz::Ident("start"),
        }));
    program.push_back(std::move(fill).Build());

    const auto allocate = [&](TExprPtr bytes, TTypePtr type) {
        return Oz::Cast(Oz::Call("qdb_alloc", {std::move(bytes)}), std::move(type));
    };
    const auto release = [&](const std::string& name) {
        return Oz::Call("qdb_free", {Oz::Cast(Oz::Ident(name), ptrI8Type)});
    };
    const TSortRadixKeyInput timeKey{.ColumnIndex = timeColumn, .Type = inputType.Fields[timeColumn].second};
    const auto workSlots = RowIdSortOf(*ValueTypeOf(timeKey.Type)).WorkSlots;
    // A batch of only selected rows with a time, in time order, is windowed as it is; the
    // host drops an empty one. Eager | and & of bytes, as every side is total.
    const auto u8Type = types.MakeInteger(TIntegerType::U8);
    const auto byte = [&](TExprPtr flag) {
        return Oz::Cast(std::move(flag), u8Type);
    };
    auto asIs = Oz::Bin("!="_op,
        Oz::Bin("|"_op,
            byte(Oz::Bin("=="_op, Oz::Ident("n"), Int64Literal(types, 0))),
            Oz::Bin("&"_op,
                byte(Oz::Ident("sorted")),
                byte(Oz::Bin("=="_op,
                    Oz::Ident("n"), Oz::Field(Oz::Index("input", Int64Literal(types, 0)), "RowCount"))))),
        Oz::TypedInt(types, 0, u8Type));
    // The radix sort is stable, so rows of equal times keep their order.
    auto sortIds = Oz::Block({
        Oz::Var("work", ptrI64Type),
        Oz::Assign("work", allocate(
            Oz::Mul(Oz::Ident("n"), Int64Literal(types, workSlots * sizeof(int64_t))), ptrI64Type)),
        Oz::Var("counts", ptrU32Type),
        Oz::Assign("counts", allocate(Int64Literal(types, 256 * sizeof(uint32_t)), ptrU32Type)),
        BuildRowIdSortCall(types, timeKey, false, BoolConst(types, false), nullptr, "input"),
        release("work"),
        release("counts"),
    });
    Oz::TFunBuilder sort("hop_sort");
    sort
        .Param("input", Ptr(types, rowSetType))
        .Param("out", types.MakeReference(rowSetType))
        .Return(i64Type)
        .Var("sorted", types.Make<TBoolType>())
        .Var("n", i64Type)
        .Assign("n", Oz::Call("hop_scan_rows", {
            Oz::Ident("input"),
            Int64Literal(types, timeColumn),
            Oz::Ident("sorted"),
            Oz::Cast(Int64Literal(types, 0), Ptr(types, timeType)),
        }))
        .Stmt(Oz::If(std::move(asIs), Oz::Block({Oz::Return(Oz::Ident("n"))})))
        .Var("row_ids", ptrI64Type)
        .Assign("row_ids", allocate(Oz::Mul(Oz::Ident("n"), Int64Literal(types, sizeof(int64_t))), ptrI64Type))
        .Assign("n", Oz::Call("hop_select_rows", {
            Oz::Ident("input"),
            Int64Literal(types, timeColumn),
            Oz::Ident("row_ids"),
        }))
        .Stmt(Oz::If(Oz::Unary("!"_op, Oz::Ident("sorted")), std::move(sortIds)))
        .Assign("n", Oz::Call("hop_gather", {
            Oz::Ident("input"),
            Oz::Ident("row_ids"),
            Int64Literal(types, 0),
            Oz::Ident("n"),
            Oz::Ident("out"),
        }))
        .Stmt(release("row_ids"))
        .Stmt(Oz::Return(Oz::Ident("n")));
    program.push_back(std::move(sort).Build());
    return NQumir::MakeIntrusive<TBlockExpr>(NQumir::TLocation{}, std::move(program));
}

} // namespace

TKernelCompiler::THopDispatch TKernelCompiler::CompileHop(
    const NQumir::NAst::TStructType& inputType, int32_t timeColumn)
{
    using namespace NQumir::NAst;
    auto& types = *Types_;
    if (timeColumn < 0 || static_cast<size_t>(timeColumn) >= inputType.Fields.size()) {
        throw std::logic_error("CompileHop: no time column " + std::to_string(timeColumn));
    }
    const auto& timeType = inputType.Fields[timeColumn].second;
    auto coreType = SortCoreType(types, timeType);
    if (!coreType || !MaybeIntegerType(coreType)) {
        throw NQumir::TError(
            "hop: the time column must be an integer, a DATE or a TIMESTAMP, not " + SqlTypeName(timeType));
    }

    auto program = BuildHopProgramAst(*Annotation_.Modules, inputType, timeColumn, coreType);
    PrintKernelAst(Diagnostics_, "hop", program);
    // In THopDispatch order.
    auto kernel = EmitKernel(
        "hop", {"hop_window_start", "hop_sort", "hop_rebase_string_offsets"}, std::move(program));
    FinishKernelDiagnostics(Diagnostics_);

    auto dispatch = BindHop(kernel.Slot);
    dispatch.Kernel = kernel.Index;
    return dispatch;
}

TKernelCompiler::THopDispatch BindHop(std::shared_ptr<TKernelSlot> slot)
{
    return {.Slot = std::move(slot)};
}

void TKernelCompiler::THopDispatch::FillWindowStart(char* out, int64_t rows, uint64_t start) const
{
    using TFn = void(*)(char*, int64_t, int64_t);
    // The kernel truncates the word to the time type, so a u64 start passes as its bits.
    Slot->Call<TFn>(0, out, rows, static_cast<int64_t>(start));
}

int64_t TKernelCompiler::THopDispatch::Sort(TRowSet* input, TRowSet* output) const
{
    using TFn = int64_t(*)(TRowSet*, TRowSet*);
    return Slot->Call<TFn>(1, input, output);
}

void TKernelCompiler::THopDispatch::RebaseStringOffsets(
    const void* offsets, int64_t width, int64_t rows, char* out) const
{
    using TFn = void(*)(const void*, int64_t, int64_t, char*);
    Slot->Call<TFn>(2, offsets, width, rows, out);
}

TGeneratedKernel TKernelCompiler::CompileSumRuns(const NKernel::TOperatorKernelSpec& spec)
{
    namespace Oz = NKernel::NOz;
    using namespace NQumir::NAst;
    const auto output = TMaybeType<TStructType>(spec.OutputSchema);
    if (spec.Keys.size() != 1 || spec.Keys.front().Columns.size() != 1 ||
        spec.Aggregates.size() != 1 || spec.Aggregates.front().Func != "sum" ||
        !spec.Aggregates.front().HasArg || !output || output.Cast()->Fields.size() != 2)
    {
        throw NQumir::TError("CompileSumRuns: expected a sum grouped by one column");
    }
    auto& types = *Types_;
    const auto& key = spec.Keys.front().Columns.front();
    const auto& arg = spec.Aggregates.front().Arg;
    auto i64 = types.MakeInteger();
    auto rowSet = types.MakeReference(QumirDbNamedType(types, "TRowSet"));
    auto witness = [&](const TTypePtr& type) {
        auto physical = HasBinIntLayout(type) ? types.MakeInteger(TIntegerType::I128)
            : PhysicalValueType(types, type);
        return Oz::Cast(Oz::TypedInt(types, 0, i64), types.MakePointer(physical));
    };

    auto program = Annotation_.Modules->KernelLibrary("aggregation", "sum_runs.oz");
    if (!program) {
        throw program.error();
    }
    Oz::TFunBuilder entry("sum_runs_entry");
    entry.Param("input", rowSet).Param("output", rowSet).Return(i64)
        .Stmt(Oz::Return(Oz::Call("aggregate_sum_runs", {
            Oz::Ident("input"), Oz::Ident("output"),
            Oz::TypedInt(types, key.Index, i64), Oz::TypedInt(types, arg.Index, i64),
            witness(key.Type), witness(arg.Type),
            witness(output.Cast()->Fields[1].second),
        })));
    program->push_back(std::move(entry).Build());

    // The stage entries of the kernel ABI: kernel/state/sum_runs.oz runs them,
    // calling sum_runs_entry through the slot create fills.
    AppendKernelLibrary(*Annotation_.Modules, *program, "state", "sum_runs.oz", "CompileSumRuns", true);
    AppendStageEntries(types, *program, "sum_runs", {FunctionSlot("sum_runs_entry")}, /*watermarks=*/false);
    auto ast = Oz::Block(std::move(*program));
    PrintKernelAst(Diagnostics_, "sum-runs", ast);
    auto kernel = EmitKernel("sum-runs", StageEntrypoints("sum_runs"), std::move(ast));
    FinishKernelDiagnostics(Diagnostics_);
    return kernel;
}

TKernelCompiler::TAggregateProgram TKernelCompiler::BuildAggregateProgram(
    const NKernel::TOperatorKernelSpec& spec, const std::string& stage)
{
    auto& types = *Types_;
    if (spec.Kind != NKernel::EOperatorKernelKind::UnaryBlocking ||
        spec.OperatorName != "aggregate") {
        throw NQumir::TError("BuildAggregateProgram: expected aggregate kernel spec");
    }
    if (spec.InputSchemas.size() != 1) {
        throw NQumir::TError("BuildAggregateProgram: expected one input schema");
    }

    const auto* inputTypePtr = static_cast<const NQumir::NAst::TStructType*>(
        spec.InputSchemas[0]);
    if (!inputTypePtr) {
        throw NQumir::TError("BuildAggregateProgram: input schema must be a struct");
    }
    const auto& inputType = *inputTypePtr;

    std::vector<std::string> groupKeys;
    if (!spec.Keys.empty()) {
        groupKeys.reserve(spec.Keys[0].Columns.size());
        for (const auto& column : spec.Keys[0].Columns) {
            groupKeys.push_back(column.Name);
        }
    }

    std::vector<TAggregateSpec> aggs;
    aggs.reserve(spec.Aggregates.size());
    for (const auto& agg : spec.Aggregates) {
        aggs.push_back({
            .Name = agg.Name,
            .Func = agg.Func,
            .Arg = agg.ArgExpr,
            .EmptyIsZero = agg.EmptyIsZero,
        });
    }

    if (Diagnostics_) {
        *Diagnostics_ << "\n========== KERNEL SPEC ==========\n";
        auto printed = spec;
        printed.Entrypoints[0].Name = stage + "_create";
        printed.Entrypoints[1].Name = stage + "_execute";
        printed.Entrypoints[2].Name = stage + "_flush";
        NKernel::PrintKernelSpec(*Diagnostics_, printed);
        *Diagnostics_ << "=================================\n";
    }

    using namespace NQumir::NAst;

    auto fieldType = [&](const std::string& name) -> TTypePtr {
        for (const auto& [n, t] : inputType.Fields) {
            if (n == name) {
                return t;
            }
        }
        return nullptr;
    };
    auto requireField = [&](const std::string& name) -> TTypePtr {
        auto type = fieldType(name);
        if (!type) {
            throw NQumir::TError("BuildAggregateProgram: unknown column '" + name + "'");
        }
        return type;
    };
    const auto keyDescriptor = NKernel::BuildAggregateKeyDescriptor(types, inputType, groupKeys);
    for (const auto& field : keyDescriptor.Fields) {
        const auto valueType = UnwrapNullableType(field.Type);
        const auto type = PhysicalValueType(types, valueType);
        if (!IsBinIntStorageType(valueType) &&
            !MaybeIntegerType(type) && !TMaybeType<TFloatType>(type) &&
            !TMaybeType<TStringType>(type) && !TMaybeType<TBoolType>(type)) {
            throw NQumir::TError(
                "BuildAggregateProgram: group key column '" + field.ColumnName +
                "' must be integer, f64, bool, string, or BinInt");
        }
    }
    auto columnIndex = [&](const std::string& name) -> int32_t {
        for (int32_t i = 0; i < static_cast<int32_t>(inputType.Fields.size()); ++i) {
            if (inputType.Fields[i].first == name) {
                return i;
            }
        }
        return -1;
    };

    std::vector<std::string> funcs;
    std::vector<NKernel::TAggArg> args;
    funcs.reserve(aggs.size());
    args.reserve(aggs.size());
    for (const auto& agg : aggs) {
        if (agg.Func != "count" && agg.Func != "sum" && agg.Func != "min" && agg.Func != "max") {
            throw NQumir::TError("BuildAggregateProgram: unsupported aggregate function '" + agg.Func + "'");
        }
        funcs.push_back(agg.Func);

        if (agg.Func != "count" && !agg.Arg) {
            throw NQumir::TError(
                "BuildAggregateProgram: '" + agg.Func + "' requires an argument column");
        }
        NKernel::TAggArg arg;
        if (agg.Arg) {
            auto ident = TMaybeNode<TIdentExpr>(agg.Arg);
            if (!ident) {
                throw NQumir::TError("BuildAggregateProgram: aggregate argument must be a column reference");
            }
            const std::string& name = ident.Cast()->Name;
            const auto type = requireField(name);
            const auto valueType = UnwrapNullableType(type);
            // SUM over a decimal stored in i64 keeps an i128 state (DECIMAL(38, s)).
            const bool isBinInt = IsBinIntStorageType(valueType) || IsDecimal128Type(valueType) ||
                (IsDecimalType(valueType) && agg.Func == "sum");
            const auto unwrapped = isBinInt ? valueType : PhysicalValueType(types, valueType);
            const bool isFloat = static_cast<bool>(TMaybeType<TFloatType>(unwrapped));
            const bool isInteger = static_cast<bool>(MaybeIntegerType(unwrapped));
            const bool isString = static_cast<bool>(TMaybeType<TStringType>(unwrapped)) ||
                IsDictStringValueType(valueType);
            const bool isBool = static_cast<bool>(TMaybeType<TBoolType>(unwrapped));
            if ((isString || isBool) && agg.Func == "sum") {
                throw NQumir::TError(
                    "BuildAggregateProgram: 'sum' does not support " +
                    std::string(isString ? "string" : "boolean") + " arguments");
            }
            if (!isInteger && !isFloat && !isBinInt && !isString && !isBool) {
                throw NQumir::TError(
                    "BuildAggregateProgram: aggregate argument column '" + name +
                    "' must be integer, f64, bool, string, or BinInt");
            }
            arg.ValueKind = isBinInt
                ? NKernel::EAggValueKind::BinInt
                : (isString ? NKernel::EAggValueKind::String
                    : (isBool ? NKernel::EAggValueKind::Bool
                        : (isFloat ? NKernel::EAggValueKind::Float64
                                   : NKernel::EAggValueKind::Int64)));
            arg.IsNullable = IsNullableType(type) ||
                (!spec.EmptyInputGroups.empty() && agg.Func != "count" && !agg.EmptyIsZero);
            arg.ColumnIndex = columnIndex(name);
        }
        args.push_back(arg);
    }
    const auto layout = NKernel::BuildAggReducerLayout(funcs, args);

    auto columnType = QumirDbNamedType(types, "TColumn");
    auto rowSetType = QumirDbNamedType(types, "TRowSet");
    auto hashTableType = QumirDbNamedType(types, "HashTable");

    const auto rows = spec.AggregateRowLayout
        ? NKernel::BuildAggRowLayout(keyDescriptor, layout)
        : std::nullopt;
    auto program = NKernel::BuildGenericAggregateFusedProgramAst(
        *Annotation_.Modules, inputType, keyDescriptor, layout,
        columnType, rowSetType, hashTableType, spec.HasPrecomputedHash[0], spec.EmptyInputGroups,
        rows);
    if (!program) {
        throw NQumir::TError(
            "BuildAggregateProgram: " + program.error().ToString());
    }

    TAggregateKernelMeta kernels;
    kernels.StateWords = layout.NumAggBuffers;
    kernels.RowBytes = rows ? rows->RowBytes : 0;
    for (const auto& reducer : layout.Reducers) {
        if (reducer.IsString()) {
            kernels.StringMetadataBuffers.push_back(reducer.ExtraBufIdx);
        }
    }

    return {.Ast = std::move(*program), .Meta = std::move(kernels)};
}

TGroupingSetsKernels TKernelCompiler::CompileGroupingSetsAggregate(
    const NKernel::TOperatorKernelSpec& spec,
    const NKernel::TOperatorKernelSpec& mergeSpec)
{
    using namespace NQumir::NAst;
    auto sets = BuildAggregateProgram(spec, "grouping_sets");
    auto merge = BuildAggregateProgram(mergeSpec, "grouping_sets");
    // Both programs name their table operations alike, so the fusion renames
    // those of the merge, with a prefix the query's fusion does not use.
    std::array programs{
        TGeneratedKernel{
            .Name = "aggregate",
            .Entrypoints = {"aggregate_dispatch", "aggregate_finalize"},
            .Ast = std::move(sets.Ast),
        },
        TGeneratedKernel{
            .Name = "aggregate.merge",
            .Entrypoints = {"aggregate_dispatch", "aggregate_finalize"},
            .Ast = std::move(merge.Ast),
        },
    };
    const std::array kernels{&programs[0], &programs[1]};
    auto fused = BuildFusedProgram(kernels, "__qdb_gs");
    auto& stmts = TMaybeNode<TBlockExpr>(fused.Program).Cast()->Stmts;
    AppendKernelLibrary(
        *Annotation_.Modules, stmts, "state", "aggregate.oz", "CompileGroupingSetsAggregate", true);
    const auto& setsTable = fused.UniqueEntrypoints[0];
    const auto& mergeTable = fused.UniqueEntrypoints[1];
    AppendStageEntries(*Types_, stmts, "grouping_sets", {
        FunctionSlot(setsTable[0]), FunctionSlot(setsTable[1]),
        FunctionSlot(mergeTable[0]), FunctionSlot(mergeTable[1])}, /*watermarks=*/false);

    PrintKernelAst(Diagnostics_, "grouping-sets", fused.Program);
    auto kernel = EmitKernel(
        "grouping-sets", StageEntrypoints("grouping_sets"), std::move(fused.Program));
    FinishKernelDiagnostics(Diagnostics_);
    if (Sink_) {
        auto& generated = (*Sink_)[kernel.Index];
        generated.AggStringMetadataBuffers = sets.Meta.StringMetadataBuffers;
        generated.AggMergeStringMetadataBuffers = merge.Meta.StringMetadataBuffers;
    }

    sets.Meta.Kernel = kernel.Index;
    merge.Meta.Kernel = kernel.Index;
    return {.Sets = std::move(sets.Meta), .Merge = std::move(merge.Meta), .Slot = kernel.Slot};
}

TJoinKernels TKernelCompiler::CompileJoin(
    const NKernel::TOperatorKernelSpec& spec)
{
    auto& types = *Types_;
    using namespace NQumir::NAst;

    const auto [leftType, rightType] = JoinInputTypes(spec, "CompileJoin");
    const auto keys = JoinKeysOf(spec);

    const auto residual = PrepareJoinResidual(types, spec, Annotation_, "CompileJoin");

    if (Diagnostics_) {
        *Diagnostics_ << "\n========== KERNEL SPEC ==========\n";
        NKernel::PrintKernelSpec(*Diagnostics_, spec);
        *Diagnostics_ << "=================================\n";
    }

    return CompileJoin(
        *leftType, *rightType, keys, spec.JoinType,
        residual.Predicate, residual.Inner(), residual.LeftFieldCount,
        spec.HasPrecomputedHash);
}

TGeneratedKernel TKernelCompiler::CompileCrossJoin(
    const NKernel::TOperatorKernelSpec& spec)
{
    auto& types = *Types_;
    using namespace NQumir::NAst;

    const auto [leftType, rightType] = JoinInputTypes(spec, "CompileCrossJoin", "cross-join");

    if (Diagnostics_) {
        *Diagnostics_ << "\n========== KERNEL SPEC ==========\n";
        NKernel::PrintKernelSpec(*Diagnostics_, spec);
        *Diagnostics_ << "=================================\n";
    }

    auto columnType = QumirDbNamedType(types, "TColumn");
    auto rowSetType = QumirDbNamedType(types, "TRowSet");
    auto pairBufferType = QumirDbNamedType(types, "PairBuffer");
    auto stringViewType = QumirDbNamedType(types, "StringView");
    const auto residual = PrepareJoinResidual(
        types, spec, Annotation_, "CompileCrossJoin");
    const bool includeRight =
        spec.JoinType != EJoinType::LeftSemi && spec.JoinType != EJoinType::LeftAnti;

    auto library = NKernel::BuildCrossJoinKernelLibrary(*Annotation_.Modules);
    if (!library) {
        throw NQumir::TError(
            "CompileCrossJoin: " + library.error().ToString());
    }
    if (residual.Predicate) {
        InjectJoinResidualFilter(
            types, *library, residual.Predicate, *residual.Inner(), residual.LeftFieldCount,
            columnType, rowSetType, stringViewType);
    }

    std::vector<TExprPtr> stmts;
    AppendKernelLibrary(*Annotation_.Modules, stmts, "state", "cross_join.oz", "CompileCrossJoin");
    stmts.insert(stmts.end(),
        std::make_move_iterator(library->begin()), std::make_move_iterator(library->end()));

    auto isString = [](const auto& field) {
        return static_cast<bool>(TMaybeType<TStringType>(
            UnwrapNamedValueType(UnwrapNullableType(field.second))));
    };
    if (std::ranges::any_of(leftType->Fields, isString) || std::ranges::any_of(rightType->Fields, isString)) {
        AppendKernelLibrary(*Annotation_.Modules, stmts, "aggregation", "string_ops.oz", "CompileCrossJoin");
    }

    stmts.push_back(NKernel::GenJoinMaterializeAst(
        types, *leftType, *rightType,
        includeRight
            ? NKernel::EJoinOutputColumns::LeftRight
            : NKernel::EJoinOutputColumns::Left,
        columnType, rowSetType, pairBufferType, stringViewType));
    // After the roles it takes the fnptrs of.
    for (auto& f : NKernel::GenCrossJoinStageAst(types, spec.JoinType, rowSetType, pairBufferType)) {
        stmts.push_back(std::move(f));
    }

    auto program = NQumir::MakeIntrusive<TBlockExpr>(NQumir::TLocation{}, std::move(stmts));
    PrintKernelAst(Diagnostics_, "cross-join", program);
    auto kernel = EmitKernel("cross-join", StageEntrypoints("cross_join"), std::move(program));
    FinishKernelDiagnostics(Diagnostics_);
    return kernel;
}

TJoinHashKernels TKernelCompiler::CompileJoinHash(
    const NKernel::TOperatorKernelSpec& spec, bool keyRanges)
{
    auto& types = *Types_;
    using namespace NQumir::NAst;

    if (spec.Kind != NKernel::EOperatorKernelKind::Binary ||
        spec.OperatorName != "join") {
        throw NQumir::TError("CompileJoinHash: expected join kernel spec");
    }
    if (spec.InputSchemas.size() != 2) {
        throw NQumir::TError("CompileJoinHash: expected two input schemas");
    }

    auto leftType = TMaybeType<TStructType>(spec.InputSchemas[0]);
    auto rightType = TMaybeType<TStructType>(spec.InputSchemas[1]);
    if (!leftType || !rightType) {
        throw NQumir::TError("CompileJoinHash: input schemas must be structs");
    }

    // The key ranges need each key's NULL-safe flag.
    const auto keyDesc = JoinKeyDescriptorOf(types, *leftType.Cast(), *rightType.Cast(), JoinKeysOf(spec));

    auto columnType = QumirDbNamedType(types, "TColumn");
    auto rowSetType = QumirDbNamedType(types, "TRowSet");
    auto stringViewType = QumirDbNamedType(types, "StringView");

    auto buildProgram = [&]() -> std::vector<TExprPtr> {
        std::vector<TExprPtr> program;
        for (auto& f : NKernel::GenJoinKeyTypeDecls(keyDesc)) {
            program.push_back(std::move(f));
        }
        // String keys hash as StringView: the rh_hash overload calls
        // qdb_string_hash from string_ops.oz.
        if (keyDesc.HasDistinctLookupType()) {
            AppendKernelLibrary(*Annotation_.Modules, program, "aggregation", "string_ops.oz", "CompileJoinHash");
        }
        for (auto& f : NKernel::GenJoinKeyOpsFunDecls(types, keyDesc)) {
            program.push_back(std::move(f));
        }
        program.push_back(NKernel::GenJoinHashBatchAst(
            types, keyDesc, "jt_hash_batch", columnType, rowSetType, stringViewType));
        program.push_back(NKernel::GenJoinHashEntrypointAst(
            types, keyDesc, "jt_hash_left", rowSetType));
        program.push_back(NKernel::GenJoinHashEntrypointAst(
            types, keyDesc, "jt_hash_right", rowSetType));
        if (keyRanges) {
            AppendKernelLibrary(*Annotation_.Modules, program, "join", "key_range.oz", "CompileJoinHash");
            program.push_back(NKernel::GenJoinKeyRangeAst(types, keyDesc, "jt_key_range", columnType, rowSetType));
        }
        return program;
    };

    auto program = NQumir::MakeIntrusive<TBlockExpr>(NQumir::TLocation{}, buildProgram());
    PrintKernelAst(Diagnostics_, "join_hash", program);

    std::vector<std::string> entries{"jt_hash_left", "jt_hash_right"};
    if (keyRanges) {
        entries.push_back("jt_key_range");
    }
    auto kernel = EmitKernel("join_hash", std::move(entries), std::move(program));
    FinishKernelDiagnostics(Diagnostics_);

    TJoinHashKernels kernels;
    kernels.LeftKeyColumns.reserve(keyDesc.Fields.size());
    kernels.RightKeyColumns.reserve(keyDesc.Fields.size());
    for (const auto& field : keyDesc.Fields) {
        kernels.LeftKeyColumns.push_back(field.LeftColumnIndex);
        kernels.RightKeyColumns.push_back(field.RightColumnIndex);
    }
    kernels.Kernel = kernel.Index;
    return BindJoinHashKernels(kernel.Slot, std::move(kernels));
}

TJoinHashKernels BindJoinHashKernels(
    std::shared_ptr<TKernelSlot> slot,
    TJoinHashKernels meta)
{
    meta.Left = BindJoinHash(slot, 0, meta.LeftKeyColumns);
    meta.Right = BindJoinHash(slot, 1, meta.RightKeyColumns);
    meta.Slot = std::move(slot);
    return meta;
}

TJoinHashKernels::TDispatch BindJoinHash(
    std::shared_ptr<TKernelSlot> slot,
    uint32_t entry,
    std::vector<int64_t> keyColumns)
{
    using THashFn = bool(*)(TRowSet*, uint64_t*, const int64_t*);
    return [slot = std::move(slot), entry,
            keyColumns = std::make_shared<const std::vector<int64_t>>(std::move(keyColumns))](
        TRowSet* batch, uint64_t* hashes) {
        return slot->Call<THashFn>(entry, batch, hashes, keyColumns->data());
    };
}

TJoinHashKernels::TKeyRangeDispatch BindJoinKeyRange(
    std::shared_ptr<TKernelSlot> slot,
    std::vector<int64_t> keyColumns)
{
    using TKeyRangeFn = bool(*)(TRowSet*, const int64_t*, int64_t*);
    return [slot = std::move(slot),
            keyColumns = std::make_shared<const std::vector<int64_t>>(std::move(keyColumns))](
        TRowSet* batch, int64_t* ranges) {
        return slot->Call<TKeyRangeFn>(TJoinHashKernels::KeyRangeEntry, batch, keyColumns->data(), ranges);
    };
}

TKernelCompiler::TAggregateHashDispatch TKernelCompiler::CompileAggregateHash(
    const NQumir::NAst::TStructType& inputType,
    const std::vector<std::string>& groupKeys)
{
    auto& types = *Types_;
    using namespace NQumir::NAst;

    const auto keyDesc = NKernel::BuildAggregateKeyDescriptor(types, inputType, groupKeys);

    auto columnType = QumirDbNamedType(types, "TColumn");
    auto rowSetType = QumirDbNamedType(types, "TRowSet");
    auto stringViewType = QumirDbNamedType(types, "StringView");

    auto buildProgram = [&]() -> std::vector<TExprPtr> {
        std::vector<TExprPtr> program;
        for (auto& f : NKernel::GenKeyTypeDecls(keyDesc)) {
            program.push_back(std::move(f));
        }
        if (keyDesc.HasDistinctLookupType()) {
            AppendKernelLibrary(*Annotation_.Modules, program, "aggregation", "string_ops.oz", "CompileAggregateHash");
        }
        for (auto& f : NKernel::GenKeyOperationFunDecls(types, keyDesc)) {
            program.push_back(std::move(f));
        }
        program.push_back(NKernel::GenKeyHashBatchAst(
            types, keyDesc, "agg_hash_batch", columnType, rowSetType, stringViewType));
        program.push_back(NKernel::GenKeyHashEntrypointAst(
            types, keyDesc, "agg_hash", "agg_hash_batch", rowSetType));
        return program;
    };

    auto program = NQumir::MakeIntrusive<TBlockExpr>(NQumir::TLocation{}, buildProgram());
    PrintKernelAst(Diagnostics_, "aggregate_hash", program);

    auto kernel = EmitKernel("aggregate_hash", {"agg_hash"}, std::move(program));
    FinishKernelDiagnostics(Diagnostics_);

    std::vector<int64_t> keyColumns;
    keyColumns.reserve(keyDesc.Fields.size());
    for (const auto& field : keyDesc.Fields) {
        keyColumns.push_back(field.ColumnIndex);
    }

    auto dispatch = BindAggregateHash(kernel.Slot, std::move(keyColumns));
    dispatch.Kernel = kernel.Index;
    return dispatch;
}

TKernelCompiler::TAggregateHashDispatch BindAggregateHash(
    std::shared_ptr<TKernelSlot> slot,
    std::vector<int64_t> keyColumns)
{
    return {
        .Slot = std::move(slot),
        .KeyColumns = std::move(keyColumns),
    };
}

bool TKernelCompiler::TAggregateHashDispatch::operator()(
    TRowSet* batch, uint64_t* hashes) const
{
    using THashFn = bool(*)(TRowSet*, uint64_t*, const int64_t*);
    return Slot->Call<THashFn>(0, batch, hashes, KeyColumns.data());
}

TRowJoinKernels TKernelCompiler::CompileRowJoin(
    const NKernel::TOperatorKernelSpec& spec,
    bool buildIsLeft)
{
    auto& types = *Types_;
    using namespace NQumir::NAst;

    const auto [leftType, rightType] = JoinInputTypes(spec, "CompileRowJoin");
    // An outer join streams its preserved side, so it builds the other one.
    const bool streamsPreserved = buildIsLeft
        ? spec.JoinType == EJoinType::Right
        : spec.JoinType == EJoinType::Left;
    const bool semiAnti = spec.JoinType == EJoinType::LeftSemi
        || spec.JoinType == EJoinType::LeftAnti;
    // A SEMI/ANTI join that builds its left side marks the rows it matches;
    // one that builds its right side keeps the set of right keys.
    const bool marksBuild = buildIsLeft && semiAnti;
    const bool keySet = !buildIsLeft && semiAnti;
    if ((spec.JoinType != EJoinType::Inner && !streamsPreserved && !semiAnti)
        || spec.JoinKeys.empty()) {
        throw NQumir::TError(
            "CompileRowJoin: only inner joins, outer joins that build their null-supplying "
            "side and semi/anti joins are supported, as equi-joins");
    }
    const auto residual = PrepareJoinResidual(types, spec, Annotation_, "CompileRowJoin");

    const auto keyDesc = JoinKeyDescriptorOf(types, *leftType, *rightType, JoinKeysOf(spec));
    const auto& buildType = buildIsLeft
        ? *leftType
        : *rightType;
    // The key set keeps the right rows only for the residual to read.
    const auto& payloadType = keySet && !residual.Predicate
        ? *types.MakeStruct({})
        : buildType;
    const auto layout = NKernel::BuildRowJoinLayout(types, payloadType, keyDesc, buildIsLeft, marksBuild);
    const bool keepsNullKeyRows = marksBuild && spec.JoinType == EJoinType::LeftAnti;
    auto onMatch = NKernel::ERowJoinMatch::Pairs;
    if (marksBuild) {
        onMatch = NKernel::ERowJoinMatch::Mark;
    } else if (keySet) {
        onMatch = spec.JoinType == EJoinType::LeftSemi
            ? NKernel::ERowJoinMatch::ProbeRow
            : NKernel::ERowJoinMatch::Skip;
    }
    // ANTI over the key set emits the left rows without a match.
    const bool emitUnmatched = streamsPreserved
        || (keySet && spec.JoinType == EJoinType::LeftAnti);

    TRowJoinKernelMeta kernels;
    for (const auto& field : keyDesc.Fields) {
        kernels.BuildKeyColumns.push_back(
            buildIsLeft ? field.LeftColumnIndex : field.RightColumnIndex);
        kernels.ProbeKeyColumns.push_back(
            buildIsLeft ? field.RightColumnIndex : field.LeftColumnIndex);
    }

    if (Diagnostics_) {
        *Diagnostics_ << "\n========== KERNEL SPEC ==========\n";
        NKernel::PrintKernelSpec(*Diagnostics_, spec);
        *Diagnostics_ << "=================================\n";
    }

    const NKernel::TRowJoinGenTypes joinTypes{
        .Column = QumirDbNamedType(types, "TColumn"),
        .RowSet = QumirDbNamedType(types, "TRowSet"),
        .PairBuffer = QumirDbNamedType(types, "PairBuffer"),
        .StringView = QumirDbNamedType(types, "StringView"),
        .Arena = QumirDbNamedType(types, "RowArena"),
        .Table = QumirDbNamedType(types, "RowTable"),
        .Scratch = QumirDbNamedType(types, "RowScratch"),
    };
    auto buildProgram = [&]() -> std::vector<TExprPtr> {
        auto library = NKernel::BuildRowJoinKernelLibrary(*Annotation_.Modules);
        if (!library) {
            throw NQumir::TError("CompileRowJoin: " + library.error().ToString());
        }
        const bool hasString = [&] {
            auto isString = [](const auto& field) {
                return static_cast<bool>(TMaybeType<TStringType>(
                    UnwrapNamedValueType(UnwrapNullableType(field.second))));
            };
            return std::ranges::any_of(leftType->Fields, isString) ||
                std::ranges::any_of(rightType->Fields, isString);
        }();

        // Same order as CompileJoin: the stage, the key declarations, then the
        // library and the generated functions.
        std::vector<TExprPtr> program;
        AppendKernelLibrary(*Annotation_.Modules, program, "state", "row_join.oz", "CompileRowJoin");
        AppendJoinKeyDecls(*Annotation_.Modules, program, keyDesc, hasString, "CompileRowJoin");
        for (auto& f : NKernel::GenJoinKeyOwnershipFunDecls(types, keyDesc)) {
            program.push_back(std::move(f));
        }
        if (residual.Predicate) {
            ReplaceDefaultResidual(*library, "jr_residual", NKernel::GenRowJoinResidualAst(
                types, residual.Predicate, *residual.Inner(), residual.LeftFieldCount, buildIsLeft,
                layout, joinTypes));
        }
        for (auto& f : *library) {
            program.push_back(std::move(f));
        }
        const bool buildHashed = spec.HasPrecomputedHash[buildIsLeft ? 0 : 1];
        const bool probeHashed = spec.HasPrecomputedHash[buildIsLeft ? 1 : 0];
        program.push_back(NKernel::GenRowJoinAppendAst(
            types, keyDesc, layout, "jr_append_batch", joinTypes, buildHashed,
            /*nullKeys=*/false));
        if (keepsNullKeyRows) {
            program.push_back(NKernel::GenRowJoinAppendAst(
                types, keyDesc, layout, "jr_append_null_keys", joinTypes, buildHashed,
                /*nullKeys=*/true));
        }
        program.push_back(NKernel::GenRowJoinProbeAst(
            types, keyDesc, layout, /*probeIsLeft=*/!buildIsLeft, onMatch, emitUnmatched,
            /*hasResidual=*/static_cast<bool>(residual.Predicate), "jr_probe_batch", joinTypes,
            probeHashed));
        program.push_back(NKernel::GenRowJoinMaterializeAst(
            types, *leftType, *rightType, buildIsLeft,
            semiAnti ? NKernel::EJoinOutputColumns::Left : NKernel::EJoinOutputColumns::LeftRight,
            layout, joinTypes));
        // After the functions it takes the fnptrs of.
        for (auto& f : NKernel::GenRowJoinStageAst(types, keyDesc, layout, joinTypes, spec.JoinType)) {
            program.push_back(std::move(f));
        }
        return program;
    };

    auto entries = StageEntrypoints("row_join");
    auto program = NQumir::MakeIntrusive<TBlockExpr>(NQumir::TLocation{}, buildProgram());
    PrintKernelAst(Diagnostics_, "row-join", program);
    auto kernel = EmitKernel("row-join", entries, std::move(program));
    FinishKernelDiagnostics(Diagnostics_);

    kernels.ProbeWidths = InstrumentationColumnWidths(buildIsLeft ? rightType : leftType);
    kernels.Kernel = kernel.Index;
    return {std::move(kernels), kernel.Slot};
}

TJoinKernels TKernelCompiler::CompileJoin(
    const NQumir::NAst::TStructType& leftType,
    const NQumir::NAst::TStructType& rightType,
    const std::vector<TJoinKey>& keys,
    EJoinType type,
    const NQumir::NAst::TExprPtr& residualPredicate,
    const NQumir::NAst::TStructType* innerType,
    size_t leftFieldCount,
    std::array<bool, 2> hasPrecomputedHash)
{
    auto& types = *Types_;
    using namespace NQumir::NAst;

    const bool isSemiAnti = (type == EJoinType::LeftSemi || type == EJoinType::LeftAnti);
    const bool isOuter =
        (type == EJoinType::Left || type == EJoinType::Right || type == EJoinType::Full);
    if (!isSemiAnti && !isOuter && type != EJoinType::Inner) {
        throw NQumir::TError(
            "CompileJoin: only Inner, Left, Right, Full, LeftSemi, and LeftAnti join types are supported");
    }

    // Unified key descriptor (reuses the aggregation key machinery).
    auto keyDesc = JoinKeyDescriptorOf(types, leftType, rightType, keys);
    TJoinKernelMeta kernels;
    kernels.LeftKeyColumns.reserve(keyDesc.Fields.size());
    kernels.RightKeyColumns.reserve(keyDesc.Fields.size());
    for (const auto& field : keyDesc.Fields) {
        kernels.LeftKeyColumns.push_back(field.LeftColumnIndex);
        kernels.RightKeyColumns.push_back(field.RightColumnIndex);
    }

    auto columnType = QumirDbNamedType(types, "TColumn");
    auto rowSetType = QumirDbNamedType(types, "TRowSet");
    auto hashTableType = QumirDbNamedType(types, "HashTable");
    auto pairBufferType = QumirDbNamedType(types, "PairBuffer");
    auto stringViewType = QumirDbNamedType(types, "StringView");

    // Fresh program per entry (CompileKernelAst consumes the AST): key type
    // decls + key-ops overloads + shared library + generated process functions.
    auto buildProgram = [&]() -> std::vector<TExprPtr> {
        auto library = NKernel::BuildJoinKernelLibrary(*Annotation_.Modules);
        if (!library) {
            throw NQumir::TError("CompileJoin: " + library.error().ToString());
        }
        if (residualPredicate && innerType) {
            InjectJoinResidualFilter(
                types, *library, residualPredicate, *innerType, leftFieldCount,
                columnType, rowSetType, stringViewType);
        }

        // Program order follows BuildGenericAggregateFusedProgramAst: type decls,
        // string ops (callees of the key-ops overloads), per-key overloads
        // (rh_hash / rh_key_equal / key_owned_bytes / key_clone_owned), the
        // generic dual-key HashTable helpers they instantiate, then the join
        // library and the generated per-query functions.
        const bool includeRight = !isSemiAnti;
        const bool hasStringOutput = [&] {
            auto isString = [](const auto& field) {
                return static_cast<bool>(TMaybeType<TStringType>(
                    UnwrapNamedValueType(UnwrapNullableType(field.second))));
            };
            return std::any_of(leftType.Fields.begin(), leftType.Fields.end(), isString) ||
                (includeRight && std::any_of(
                    rightType.Fields.begin(), rightType.Fields.end(), isString));
        }();

        std::vector<TExprPtr> program;
        AppendKernelLibrary(*Annotation_.Modules, program, "state", "join.oz", "CompileJoin");
        AppendJoinKeyDecls(*Annotation_.Modules, program, keyDesc, hasStringOutput, "CompileJoin");
        for (auto& f : NKernel::GenJoinKeyOwnershipFunDecls(types, keyDesc)) {
            program.push_back(std::move(f));
        }
        auto dualKeyLibrary = NKernel::BuildJoinDualKeyLibrary(*Annotation_.Modules);
        if (!dualKeyLibrary) {
            throw NQumir::TError("CompileJoin: " + dualKeyLibrary.error().ToString());
        }
        for (auto& f : *dualKeyLibrary) program.push_back(std::move(f));
        for (auto& f : *library) program.push_back(std::move(f));
        // Left and Right run a residual only on the streaming path below;
        // ChooseJoinBuildSide selects it. FULL streams neither side, so its
        // symmetric probes mark the rows a residual accepted on both sides.
        const bool markBoth = type == EJoinType::Full && residualPredicate;
        program.push_back(NKernel::GenJoinProcessAst(types, keyDesc, /*isLeft=*/true,
            "jt_process_left", columnType, rowSetType, hashTableType, pairBufferType,
            stringViewType, hasPrecomputedHash[0], markBoth));
        program.push_back(NKernel::GenJoinProcessAst(types, keyDesc, /*isLeft=*/false,
            "jt_process_right", columnType, rowSetType, hashTableType, pairBufferType,
            stringViewType, hasPrecomputedHash[1], markBoth));
        // A streaming outer join builds its preserved side, so the stream of
        // the other side marks the build rows it matches.
        program.push_back(NKernel::GenJoinProbeAst(types, keyDesc, /*isLeft=*/true,
            "jt_probe_left_stream", columnType, rowSetType, hashTableType, pairBufferType,
            stringViewType, hasPrecomputedHash[0], /*markMatched=*/type == EJoinType::Right));
        program.push_back(NKernel::GenJoinProbeAst(types, keyDesc, /*isLeft=*/false,
            "jt_probe_right_stream", columnType, rowSetType, hashTableType, pairBufferType,
            stringViewType, hasPrecomputedHash[1], /*markMatched=*/type == EJoinType::Left));
        if (isSemiAnti) {
            program.push_back(NKernel::GenJoinInsertRowsOnlyAst(
                types, keyDesc, /*isLeft=*/true, "jt_insert_left_only",
                columnType, rowSetType, hashTableType, pairBufferType,
                stringViewType, hasPrecomputedHash[0]));
            program.push_back(NKernel::GenJoinProbeMarkAst(
                types, keyDesc, /*keyDecides=*/!residualPredicate, "jt_probe_right_mark",
                columnType, rowSetType, hashTableType, pairBufferType,
                stringViewType, hasPrecomputedHash[1]));
        }
        if (isSemiAnti && !residualPredicate) {
            program.push_back(NKernel::GenJoinInsertKeyOnlyAst(
                types, keyDesc, "jt_insert_key_only",
                columnType, rowSetType, hashTableType, pairBufferType,
                stringViewType));
            program.push_back(NKernel::GenJoinFinalizeSemiAntiAst(
                types, keyDesc, /*isAnti=*/type == EJoinType::LeftAnti,
                "jt_finalize_semi_anti", hashTableType, pairBufferType));
            program.push_back(NKernel::GenJoinProbeSemiAst(
                types, keyDesc, /*isAnti=*/type == EJoinType::LeftAnti,
                "jt_probe_left_semi", columnType, rowSetType, hashTableType,
                pairBufferType, stringViewType, hasPrecomputedHash[0]));
        }
        if (isOuter) {
            // jt_finalize_outer: same logic as ANTI (emit own rows with no opp match)
            program.push_back(NKernel::GenJoinFinalizeSemiAntiAst(
                types, keyDesc, /*isAnti=*/true,
                "jt_finalize_outer", hashTableType, pairBufferType));
        }
        // Output materializer: semi/anti joins emit only the left columns.
        program.push_back(NKernel::GenJoinMaterializeAst(
            types, leftType, rightType,
            isSemiAnti ? NKernel::EJoinOutputColumns::Left : NKernel::EJoinOutputColumns::LeftRight,
            columnType, rowSetType, pairBufferType, stringViewType));
        // After the roles it takes the fnptrs of.
        auto stage = NKernel::GenJoinStageAst(
            types, keyDesc, type, static_cast<bool>(residualPredicate),
            rowSetType, hashTableType, pairBufferType);
        for (auto& f : TMaybeNode<TBlockExpr>(stage).Cast()->Stmts) {
            program.push_back(std::move(f));
        }
        return program;
    };

    auto entries = StageEntrypoints("join");

    auto program = NQumir::MakeIntrusive<TBlockExpr>(NQumir::TLocation{}, buildProgram());
    PrintKernelAst(Diagnostics_, "join", program);

    auto kernel = EmitKernel("join", entries, std::move(program));
    FinishKernelDiagnostics(Diagnostics_);

    kernels.Kernel = kernel.Index;
    return {std::move(kernels), kernel.Slot};
}

} // namespace NQdb
