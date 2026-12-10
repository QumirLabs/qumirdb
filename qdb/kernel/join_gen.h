#pragma once

#include <qdb/kernel/join_key.h>
#include <qdb/plan/ops/join.h>

#include <qumir/parser/ast.h>
#include <qumir/parser/type.h>

#include <string>

namespace NQdb::NKernel {

// Generates jt_insert_key_only: iterates a batch, extracts the key, and
// inserts only the key into the own table (no row-ID storage via jb_append).
// Used for the right side of SEMI/ANTI joins. Signature is identical to
// GenJoinProcessAst so the same TProcessFn ABI can be reused; `opp` and
// `pairs` parameters are present but unused in the generated body.
NQumir::NAst::TExprPtr GenJoinInsertKeyOnlyAst(
    NQumir::NAst::TTypeFactory& types,
    const TJoinKeyDescriptor& key,
    const std::string& funcName,
    NQumir::NAst::TTypePtr columnType,
    NQumir::NAst::TTypePtr rowSetType,
    NQumir::NAst::TTypePtr hashTableType,
    NQumir::NAst::TTypePtr pairBufferType,
    NQumir::NAst::TTypePtr stringViewType);

// Generates jt_finalize_semi / jt_finalize_anti: iterates own.GroupKeys,
// probes opp for each key, and pushes matching (SEMI) or non-matching (ANTI)
// left RowIds to pairs (right_row_id = -1; jt_materialize ignores it because
// semi/anti output schema contains only left columns).
NQumir::NAst::TExprPtr GenJoinFinalizeSemiAntiAst(
    NQumir::NAst::TTypeFactory& types,
    const TJoinKeyDescriptor& key,
    bool isAnti,
    const std::string& funcName,
    NQumir::NAst::TTypePtr hashTableType,
    NQumir::NAst::TTypePtr pairBufferType);

// Generates one side's process function (jt_process_left / jt_process_right):
// reads the side's key columns, assembles the <named Key>, and calls the
// generic jt_emit_and_insert for each selected row. Reuses BuildColumnValueAst
// for the per-row key materialization (same path as the aggregation dispatch).
//
// Signature of the generated function:
//   <funcName>(own: <ref HashTable>, opp: <ref HashTable>,
//              batch: <ref TRowSet>, key_columns: <ptr i64>,
//              batch_idx: i64, pairs: <ref PairBuffer>) -> bool
//
// hasPrecomputedHash: read batch.Hash[i] instead of calling rh_hash(key) -
// set when this batch comes straight from a hash shuffle keyed on the same
// join columns (plan_lowerer.cpp decides this). markMatched marks the matched
// rows of both tables, for a FULL join with a residual.
NQumir::NAst::TExprPtr GenJoinProcessAst(
    NQumir::NAst::TTypeFactory& types,
    const TJoinKeyDescriptor& key,
    bool isLeft,
    const std::string& funcName,
    NQumir::NAst::TTypePtr columnType,
    NQumir::NAst::TTypePtr rowSetType,
    NQumir::NAst::TTypePtr hashTableType,
    NQumir::NAst::TTypePtr pairBufferType,
    NQumir::NAst::TTypePtr stringViewType,
    bool hasPrecomputedHash = false,
    bool markMatched = false);

// Generates one side's insert-only function (same ABI as GenJoinProcessAst):
// reads keys from the batch and inserts row ids into the own table without
// probing the opposite table. Used by residual SEMI/ANTI for the left build.
NQumir::NAst::TExprPtr GenJoinInsertRowsOnlyAst(
    NQumir::NAst::TTypeFactory& types,
    const TJoinKeyDescriptor& key,
    bool isLeft,
    const std::string& funcName,
    NQumir::NAst::TTypePtr columnType,
    NQumir::NAst::TTypePtr rowSetType,
    NQumir::NAst::TTypePtr hashTableType,
    NQumir::NAst::TTypePtr pairBufferType,
    NQumir::NAst::TTypePtr stringViewType,
    bool hasPrecomputedHash = false);

// Generates one side's probe-only function (jt_probe_left_stream /
// jt_probe_right_stream): reads stream batch keys, probes the already-built
// opposite table, and emits pairs without inserting stream rows into any table.
// markMatched also marks the matched build rows, for a streaming outer join
// that emits the unmarked ones at EOF.
NQumir::NAst::TExprPtr GenJoinProbeAst(
    NQumir::NAst::TTypeFactory& types,
    const TJoinKeyDescriptor& key,
    bool isLeft,
    const std::string& funcName,
    NQumir::NAst::TTypePtr columnType,
    NQumir::NAst::TTypePtr rowSetType,
    NQumir::NAst::TTypePtr hashTableType,
    NQumir::NAst::TTypePtr pairBufferType,
    NQumir::NAst::TTypePtr stringViewType,
    bool hasPrecomputedHash = false,
    bool markMatched = false);

NQumir::NAst::TExprPtr GenJoinProbeSemiAst(
    NQumir::NAst::TTypeFactory& types,
    const TJoinKeyDescriptor& key,
    bool isAnti,
    const std::string& funcName,
    NQumir::NAst::TTypePtr columnType,
    NQumir::NAst::TTypePtr rowSetType,
    NQumir::NAst::TTypePtr hashTableType,
    NQumir::NAst::TTypePtr pairBufferType,
    NQumir::NAst::TTypePtr stringViewType,
    bool hasPrecomputedHash = false);

// Generates the mark-join left stream probe (same ABI as GenJoinProbeSemiAst):
// probes the complete right key set and pushes (left row id, marker code) for
// every selected row, NULL keys included (join_mark.oz).
NQumir::NAst::TExprPtr GenMarkJoinProbeAst(
    NQumir::NAst::TTypeFactory& types,
    const TJoinKeyDescriptor& key,
    const std::string& funcName,
    NQumir::NAst::TTypePtr columnType,
    NQumir::NAst::TTypePtr rowSetType,
    NQumir::NAst::TTypePtr hashTableType,
    NQumir::NAst::TTypePtr pairBufferType,
    NQumir::NAst::TTypePtr stringViewType,
    bool hasPrecomputedHash = false);

// Generates the right stream probe of a SEMI/ANTI join that builds its left
// side: reads right batch keys, probes the left build table and marks the left
// rows that jt_residual_filter accepts instead of emitting output pairs
// (jt_probe_and_mark). keyDecides says the join has no residual, so a key
// match marks a whole bucket.
NQumir::NAst::TExprPtr GenJoinProbeMarkAst(
    NQumir::NAst::TTypeFactory& types,
    const TJoinKeyDescriptor& key,
    bool keyDecides,
    const std::string& funcName,
    NQumir::NAst::TTypePtr columnType,
    NQumir::NAst::TTypePtr rowSetType,
    NQumir::NAst::TTypePtr hashTableType,
    NQumir::NAst::TTypePtr pairBufferType,
    NQumir::NAst::TTypePtr stringViewType,
    bool hasPrecomputedHash = false);

// Generates the cacheable rowset hash worker for shuffle:
//   <funcName>(batch: <ref TRowSet>, hashes: <ptr u64>,
//              key_columns: <ptr i64>, witness: <ptr LookupKey>) -> bool
// Fills hashes[i] for every row i in batch.Selection (null = every row) and
// leaves the other slots as the caller passed them, so a reader must check
// the selection before it reads a hash. The unused witness makes the physical
// key type part of automatic cache mangling.
// Operator-neutral; GenJoinHashBatchAst below shims join keys into it.
NQumir::NAst::TExprPtr GenKeyHashBatchAst(
    NQumir::NAst::TTypeFactory& types,
    const TAggregateKeyDescriptor& key,
    const std::string& funcName,
    NQumir::NAst::TTypePtr columnType,
    NQumir::NAst::TTypePtr rowSetType,
    NQumir::NAst::TTypePtr stringViewType);

NQumir::NAst::TExprPtr GenJoinHashBatchAst(
    NQumir::NAst::TTypeFactory& types,
    const TJoinKeyDescriptor& key,
    const std::string& funcName,
    NQumir::NAst::TTypePtr columnType,
    NQumir::NAst::TTypePtr rowSetType,
    NQumir::NAst::TTypePtr stringViewType);

// Thin entrypoint forwarding to the batch function named `batchFuncName`.
NQumir::NAst::TExprPtr GenKeyHashEntrypointAst(
    NQumir::NAst::TTypeFactory& types,
    const TAggregateKeyDescriptor& key,
    const std::string& funcName,
    const std::string& batchFuncName,
    NQumir::NAst::TTypePtr rowSetType);

// Thin wrapper: forwards to "jt_hash_batch" (join's fixed batch func name).
NQumir::NAst::TExprPtr GenJoinHashEntrypointAst(
    NQumir::NAst::TTypeFactory& types,
    const TJoinKeyDescriptor& key,
    const std::string& funcName,
    NQumir::NAst::TTypePtr rowSetType);

// The key-range entry of a runtime filter's build lanes (key_range.oz): widens
// one (min, max) i64 pair per key by the batch's keys, a DECIMAL by its
// unscaled values; a key that is not an integer of at most 64 bits, u64
// excluded, is unbounded.
NQumir::NAst::TExprPtr GenJoinKeyRangeAst(
    NQumir::NAst::TTypeFactory& types,
    const TJoinKeyDescriptor& key,
    const std::string& funcName,
    NQumir::NAst::TTypePtr columnType,
    NQumir::NAst::TTypePtr rowSetType);

// Generates the rh_hash / rh_key_equal overloads for the join key type, reusing
// the aggregation key-ops generator (GenKeyOperationFunDecls).
std::vector<NQumir::NAst::TExprPtr> GenJoinKeyOpsFunDecls(NQumir::NAst::TTypeFactory& types, const TJoinKeyDescriptor& key);

// Generates the key_owned_bytes / key_clone_owned overloads for the join key
// type (owned-string cloning), reusing the aggregation ownership generator.
std::vector<NQumir::NAst::TExprPtr> GenJoinKeyOwnershipFunDecls(
    NQumir::NAst::TTypeFactory& types,
    const TJoinKeyDescriptor& key);

// Emits the (type ...) declarations that make the named Key type(s) known to
// the compiler. Must be prepended to the program before any use of the Key.
std::vector<NQumir::NAst::TExprPtr> GenKeyTypeDecls(const TAggregateKeyDescriptor& key);
std::vector<NQumir::NAst::TExprPtr> GenJoinKeyTypeDecls(const TJoinKeyDescriptor& key);

// Output columns of the join materializer: the left fields, followed by the
// right fields, by the mark-join marker, or by nothing (semi/anti).
enum class EJoinOutputColumns {
    Left,
    LeftRight,
    LeftMarker,
};

// Generates the output materializer entrypoint:
//   jt_materialize(pairs, left_store, right_store, stream_left, stream_right,
//                  start, limit, out) -> i64
// Gathers up to `limit` pairs beginning at `start` from the pair buffer into a
// complete output TRowSet: allocates every buffer with qdb_alloc (recorded in
// an owners list stored in out.Private), decodes packed row ids (id == -1 is
// outer-join null padding; batch index -1 reads the stream_* batch instead of
// the store), and calls cacheable physical-type workers for fixed-width, bool,
// BinInt, and string columns. `output` selects the columns; the marker column
// reads the marker code from the right half of each pair. Source column
// positions and pair sides are runtime worker arguments, while fixed-width
// worker types are selected through a pointer witness. Returns the number of
// rows materialized (0 leaves `out` untouched). The caller assigns out.Destroy
// (the kernel sets it to null).
NQumir::NAst::TExprPtr GenJoinMaterializeAst(
    NQumir::NAst::TTypeFactory& types,
    const NQumir::NAst::TStructType& leftType,
    const NQumir::NAst::TStructType& rightType,
    EJoinOutputColumns output,
    NQumir::NAst::TTypePtr columnType,
    NQumir::NAst::TTypePtr rowSetType,
    NQumir::NAst::TTypePtr pairBufferType,
    NQumir::NAst::TTypePtr stringViewType);

// Generates the single external join entrypoint:
//   jt_dispatch(left, right, batch, batch_idx, pairs, left_store, right_store,
//               arena, left_key_columns, right_key_columns, arg, op) -> bool
// It dispatches init/update/stream/finalize to the internal generated
// and library helpers. Join type and key layout are compile-time constants.
//
// LeftMark: UpdateLeft stores left rows, UpdateRight builds the key-only right
// set. A marker needs the complete right set, so StreamLeft and Finalize may
// run only after the last UpdateRight. StreamRight, probing right rows against
// stored left rows without keeping them, is unsupported and returns false.
// arena is the TStringArena the residual builds its strings in.
NQumir::NAst::TExprPtr GenJoinDispatchAst(
    NQumir::NAst::TTypeFactory& types,
    const TJoinKeyDescriptor& key,
    EJoinType type,
    bool hasResidual,
    NQumir::NAst::TTypePtr rowSetType,
    NQumir::NAst::TTypePtr hashTableType,
    NQumir::NAst::TTypePtr pairBufferType);

// Row join table (kernel/join/join_rows.oz): the layout of one build row.
// Every field of the payload type is a payload column, in field order; the
// LookupKey struct sits at KeyOffset, after the hash/next word.
struct TRowJoinColumn {
    enum class EKind {
        Fixed,
        Bool,
        BinInt,
        String,
    };

    EKind Kind = EKind::Fixed;
    int32_t SrcColIdx = 0;
    int64_t Offset = 0;
    // Byte offset of the validity byte; -1 for a column that cannot be NULL.
    int64_t ValidOffset = -1;
    int64_t FixedWidth = 0;
    NQumir::NAst::TTypePtr StorageType = nullptr;
};

struct TRowJoinLayout {
    int64_t KeyOffset = 8;
    int64_t RowBytes = 0;
    // A row points into its input batch: it has a string key or payload.
    bool HasString = false;
    std::vector<TRowJoinColumn> Columns;
    // Byte offset of the mark byte of a SEMI/ANTI build side, which a probe
    // sets on the rows it matches; -1 when the rows carry no mark.
    int64_t MarkOffset = -1;
};

// `payloadType` holds the build columns the rows keep: all of the build side,
// or none for the key set of a SEMI/ANTI join without a residual that builds
// its right side. `marked` gives the rows a mark byte.
TRowJoinLayout BuildRowJoinLayout(
    NQumir::NAst::TTypeFactory& types,
    const NQumir::NAst::TStructType& payloadType,
    const TJoinKeyDescriptor& key,
    bool marked);

// External types the row join generators refer to by name.
struct TRowJoinGenTypes {
    NQumir::NAst::TTypePtr Column = nullptr;
    NQumir::NAst::TTypePtr RowSet = nullptr;
    NQumir::NAst::TTypePtr PairBuffer = nullptr;
    NQumir::NAst::TTypePtr StringView = nullptr;
    NQumir::NAst::TTypePtr Arena = nullptr;
    NQumir::NAst::TTypePtr Table = nullptr;
    NQumir::NAst::TTypePtr Scratch = nullptr;
};

// jr_append_batch(arena, batch, key_columns) -> bool: appends every selected
// row with a valid key to the arena with its hash, key and payload, and an
// unset mark when the layout has one. With nullKeys it appends the selected
// rows whose key is NULL instead: the rows an ANTI join emits without a probe,
// which it keeps in an arena that no table indexes.
NQumir::NAst::TExprPtr GenRowJoinAppendAst(
    NQumir::NAst::TTypeFactory& types,
    const TJoinKeyDescriptor& key,
    const TRowJoinLayout& layout,
    const std::string& funcName,
    const TRowJoinGenTypes& joinTypes,
    bool hasPrecomputedHash,
    bool nullKeys);

// What a probe row does on a key match (on_match of jr_probe_candidates).
enum class ERowJoinMatch : int64_t {
    // A pair per build row of the key: inner and outer joins.
    Pairs = 0,
    // Marks the build rows of the key: SEMI/ANTI building its left side.
    Mark = 1,
    // One pair with a null row pointer: SEMI building its right side.
    ProbeRow = 2,
    // Nothing: ANTI building its right side.
    Skip = 3,
};

// jr_probe_batch(table, scratch, batch, key_columns, pairs, strings) -> bool:
// reads the key and hash of every selected probe row into the scratch, then
// runs the pointer pass of the row table (rt_seek_all) and the key pass of
// join_rows.oz (jr_probe_candidates), which acts on a match by onMatch. With
// hasResidual a build row matches only when jr_residual accepts the pair. With
// emitUnmatched, a selected row without a match, NULL keys included, gets one
// pair with a null row pointer: the preserved side of an outer join, or the
// left side of an ANTI join that builds its right side.
NQumir::NAst::TExprPtr GenRowJoinProbeAst(
    NQumir::NAst::TTypeFactory& types,
    const TJoinKeyDescriptor& key,
    const TRowJoinLayout& layout,
    bool probeIsLeft,
    ERowJoinMatch onMatch,
    bool emitUnmatched,
    bool hasResidual,
    const std::string& funcName,
    const TRowJoinGenTypes& joinTypes,
    bool hasPrecomputedHash);

// jr_dispatch(arena, table, scratch, pairs, batch, key_columns, strings, op)
// -> bool (ERowJoinKernelOp); `strings` is the TStringArena of the residual's
// strings. A layout with a mark adds EmitByMark, which emits the
// marked rows of a LeftSemi join or the unmarked ones of a LeftAnti join, and
// for LeftAnti AppendNullKeys.
NQumir::NAst::TExprPtr GenRowJoinDispatchAst(
    NQumir::NAst::TTypeFactory& types,
    const TJoinKeyDescriptor& key,
    const TRowJoinLayout& layout,
    const TRowJoinGenTypes& joinTypes,
    EJoinType type);

// jr_residual(row, batch, probe_row, __arena__) -> bool: `predicate` over
// one pair of the inner join row (left fields ++ right fields, split at
// leftFieldCount), the build side's fields read from build row `row` by
// `layout`, the probe side's from row probe_row of `batch`. Replaces the
// always-true default of join_rows.oz.
NQumir::NAst::TExprPtr GenRowJoinResidualAst(
    NQumir::NAst::TTypeFactory& types,
    NQumir::NAst::TExprPtr predicate,
    const NQumir::NAst::TStructType& innerType,
    size_t leftFieldCount,
    bool buildIsLeft,
    const TRowJoinLayout& layout,
    const TRowJoinGenTypes& joinTypes);

// jr_materialize(pairs, stream, start, limit, out) -> i64: the probe side's
// columns come from the stream batch through the jt_materialize_* workers,
// the build side's from the rows through the jr_gather_* workers. A SEMI/ANTI
// join outputs the Left columns only, from whichever side holds them.
NQumir::NAst::TExprPtr GenRowJoinMaterializeAst(
    NQumir::NAst::TTypeFactory& types,
    const NQumir::NAst::TStructType& leftType,
    const NQumir::NAst::TStructType& rightType,
    bool buildIsLeft,
    EJoinOutputColumns output,
    const TRowJoinLayout& layout,
    const TRowJoinGenTypes& joinTypes);

// Generates the nested-loop (keyless) join entrypoint:
//   xj_dispatch(left_store, batch_idx, right_store, right_batch_count,
//               right_matched, pairs, arena, op) -> bool
// It passes the emission flags of `type` (Inner, Left, Right, Full,
// LeftSemi or LeftAnti) to the join_cross.oz helpers as constants.
NQumir::NAst::TExprPtr GenCrossJoinDispatchAst(
    NQumir::NAst::TTypeFactory& types,
    EJoinType type,
    NQumir::NAst::TTypePtr rowSetType,
    NQumir::NAst::TTypePtr pairBufferType);

} // namespace NQdb::NKernel
