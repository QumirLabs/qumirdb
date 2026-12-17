#include <qdb/kernel/join_gen.h>

#include <qdb/kernel/aggregate_key.h>
#include <qdb/kernel/builder.h>
#include <qdb/kernel/column_value.h>
#include <qdb/kernel/gen.h>
#include <qdb/modules/qumirdb.h>
#include <qdb/plan/types/date.h>
#include <qdb/plan/types/decimal.h>
#include <qdb/plan/types/nullable.h>
#include <qdb/plan/types/type_text.h>

#include <qumir/error.h>

#include <algorithm>
#include <span>

namespace NQdb::NKernel {

using namespace NQumir::NAst;

namespace {

using NQumir::NRegistry::QumirDbNamedType;

TTypePtr ColumnPointerType(NQumir::NAst::TTypeFactory& types, const TTypePtr& columnType, const TTypePtr& rowSetType) {
    auto rowSetStruct = TMaybeType<TStructType>(UnwrapNamedValueType(rowSetType));
    if (rowSetStruct) {
        for (const auto& [name, type] : rowSetStruct.Cast()->Fields) {
            if (name == "Columns") {
                return type;
            }
        }
    }
    return types.MakePointer(columnType ? columnType : QumirDbNamedType(types, "TColumn"));
}

TTypePtr PointerPointeeOr(NQumir::NAst::TTypeFactory& types, const TTypePtr& pointerType, const TTypePtr& fallback) {
    if (auto pointer = TMaybeType<TPointerType>(pointerType)) {
        return pointer.Cast()->PointeeType;
    }
    return fallback
        ? fallback
        : QumirDbNamedType(types, "TColumn");
}

TAggregateKeyDescriptor JoinKeyAggregateShim(const TJoinKeyDescriptor& key) {
    TAggregateKeyDescriptor shim;
    shim.TypeName = key.TypeName;
    shim.LookupTypeName = key.LookupTypeName;
    shim.StoredTypeName = key.StoredTypeName;
    shim.KeyType = key.KeyType;
    shim.LookupType = key.LookupType;
    shim.StoredType = key.StoredType;
    shim.Size = key.Size;
    shim.Alignment = key.Alignment;
    shim.Fields.reserve(key.Fields.size());
    for (const auto& field : key.Fields) {
        shim.Fields.push_back(
            TAggregateKeyField{
                .ColumnName = field.LeftColumnName,
                .ColumnIndex = field.LeftColumnIndex,
                .Type = field.Type,
                .LookupType = field.LookupType,
                .StoredType = field.StoredType,
                .IsNullable = field.IsNullable,
                .Offset = field.Offset,
                .Size = field.Size,
                .Alignment = field.Alignment,
            });
    }
    return shim;
}


// A join key read from batch row `rowVar` of the key_column_N columns: Setup
// declares the per-field temporaries (prefix + N), Value builds the
// <named LookupKey> struct in the order the struct declares its fields
// (key_N <- value, valid_N <- validity). TKeyDescriptor is TJoinKeyDescriptor
// or its TAggregateKeyDescriptor shim.
struct TKeyReadAst {
    std::vector<TExprPtr> Setup;
    TExprPtr Value;
};

template <typename TKeyDescriptor>
TKeyReadAst GenKeyReadAst(
    NQumir::NAst::TTypeFactory& types,
    const TKeyDescriptor& key,
    const std::string& rowVar,
    const std::string& temporaryPrefix,
    const TTypePtr& stringViewType)
{
    NQumir::TLocation loc{};
    std::vector<TColumnValueAst> keyFields;
    keyFields.reserve(key.Fields.size());
    for (size_t fieldIndex = 0; fieldIndex < key.Fields.size(); ++fieldIndex) {
        const auto& keyField = key.Fields[fieldIndex];
        auto logicalType = KeyColumnType(
            types, keyField.LookupType, keyField.Type, keyField.IsNullable);
        keyFields.push_back(BuildColumnValueAst(
            types, "key_column_" + std::to_string(fieldIndex),
            rowVar,
            temporaryPrefix + std::to_string(fieldIndex),
            std::move(logicalType),
            stringViewType));
    }
    auto namedKey = TMaybeType<TNamedType>(key.LookupType);
    auto keyStruct = namedKey
        ? TMaybeType<TStructType>(namedKey.Cast()->UnderlyingType())
        : TMaybeType<TStructType>(key.LookupType);
    if (!keyStruct) {
        throw NQumir::TError("join key must be a struct");
    }
    std::vector<TExprPtr> structFields;
    structFields.reserve(keyStruct.Cast()->Fields.size());
    for (const auto& [fieldName, fieldType] : keyStruct.Cast()->Fields) {
        const bool validity = fieldName.starts_with("valid_");
        const std::string_view prefix = validity
            ? "valid_"
            : "key_";
        const size_t fieldIndex = std::stoull(fieldName.substr(prefix.size()));
        structFields.push_back(
            validity ? keyFields[fieldIndex].IsValid : keyFields[fieldIndex].Value);
    }
    TKeyReadAst result;
    for (auto& keyField : keyFields) {
        result.Setup.insert(
            result.Setup.end(),
            std::make_move_iterator(keyField.Setup.begin()),
            std::make_move_iterator(keyField.Setup.end()));
    }
    result.Value =
        NQumir::MakeIntrusive<TStructConstructExpr>(loc, key.LookupType, std::move(structFields));
    return result;
}

} // namespace

std::vector<NQumir::NAst::TExprPtr> GenKeyTypeDecls(const TAggregateKeyDescriptor& key) {
    NQumir::TLocation loc{};
    std::vector<NQumir::NAst::TExprPtr> stmts;
    if (!key.LookupTypeName.empty()) {
        stmts.push_back(NQumir::MakeIntrusive<TTypeDeclStmt>(loc, key.LookupType));
    }
    if (!key.StoredTypeName.empty()) {
        stmts.push_back(NQumir::MakeIntrusive<TTypeDeclStmt>(loc, key.StoredType));
    } else if (TMaybeType<TNamedType>(key.KeyType)) {
        stmts.push_back(NQumir::MakeIntrusive<TTypeDeclStmt>(loc, key.KeyType));
    }
    return stmts;
}

std::vector<NQumir::NAst::TExprPtr> GenJoinKeyTypeDecls(const TJoinKeyDescriptor& key) {
    return GenKeyTypeDecls(JoinKeyAggregateShim(key));
}

std::vector<NQumir::NAst::TExprPtr> GenJoinKeyOpsFunDecls(NQumir::NAst::TTypeFactory& types, const TJoinKeyDescriptor& key) {
    auto functions = GenKeyOperationFunDecls(types, JoinKeyAggregateShim(key));
    auto addValidity = [&](const TTypePtr& type) {
        namespace Oz = NOz;
        // Hash table equality groups NULL keys together. Reject NULL components
        // for ordinary equality, while allowing NULL-equal keys for set membership.
        TExprPtr valid = Oz::Bool(types, true);
        for (size_t i = 0; i < key.Fields.size(); ++i) {
            if (key.Fields[i].IsNullable && !key.Fields[i].NullsEqual) {
                valid = Oz::Bin(
                    TOperator("&&"),
                    std::move(valid),
                    Oz::Field("key", "valid_" + std::to_string(i)));
            }
        }
        Oz::TFunBuilder builder("jt_key_valid");
        builder.Param("key", type)
            .Return(types.Make<TBoolType>())
            .Stmt(Oz::Return(std::move(valid)));
        functions.push_back(std::move(builder).Build());
    };
    addValidity(key.StoredType);
    if (key.HasDistinctLookupType()) {
        addValidity(key.LookupType);
    }
    return functions;
}

std::vector<NQumir::NAst::TExprPtr> GenJoinKeyOwnershipFunDecls(NQumir::NAst::TTypeFactory& types, const TJoinKeyDescriptor& key) {
    return GenKeyOwnershipFunDecls(types, JoinKeyAggregateShim(key));
}

NQumir::NAst::TExprPtr GenJoinInsertKeyOnlyAst(
    NQumir::NAst::TTypeFactory& types,
    const TJoinKeyDescriptor& key,
    const std::string& funcName,
    NQumir::NAst::TTypePtr columnType,
    NQumir::NAst::TTypePtr rowSetType,
    NQumir::NAst::TTypePtr hashTableType,
    NQumir::NAst::TTypePtr pairBufferType,
    NQumir::NAst::TTypePtr stringViewType)
{
    NQumir::TLocation loc{};

    auto i64Type = types.MakeInteger();
    auto u8Type = types.MakeInteger(TIntegerType::U8);
    auto boolType = types.Make<TBoolType>();
    auto ptrU8Type = types.MakePointer(u8Type);
    auto ptrI64Type = types.MakePointer(i64Type);

    auto ident = [&](const std::string& name) -> TExprPtr {
        return NQumir::MakeIntrusive<TIdentExpr>(loc, name);
    };
    auto number = [&](int64_t value, TTypePtr type) -> TExprPtr {
        auto result = NQumir::MakeIntrusive<TNumberExpr>(loc, value, types);
        result->Type = std::move(type);
        return result;
    };
    auto numI64 = [&](int64_t value) {
        return number(value, i64Type);
    };
    auto binary = [&](const char* op, TExprPtr left, TExprPtr right) -> TExprPtr {
        return NQumir::MakeIntrusive<TBinaryExpr>(loc, TOperator(op), std::move(left), std::move(right));
    };
    auto call = [&](const std::string& name, std::vector<TExprPtr> args) -> TExprPtr {
        return NQumir::MakeIntrusive<TCallExpr>(loc, ident(name), std::move(args));
    };
    auto cast = [&](TExprPtr expr, TTypePtr type) -> TExprPtr {
        return NQumir::MakeIntrusive<TCastExpr>(loc, std::move(expr), std::move(type));
    };
    auto assign = [&](const std::string& name, TExprPtr value) -> TExprPtr {
        return NQumir::MakeIntrusive<TAssignExpr>(loc, name, std::move(value));
    };
    auto var = [&](const std::string& name, TTypePtr type) -> TExprPtr {
        return NQumir::MakeIntrusive<TVarStmt>(loc, name, std::move(type));
    };
    auto block = [&](std::vector<TExprPtr> stmts) -> TExprPtr {
        return NQumir::MakeIntrusive<TBlockExpr>(loc, std::move(stmts));
    };
    auto field = [&](const std::string& object, const std::string& name) -> TExprPtr {
        return NQumir::MakeIntrusive<TFieldAccessExpr>(loc, ident(object), name);
    };

    auto hashTableRefType = types.MakeReference(AsNamed(types, "HashTable", hashTableType));
    auto rowSetRefType = types.MakeReference(AsNamed(types, "TRowSet", rowSetType));
    auto pairBufferRefType =
        types.MakeReference(AsNamed(types, "PairBuffer", pairBufferType));

    // Same ABI prefix as GenJoinProcessAst.
    std::vector<TParam> params = {
        NQumir::MakeIntrusive<TVarStmt>(loc, "own", hashTableRefType),
        NQumir::MakeIntrusive<TVarStmt>(loc, "opp", hashTableRefType),
        NQumir::MakeIntrusive<TVarStmt>(loc, "batch", rowSetRefType),
        NQumir::MakeIntrusive<TVarStmt>(loc, "key_columns", ptrI64Type),
        NQumir::MakeIntrusive<TVarStmt>(loc, "batch_idx", i64Type),
        NQumir::MakeIntrusive<TVarStmt>(loc, "pairs", pairBufferRefType),
    };

    auto ptrColumnType = ColumnPointerType(types, columnType, rowSetType);
    auto columnValueType = PointerPointeeOr(types, ptrColumnType, columnType);
    auto columnAt = [&](size_t fieldIndex) -> TExprPtr {
        return NQumir::MakeIntrusive<TIndexExpr>(
            loc,
            ident("cols"),
            NQumir::MakeIntrusive<TIndexExpr>(
                loc,
                ident("key_columns"),
                numI64(static_cast<int64_t>(fieldIndex))));
    };

    std::vector<TExprPtr> body;
    body.push_back(var("n", i64Type));
    body.push_back(assign("n", field("batch", "RowCount")));
    body.push_back(var("selection", ptrU8Type));
    body.push_back(assign("selection", field("batch", "Selection")));
    body.push_back(var("cols", ptrColumnType));
    body.push_back(assign("cols", field("batch", "Columns")));
    for (size_t fi = 0; fi < key.Fields.size(); ++fi) {
        const std::string name = "key_column_" + std::to_string(fi);
        body.push_back(var(name, columnValueType));
        body.push_back(assign(name, columnAt(fi)));
    }
    body.push_back(var("selection_is_null", boolType));
    body.push_back(
        assign("selection_is_null", binary("==", cast(ident("selection"), i64Type), numI64(0))));
    body.push_back(var("i", i64Type));
    body.push_back(assign("i", numI64(0)));

    auto keyRead = GenKeyReadAst(types, key, "i", "key_value_", stringViewType);

    body.push_back(var("stored_witness", key.StoredType));
    body.push_back(assign("stored_witness", ZeroValueExpr(types, key.StoredType)));

    auto u64Type = types.MakeInteger(TIntegerType::U64);
    auto insertCall = call(
        "jt_insert_slot_only",
        {
            ident("own"),
            ident("key_value"),
            ident("stored_witness"),
            cast(call("rh_hash", {ident("key_value")}), u64Type),
        });

    std::vector<TExprPtr> process;
    process.insert(
        process.end(),
        std::make_move_iterator(keyRead.Setup.begin()),
        std::make_move_iterator(keyRead.Setup.end()));
    process.push_back(var("key_value", key.LookupType));
    process.push_back(assign("key_value", std::move(keyRead.Value)));
    process.push_back(
        NQumir::MakeIntrusive<TIfExpr>(
            loc,
            NQumir::MakeIntrusive<TUnaryExpr>(loc, TOperator("!"), std::move(insertCall)),
            block({NQumir::MakeIntrusive<TReturnExpr>(loc, number(0, boolType))}),
            nullptr));

    auto selected = binary(
        "||",
        ident("selection_is_null"),
        binary(
            "!=",
            NQumir::MakeIntrusive<TIndexExpr>(loc, ident("selection"), ident("i")),
            number(0, u8Type)));
    auto loop = block({
        NQumir::MakeIntrusive<TIfExpr>(loc, std::move(selected), block(std::move(process)), nullptr),
        assign("i", binary("+", ident("i"), numI64(1))),
    });
    body.push_back(
        NQumir::MakeIntrusive<TWhileStmtExpr>(
            loc,
            binary("<", ident("i"), ident("n")),
            std::move(loop)));
    body.push_back(NQumir::MakeIntrusive<TReturnExpr>(loc, number(1, boolType)));

    return NQumir::MakeIntrusive<TFunDecl>(
        loc,
        funcName,
        std::vector<TGenericParam>{},
        std::move(params),
        NQumir::MakeIntrusive<TBlockExpr>(loc, std::move(body)),
        boolType);
}

NQumir::NAst::TExprPtr GenJoinFinalizeSemiAntiAst(
    NQumir::NAst::TTypeFactory& types,
    const TJoinKeyDescriptor& key,
    bool isAnti,
    const std::string& funcName,
    NQumir::NAst::TTypePtr hashTableType,
    NQumir::NAst::TTypePtr pairBufferType)
{
    NQumir::TLocation loc{};

    auto i64Type = types.MakeInteger();
    auto boolType = types.Make<TBoolType>();
    auto ptrI64Type = types.MakePointer(i64Type);

    auto ident = [&](const std::string& name) -> TExprPtr {
        return NQumir::MakeIntrusive<TIdentExpr>(loc, name);
    };
    auto number = [&](int64_t value, TTypePtr type) -> TExprPtr {
        auto result = NQumir::MakeIntrusive<TNumberExpr>(loc, value, types);
        result->Type = std::move(type);
        return result;
    };
    auto numI64 = [&](int64_t value) {
        return number(value, i64Type);
    };
    auto binary = [&](const char* op, TExprPtr left, TExprPtr right) -> TExprPtr {
        return NQumir::MakeIntrusive<TBinaryExpr>(loc, TOperator(op), std::move(left), std::move(right));
    };
    auto call = [&](const std::string& name, std::vector<TExprPtr> args) -> TExprPtr {
        return NQumir::MakeIntrusive<TCallExpr>(loc, ident(name), std::move(args));
    };
    auto cast = [&](TExprPtr expr, TTypePtr type) -> TExprPtr {
        return NQumir::MakeIntrusive<TCastExpr>(loc, std::move(expr), std::move(type));
    };
    auto assign = [&](const std::string& name, TExprPtr value) -> TExprPtr {
        return NQumir::MakeIntrusive<TAssignExpr>(loc, name, std::move(value));
    };
    auto var = [&](const std::string& name, TTypePtr type) -> TExprPtr {
        return NQumir::MakeIntrusive<TVarStmt>(loc, name, std::move(type));
    };
    auto block = [&](std::vector<TExprPtr> stmts) -> TExprPtr {
        return NQumir::MakeIntrusive<TBlockExpr>(loc, std::move(stmts));
    };
    auto field = [&](const std::string& object, const std::string& name) -> TExprPtr {
        return NQumir::MakeIntrusive<TFieldAccessExpr>(loc, ident(object), name);
    };
    auto index = [&](TExprPtr arr, TExprPtr idx) -> TExprPtr {
        return NQumir::MakeIntrusive<TIndexExpr>(loc, std::move(arr), std::move(idx));
    };

    auto hashTableRefType = types.MakeReference(AsNamed(types, "HashTable", hashTableType));
    auto pairBufferRefType =
        types.MakeReference(AsNamed(types, "PairBuffer", pairBufferType));

    // Key pointer types for GroupKeys (own) and Keys (opp)
    auto ptrKeyType = types.MakePointer(key.KeyType);

    std::vector<TParam> params = {
        NQumir::MakeIntrusive<TVarStmt>(loc, "own", hashTableRefType),
        NQumir::MakeIntrusive<TVarStmt>(loc, "opp", hashTableRefType),
        NQumir::MakeIntrusive<TVarStmt>(loc, "pairs", pairBufferRefType),
    };

    std::vector<TExprPtr> body;
    // own_gkeys = cast(own.GroupKeys) <ptr Key>
    body.push_back(var("own_gkeys", ptrKeyType));
    body.push_back(assign("own_gkeys", cast(field("own", "GroupKeys"), ptrKeyType)));
    // own_aggs = own.AggBuffers
    auto ptrPtrI64Type = types.MakePointer(ptrI64Type);
    body.push_back(var("own_aggs", ptrPtrI64Type));
    body.push_back(assign("own_aggs", field("own", "AggBuffers")));
    // own_counts = own_aggs[0], own_datas = own_aggs[2]
    body.push_back(var("own_counts", ptrI64Type));
    body.push_back(assign("own_counts", index(ident("own_aggs"), numI64(0))));
    body.push_back(var("own_datas", ptrI64Type));
    body.push_back(assign("own_datas", index(ident("own_aggs"), numI64(2))));
    // opp_keys = cast(opp.Keys) <ptr Key>
    body.push_back(var("opp_keys", ptrKeyType));
    body.push_back(assign("opp_keys", cast(field("opp", "Keys"), ptrKeyType)));
    // slot = 0
    body.push_back(var("slot", i64Type));
    body.push_back(assign("slot", numI64(0)));

    // Inner bucket drain loop body (built once, reused by reference in while)
    // while k < bcount: if !pb_push(pairs, bdata[k], -1): return #f; k++
    std::vector<TExprPtr> drainBody;
    {
        auto pushCall = call(
            "pb_push",
            {
                ident("pairs"),
                index(ident("bdata"), ident("k")),
                numI64(-1),
            });
        drainBody.push_back(
            NQumir::MakeIntrusive<TIfExpr>(
                loc,
                NQumir::MakeIntrusive<TUnaryExpr>(loc, TOperator("!"), std::move(pushCall)),
                block({NQumir::MakeIntrusive<TReturnExpr>(loc, number(0, boolType))}),
                nullptr));
        drainBody.push_back(assign("k", binary("+", ident("k"), numI64(1))));
    }

    // Outer slot loop body
    std::vector<TExprPtr> slotBody;
    {
        // key = own_gkeys[slot]
        slotBody.push_back(var("key", key.KeyType));
        slotBody.push_back(assign("key", index(ident("own_gkeys"), ident("slot"))));
        // opp_slot = rh_lookup_slot(opp_keys, opp.Ctrl, opp.SlotId, opp.Capacity,
        // key)
        slotBody.push_back(var("opp_slot", i64Type));
        slotBody.push_back(assign(
            "opp_slot",
            call(
                "rh_lookup_slot",
                {
                    ident("opp_keys"),
                    field("opp", "Ctrl"),
                    field("opp", "SlotId"),
                    field("opp", "Capacity"),
                    ident("key"),
                })));
        // A NULL component in ordinary equality never matches another NULL.
        slotBody.push_back(var("found", boolType));
        slotBody.push_back(assign(
            "found",
            binary(
                "&&",
                call("jt_key_valid", {ident("key")}),
                binary("!=", ident("opp_slot"), numI64(-1)))));
        // emit_condition: SEMI -> found; ANTI -> !found
        TExprPtr emitCond = isAnti
            ? NQumir::StaticPointerCast<TExpr>(
                NQumir::MakeIntrusive<TUnaryExpr>(loc, TOperator("!"), ident("found")))
            : ident("found");
        // if emit_condition: drain bucket
        std::vector<TExprPtr> emitBody;
        {
            emitBody.push_back(var("bcount", i64Type));
            emitBody.push_back(assign("bcount", index(ident("own_counts"), ident("slot"))));
            emitBody.push_back(var("bdata", ptrI64Type));
            emitBody.push_back(
                assign("bdata", cast(index(ident("own_datas"), ident("slot")), ptrI64Type)));
            emitBody.push_back(var("k", i64Type));
            emitBody.push_back(assign("k", numI64(0)));
            emitBody.push_back(
                NQumir::MakeIntrusive<TWhileStmtExpr>(
                    loc,
                    binary("<", ident("k"), ident("bcount")),
                    block(std::vector<TExprPtr>(drainBody))));
        }
        slotBody.push_back(
            NQumir::MakeIntrusive<TIfExpr>(
                loc,
                std::move(emitCond),
                block(std::move(emitBody)),
                nullptr));
        slotBody.push_back(assign("slot", binary("+", ident("slot"), numI64(1))));
    }

    body.push_back(
        NQumir::MakeIntrusive<TWhileStmtExpr>(
            loc,
            binary("<", ident("slot"), field("own", "Size")),
            block(std::move(slotBody))));
    body.push_back(NQumir::MakeIntrusive<TReturnExpr>(loc, number(1, boolType)));

    return NQumir::MakeIntrusive<TFunDecl>(
        loc,
        funcName,
        std::vector<TGenericParam>{},
        std::move(params),
        NQumir::MakeIntrusive<TBlockExpr>(loc, std::move(body)),
        boolType);
}

namespace {

enum class EJoinBatchMode {
    ProbeInsert,
    ProbeOnly,
    InsertOnly,
    ProbeMark,
    SemiProbe,
};

NQumir::NAst::TExprPtr GenJoinBatchAst(
    NQumir::NAst::TTypeFactory& types,
    const TJoinKeyDescriptor& key,
    bool isLeft,
    const std::string& funcName,
    NQumir::NAst::TTypePtr columnType,
    NQumir::NAst::TTypePtr rowSetType,
    NQumir::NAst::TTypePtr hashTableType,
    NQumir::NAst::TTypePtr pairBufferType,
    NQumir::NAst::TTypePtr stringViewType,
    EJoinBatchMode mode,
    bool hasPrecomputedHash,
    bool isAnti = false,
    bool markMatched = false,
    bool keyDecides = false)
{
    NQumir::TLocation loc{};

    auto i64Type = types.MakeInteger();
    auto u8Type = types.MakeInteger(TIntegerType::U8);
    auto u64Type = types.MakeInteger(TIntegerType::U64);
    auto boolType = types.Make<TBoolType>();
    auto ptrU8Type = types.MakePointer(u8Type);
    auto ptrU64Type = types.MakePointer(u64Type);
    auto ptrI64Type = types.MakePointer(i64Type);
    auto ptrI8Type = types.MakePointer(types.MakeInteger(TIntegerType::I8));

    auto ident = [&](const std::string& name) -> TExprPtr {
        return NQumir::MakeIntrusive<TIdentExpr>(loc, name);
    };
    auto number = [&](int64_t value, TTypePtr type) -> TExprPtr {
        auto result = NQumir::MakeIntrusive<TNumberExpr>(loc, value, types);
        result->Type = std::move(type);
        return result;
    };
    auto numI64 = [&](int64_t value) {
        return number(value, i64Type);
    };
    auto binary = [&](const char* op, TExprPtr left, TExprPtr right) -> TExprPtr {
        return NQumir::MakeIntrusive<TBinaryExpr>(loc, TOperator(op), std::move(left), std::move(right));
    };
    auto call = [&](const std::string& name, std::vector<TExprPtr> args) -> TExprPtr {
        return NQumir::MakeIntrusive<TCallExpr>(loc, ident(name), std::move(args));
    };
    auto cast = [&](TExprPtr expr, TTypePtr type) -> TExprPtr {
        return NQumir::MakeIntrusive<TCastExpr>(loc, std::move(expr), std::move(type));
    };
    auto assign = [&](const std::string& name, TExprPtr value) -> TExprPtr {
        return NQumir::MakeIntrusive<TAssignExpr>(loc, name, std::move(value));
    };
    auto var = [&](const std::string& name, TTypePtr type) -> TExprPtr {
        return NQumir::MakeIntrusive<TVarStmt>(loc, name, std::move(type));
    };
    auto block = [&](std::vector<TExprPtr> stmts) -> TExprPtr {
        return NQumir::MakeIntrusive<TBlockExpr>(loc, std::move(stmts));
    };
    auto field = [&](const std::string& object, const std::string& name) -> TExprPtr {
        return NQumir::MakeIntrusive<TFieldAccessExpr>(loc, ident(object), name);
    };

    auto hashTableRefType = types.MakeReference(AsNamed(types, "HashTable", hashTableType));
    auto rowSetRefType = types.MakeReference(AsNamed(types, "TRowSet", rowSetType));
    auto rowSetPtrType = types.MakePointer(AsNamed(types, "TRowSet", rowSetType));
    auto pairBufferRefType =
        types.MakeReference(AsNamed(types, "PairBuffer", pairBufferType));
    std::vector<TParam> params;
    if (mode == EJoinBatchMode::ProbeInsert || mode == EJoinBatchMode::InsertOnly) {
        params.push_back(NQumir::MakeIntrusive<TVarStmt>(loc, "own", hashTableRefType));
        params.push_back(NQumir::MakeIntrusive<TVarStmt>(loc, "opp", hashTableRefType));
    } else {
        params.push_back(NQumir::MakeIntrusive<TVarStmt>(loc, "build", hashTableRefType));
    }
    params.push_back(NQumir::MakeIntrusive<TVarStmt>(loc, "batch", rowSetRefType));
    params.push_back(NQumir::MakeIntrusive<TVarStmt>(loc, "key_columns", ptrI64Type));
    params.push_back(NQumir::MakeIntrusive<TVarStmt>(loc, "batch_idx", i64Type));
    params.push_back(NQumir::MakeIntrusive<TVarStmt>(loc, "pairs", pairBufferRefType));
    params.push_back(NQumir::MakeIntrusive<TVarStmt>(loc, "left_store", rowSetPtrType));
    params.push_back(NQumir::MakeIntrusive<TVarStmt>(loc, "right_store", rowSetPtrType));
    params.push_back(NQumir::MakeIntrusive<TVarStmt>(loc, "arena", ptrI8Type));

    auto ptrColumnType = ColumnPointerType(types, columnType, rowSetType);
    auto columnValueType = PointerPointeeOr(types, ptrColumnType, columnType);
    auto columnAt = [&](size_t fieldIndex) -> TExprPtr {
        return NQumir::MakeIntrusive<TIndexExpr>(
            loc,
            ident("cols"),
            NQumir::MakeIntrusive<TIndexExpr>(
                loc,
                ident("key_columns"),
                numI64(static_cast<int64_t>(fieldIndex))));
    };

    std::vector<TExprPtr> body;
    body.push_back(var("n", i64Type));
    body.push_back(assign("n", field("batch", "RowCount")));
    body.push_back(var("selection", ptrU8Type));
    body.push_back(assign("selection", field("batch", "Selection")));
    body.push_back(var("cols", ptrColumnType));
    body.push_back(assign("cols", field("batch", "Columns")));
    for (size_t fieldIndex = 0; fieldIndex < key.Fields.size(); ++fieldIndex) {
        const std::string name = "key_column_" + std::to_string(fieldIndex);
        body.push_back(var(name, columnValueType));
        body.push_back(assign(name, columnAt(fieldIndex)));
    }
    body.push_back(var("selection_is_null", boolType));
    body.push_back(
        assign("selection_is_null", binary("==", cast(ident("selection"), i64Type), numI64(0))));
    // The stored_witness value only binds the StoredKey template type at the
    // generic dual-key call sites; a zero value works for every mode.
    body.push_back(var("stored_witness", key.StoredType));
    body.push_back(assign("stored_witness", ZeroValueExpr(types, key.StoredType)));
    if (hasPrecomputedHash) {
        body.push_back(var("hash_ptr", ptrU64Type));
        body.push_back(assign("hash_ptr", field("batch", "Hash")));
    }
    body.push_back(var("i", i64Type));
    body.push_back(assign("i", numI64(0)));

    auto keyRead = GenKeyReadAst(types, key, "i", "key_value_", stringViewType);

    // own_row_id = (batch_idx << 32) | (i & 0xffffffff)
    auto ownRowId = binary(
        "+",
        binary("<<", ident("batch_idx"), numI64(32)),
        binary("&", ident("i"), numI64(0xffffffff)));

    std::vector<TExprPtr> keyValueSetup = {
        var("key_value", key.LookupType),
        assign("key_value", std::move(keyRead.Value)),
        var("hash_value", u64Type),
    };
    if (hasPrecomputedHash) {
        // hash_ptr is only guaranteed non-null when the shuffle upstream produced
        // a single-batch (view) output; the rarer multi-batch gather path leaves
        // it null, so fall back to rh_hash per row.
        keyValueSetup.push_back(
            NQumir::MakeIntrusive<TIfExpr>(
                loc,
                binary("!=", cast(ident("hash_ptr"), i64Type), numI64(0)),
                block({
                    assign(
                        "hash_value",
                        NQumir::MakeIntrusive<TIndexExpr>(loc, ident("hash_ptr"), ident("i"))),
                }),
                block(
                    {assign("hash_value", cast(call("rh_hash", {ident("key_value")}), u64Type))})));
    } else {
        keyValueSetup.push_back(
            assign("hash_value", cast(call("rh_hash", {ident("key_value")}), u64Type)));
    }

    TExprPtr emitCall;
    if (mode == EJoinBatchMode::ProbeInsert) {
        emitCall = call(
            "jt_emit_and_insert",
            {
                ident("own"),
                ident("opp"),
                ident("key_value"),
                ident("stored_witness"),
                std::move(ownRowId),
                numI64(isLeft ? 1 : 0),
                numI64(markMatched ? 1 : 0),
                ident("pairs"),
                ident("left_store"),
                ident("right_store"),
                ident("arena"),
                ident("hash_value"),
            });
    } else if (mode == EJoinBatchMode::ProbeOnly) {
        emitCall = call(
            "jt_probe_and_emit",
            {
                ident("build"),
                ident("key_value"),
                ident("stored_witness"),
                std::move(ownRowId),
                numI64(isLeft ? 1 : 0),
                numI64(markMatched ? 1 : 0),
                ident("pairs"),
                ident("left_store"),
                ident("right_store"),
                ident("arena"),
                ident("batch"),
                ident("batch"),
                ident("hash_value"),
            });
    } else if (mode == EJoinBatchMode::InsertOnly) {
        emitCall = call(
            "jt_insert_row_only",
            {
                ident("own"),
                ident("key_value"),
                ident("stored_witness"),
                std::move(ownRowId),
                ident("hash_value"),
            });
    } else if (mode == EJoinBatchMode::SemiProbe) {
        emitCall = call(
            "jt_probe_semi",
            {
                ident("build"),
                ident("key_value"),
                ident("stored_witness"),
                std::move(ownRowId),
                numI64(isAnti ? 1 : 0),
                ident("pairs"),
                ident("hash_value"),
            });
    } else {
        emitCall = call(
            "jt_probe_and_mark",
            {
                ident("build"),
                ident("key_value"),
                ident("stored_witness"),
                std::move(ownRowId),
                numI64(keyDecides ? 1 : 0),
                ident("left_store"),
                ident("right_store"),
                ident("arena"),
                ident("batch"),
                ident("hash_value"),
            });
    }

    std::vector<TExprPtr> process;
    process.insert(
        process.end(),
        std::make_move_iterator(keyRead.Setup.begin()),
        std::make_move_iterator(keyRead.Setup.end()));
    process.insert(
        process.end(),
        std::make_move_iterator(keyValueSetup.begin()),
        std::make_move_iterator(keyValueSetup.end()));
    // if (!jt_emit_and_insert(...)) return false;
    process.push_back(
        NQumir::MakeIntrusive<TIfExpr>(
            loc,
            NQumir::MakeIntrusive<TUnaryExpr>(loc, TOperator("!"), std::move(emitCall)),
            block({NQumir::MakeIntrusive<TReturnExpr>(loc, number(0, boolType))}),
            nullptr));

    auto selected = binary(
        "||",
        ident("selection_is_null"),
        binary(
            "!=",
            NQumir::MakeIntrusive<TIndexExpr>(loc, ident("selection"), ident("i")),
            number(0, u8Type)));
    auto loop = block({
        NQumir::MakeIntrusive<TIfExpr>(loc, std::move(selected), block(std::move(process)), nullptr),
        assign("i", binary("+", ident("i"), numI64(1))),
    });
    body.push_back(
        NQumir::MakeIntrusive<TWhileStmtExpr>(
            loc,
            binary("<", ident("i"), ident("n")),
            std::move(loop)));
    body.push_back(NQumir::MakeIntrusive<TReturnExpr>(loc, number(1, boolType)));

    auto function = NQumir::MakeIntrusive<TFunDecl>(
        loc,
        funcName,
        std::vector<TGenericParam>{},
        std::move(params),
        NQumir::MakeIntrusive<TBlockExpr>(loc, std::move(body)),
        boolType);
    return function;
}

} // namespace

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
    bool hasPrecomputedHash,
    bool markMatched)
{
    return GenJoinBatchAst(
        types, key,
        isLeft,
        funcName,
        std::move(columnType),
        std::move(rowSetType),
        std::move(hashTableType),
        std::move(pairBufferType),
        std::move(stringViewType),
        EJoinBatchMode::ProbeInsert,
        hasPrecomputedHash,
        /*isAnti=*/false,
        markMatched);
}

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
    bool hasPrecomputedHash)
{
    return GenJoinBatchAst(
        types, key,
        isLeft,
        funcName,
        std::move(columnType),
        std::move(rowSetType),
        std::move(hashTableType),
        std::move(pairBufferType),
        std::move(stringViewType),
        EJoinBatchMode::InsertOnly,
        hasPrecomputedHash);
}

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
    bool hasPrecomputedHash,
    bool markMatched)
{
    return GenJoinBatchAst(
        types, key,
        isLeft,
        funcName,
        std::move(columnType),
        std::move(rowSetType),
        std::move(hashTableType),
        std::move(pairBufferType),
        std::move(stringViewType),
        EJoinBatchMode::ProbeOnly,
        hasPrecomputedHash,
        /*isAnti=*/false,
        markMatched);
}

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
    bool hasPrecomputedHash)
{
    return GenJoinBatchAst(
        types, key,
        /*isLeft=*/true,
        funcName,
        std::move(columnType),
        std::move(rowSetType),
        std::move(hashTableType),
        std::move(pairBufferType),
        std::move(stringViewType),
        EJoinBatchMode::SemiProbe,
        hasPrecomputedHash,
        isAnti);
}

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
    bool hasPrecomputedHash)
{
    return GenJoinBatchAst(
        types, key,
        /*isLeft=*/false,
        funcName,
        std::move(columnType),
        std::move(rowSetType),
        std::move(hashTableType),
        std::move(pairBufferType),
        std::move(stringViewType),
        EJoinBatchMode::ProbeMark,
        hasPrecomputedHash,
        /*isAnti=*/false,
        /*markMatched=*/false,
        keyDecides);
}

NQumir::NAst::TExprPtr GenJoinStageAst(
    NQumir::NAst::TTypeFactory& types,
    const TJoinKeyDescriptor& key,
    EJoinType type,
    bool hasResidual,
    NQumir::NAst::TTypePtr rowSetType,
    NQumir::NAst::TTypePtr hashTableType,
    NQumir::NAst::TTypePtr pairBufferType)
{
    namespace Oz = NKernel::NOz;

    auto i64Type = types.MakeInteger(TIntegerType::I64);
    auto boolType = types.Make<TBoolType>();
    auto ptrI64Type = types.MakePointer(i64Type);
    auto ptrI8Type = types.MakePointer(types.MakeInteger(TIntegerType::I8));
    auto hashTableRefType = types.MakeReference(AsNamed(types, "HashTable", hashTableType));
    auto rowSetRefType = types.MakeReference(AsNamed(types, "TRowSet", rowSetType));
    auto rowSetPtrType = types.MakePointer(AsNamed(types, "TRowSet", rowSetType));
    auto pairBufferRefType =
        types.MakeReference(AsNamed(types, "PairBuffer", pairBufferType));

    auto number = [&](int64_t value) -> TExprPtr {
        return Oz::TypedInt(types, value, i64Type);
    };
    auto boolReturn = [&](bool value) -> TExprPtr {
        return Oz::Return(Oz::Bool(types, value));
    };
    const int64_t keySize = static_cast<int64_t>(key.Size);
    const bool isSemiAnti = type == EJoinType::LeftSemi || type == EJoinType::LeftAnti;

    // The left rows of a SEMI/ANTI join are stored before any right row is, so
    // storing them probes nothing.
    auto processLeft = [&]() {
        if (isSemiAnti) {
            return Oz::Call(
                "jt_insert_left_only",
                {
                    Oz::Ident("left"),
                    Oz::Ident("right"),
                    Oz::Ident("batch"),
                    Oz::Ident("left_key_columns"),
                    Oz::Ident("batch_idx"),
                    Oz::Ident("pairs"),
                    Oz::Ident("left_store"),
                    Oz::Ident("right_store"),
                    Oz::Ident("arena"),
                });
        }
        return Oz::Call(
            "jt_process_left",
            {
                Oz::Ident("left"),
                Oz::Ident("right"),
                Oz::Ident("batch"),
                Oz::Ident("left_key_columns"),
                Oz::Ident("batch_idx"),
                Oz::Ident("pairs"),
                Oz::Ident("left_store"),
                Oz::Ident("right_store"),
                Oz::Ident("arena"),
            });
    };
    auto processRight = [&]() {
        return Oz::Call(
            "jt_process_right",
            {
                Oz::Ident("right"),
                Oz::Ident("left"),
                Oz::Ident("batch"),
                Oz::Ident("right_key_columns"),
                Oz::Ident("batch_idx"),
                Oz::Ident("pairs"),
                Oz::Ident("left_store"),
                Oz::Ident("right_store"),
                Oz::Ident("arena"),
            });
    };
    auto streamLeft = [&]() {
        // A residual needs right rows, which the key-only right table lacks.
        if (isSemiAnti && hasResidual) {
            return Oz::Bool(types, false);
        }
        if (isSemiAnti) {
            return Oz::Call(
                "jt_probe_left_semi",
                {
                    Oz::Ident("right"),
                    Oz::Ident("batch"),
                    Oz::Ident("left_key_columns"),
                    Oz::Ident("batch_idx"),
                    Oz::Ident("pairs"),
                    Oz::Ident("left_store"),
                    Oz::Ident("right_store"),
                    Oz::Ident("arena"),
                });
        }
        return Oz::Call(
            "jt_probe_left_stream",
            {
                Oz::Ident("right"),
                Oz::Ident("batch"),
                Oz::Ident("left_key_columns"),
                Oz::Ident("batch_idx"),
                Oz::Ident("pairs"),
                Oz::Ident("left_store"),
                Oz::Ident("right_store"),
                Oz::Ident("arena"),
            });
    };
    auto streamRight = [&]() {
        // A SEMI/ANTI join that built its left side marks the left rows the
        // right stream matches.
        if (isSemiAnti) {
            return Oz::Call(
                "jt_probe_right_mark",
                {
                    Oz::Ident("left"),
                    Oz::Ident("batch"),
                    Oz::Ident("right_key_columns"),
                    Oz::Ident("batch_idx"),
                    Oz::Ident("pairs"),
                    Oz::Ident("left_store"),
                    Oz::Ident("right_store"),
                    Oz::Ident("arena"),
                });
        }
        return Oz::Call(
            "jt_probe_right_stream",
            {
                Oz::Ident("left"),
                Oz::Ident("batch"),
                Oz::Ident("right_key_columns"),
                Oz::Ident("batch_idx"),
                Oz::Ident("pairs"),
                Oz::Ident("left_store"),
                Oz::Ident("right_store"),
                Oz::Ident("arena"),
            });
    };
    auto insertRightKeyOnly = [&]() {
        return Oz::Call(
            "jt_insert_key_only",
            {
                Oz::Ident("right"),
                Oz::Ident("left"),
                Oz::Ident("batch"),
                Oz::Ident("right_key_columns"),
                Oz::Ident("batch_idx"),
                Oz::Ident("pairs"),
            });
    };

    // The symmetric SEMI/ANTI path stores the distinct right keys; a residual
    // needs the right rows, so it streams them against the left side instead.
    auto updateRight = [&]() -> TExprPtr {
        if (isSemiAnti && hasResidual) {
            return Oz::Bool(types, false);
        }
        if (isSemiAnti) {
            return insertRightKeyOnly();
        }
        return processRight();
    };

    // ok = jt_finalize_outer(own, opp, pairs); if !ok return #f;
    // Emits `own`'s rows that had no `opp` match as pairs (own_rowid, -1).
    auto callFinalizeOuter = [&](const char* own, const char* opp) -> std::vector<TExprPtr> {
        return {
            Oz::Assign(
                "ok",
                Oz::Call(
                    "jt_finalize_outer",
                    {
                        Oz::Ident(own),
                        Oz::Ident(opp),
                        Oz::Ident("pairs"),
                    })),
            Oz::If(Oz::Unary(TOperator("!"), Oz::Ident("ok")), Oz::Block({boolReturn(false)})),
        };
    };

    // Swap the two row-ids of every pair in [start, pairs.Count), turning
    // right-unmatched pairs (right_rowid, -1) into canonical (-1, right_rowid)
    // = (left=null, right) order the materializer expects.
    auto swapPairsFrom = [&](TExprPtr start) -> std::vector<TExprPtr> {
        return {
            Oz::Assign("data", Oz::Field("pairs", "Data")),
            Oz::Assign("i", std::move(start)),
            Oz::While(
                Oz::Bin(TOperator("<"), Oz::Ident("i"), Oz::Field("pairs", "Count")),
                Oz::Block({
                    Oz::Assign("tmp", Oz::Index("data", Oz::Mul(Oz::Ident("i"), number(2)))),
                    Oz::ArrayAssign(
                        "data",
                        Oz::Mul(Oz::Ident("i"), number(2)),
                        Oz::Index("data", Oz::Add(Oz::Mul(Oz::Ident("i"), number(2)), number(1)))),
                    Oz::ArrayAssign(
                        "data",
                        Oz::Add(Oz::Mul(Oz::Ident("i"), number(2)), number(1)),
                        Oz::Ident("tmp")),
                    Oz::Assign("i", Oz::Add(Oz::Ident("i"), number(1))),
                })),
        };
    };

    // Local scratch declarations shared by the outer-finalize blocks below.
    auto outerFinalizeVars = [&]() -> std::vector<TExprPtr> {
        return {
            Oz::Var("ok", boolType),
            Oz::Var("data", ptrI64Type),
            Oz::Var("i", i64Type),
            Oz::Var("tmp", i64Type),
        };
    };

    auto rightOuterFinalize = [&]() -> TExprPtr {
        std::vector<TExprPtr> stmts = outerFinalizeVars();
        auto fin = callFinalizeOuter("right", "left");
        stmts.insert(stmts.end(), fin.begin(), fin.end());
        auto swap = swapPairsFrom(number(0));
        stmts.insert(stmts.end(), swap.begin(), swap.end());
        stmts.push_back(boolReturn(true));
        return Oz::Block(std::move(stmts));
    };

    // FULL OUTER: emit left-unmatched (already in (left, -1) order) then
    // right-unmatched (appended as (right, -1)); swap only the appended tail
    // [n, Count) so it reads (-1, right).
    auto fullOuterFinalize = [&]() -> TExprPtr {
        std::vector<TExprPtr> stmts = outerFinalizeVars();
        stmts.push_back(Oz::Var("n", i64Type));
        auto finLeft = callFinalizeOuter("left", "right");
        stmts.insert(stmts.end(), finLeft.begin(), finLeft.end());
        stmts.push_back(Oz::Assign("n", Oz::Field("pairs", "Count")));
        auto finRight = callFinalizeOuter("right", "left");
        stmts.insert(stmts.end(), finRight.begin(), finRight.end());
        auto swap = swapPairsFrom(Oz::Ident("n"));
        stmts.insert(stmts.end(), swap.begin(), swap.end());
        stmts.push_back(boolReturn(true));
        return Oz::Block(std::move(stmts));
    };

    // Null for an inner join, which finalizes nothing.
    auto finalize = [&]() -> TExprPtr {
        // Key existence cannot identify unmatched rows after a residual rejected
        // all candidate pairs. LEFT/RIGHT and SEMI/ANTI joins must use marked
        // streaming finalization; FULL marks the matched rows of both tables.
        if (hasResidual
            && (type == EJoinType::Left || type == EJoinType::Right || isSemiAnti))
        {
            return boolReturn(false);
        }
        if (hasResidual && type == EJoinType::Full) {
            return Oz::Return(
                Oz::Bin(
                    TOperator("&&"),
                    Oz::Call(
                        "jt_emit_by_mark",
                        {Oz::Ident("left"), number(1), Oz::Bool(types, false), Oz::Ident("pairs")}),
                    Oz::Call(
                        "jt_emit_by_mark",
                        {Oz::Ident("right"), number(0), Oz::Bool(types, false), Oz::Ident("pairs")})));
        }
        if (isSemiAnti) {
            return Oz::Return(
                Oz::Call(
                    "jt_finalize_semi_anti",
                    {
                        Oz::Ident("left"),
                        Oz::Ident("right"),
                        Oz::Ident("pairs"),
                    }));
        }
        if (type == EJoinType::Left) {
            return Oz::Return(
                Oz::Call(
                    "jt_finalize_outer",
                    {
                        Oz::Ident("left"),
                        Oz::Ident("right"),
                        Oz::Ident("pairs"),
                    }));
        }
        if (type == EJoinType::Right) {
            return rightOuterFinalize();
        }
        if (type == EJoinType::Full) {
            return fullOuterFinalize();
        }
        return nullptr;
    };

    // A streaming LEFT/RIGHT join builds its preserved side, a streaming
    // SEMI/ANTI join its left side; the stream probe marks the build rows it
    // matches. This emits the unmarked rows, or the marked ones of a SEMI join.
    // Null for INNER, which marks no rows, and FULL, which never streams.
    auto finalizeStream = [&]() -> TExprPtr {
        if (type != EJoinType::Left && type != EJoinType::Right && !isSemiAnti) {
            return nullptr;
        }
        const bool buildIsLeft = type != EJoinType::Right;
        return Oz::Return(
            Oz::Call(
                "jt_emit_by_mark",
                {
                    Oz::Ident(buildIsLeft ? "left" : "right"),
                    number(buildIsLeft ? 1 : 0),
                    Oz::Bool(types, type == EJoinType::LeftSemi),
                    Oz::Ident("pairs"),
                }));
    };

    using namespace NQumir::NAst::NLiterals;

    // The roles of kernel/state/join.oz and the slots it gets them through, in
    // the order of qdb_join_create. A role the library never calls for the join
    // type has a null slot.
    std::vector<TExprPtr> program;
    std::vector<TExprPtr> slots;
    auto fnptrTo = [](const char* name) {
        return Oz::Unary("fnptr"_op, Oz::Ident(name));
    };
    auto storeOrStream = [&](const char* name, TExprPtr value) {
        Oz::TFunBuilder role(name);
        role.Param("left", hashTableRefType)
            .Param("right", hashTableRefType)
            .Param("batch", rowSetRefType)
            .Param("batch_idx", i64Type)
            .Param("pairs", pairBufferRefType)
            .Param("left_store", rowSetPtrType)
            .Param("right_store", rowSetPtrType)
            .Param("arena", ptrI8Type)
            .Param("left_key_columns", ptrI64Type)
            .Param("right_key_columns", ptrI64Type)
            .Return(boolType)
            .Stmt(Oz::Return(std::move(value)));
        program.push_back(std::move(role).Build());
        slots.push_back(fnptrTo(name));
    };
    auto finish = [&](const char* name, TExprPtr body) {
        if (!body) {
            slots.push_back(Oz::NullPtr(types, types.MakePointer(types.MakeFunction(
                {hashTableRefType, hashTableRefType, pairBufferRefType}, boolType))));
            return;
        }
        Oz::TFunBuilder role(name);
        role.Param("left", hashTableRefType)
            .Param("right", hashTableRefType)
            .Param("pairs", pairBufferRefType)
            .Return(boolType)
            .Stmt(std::move(body))
            .Stmt(boolReturn(false));
        program.push_back(std::move(role).Build());
        slots.push_back(fnptrTo(name));
    };
    Oz::TFunBuilder init("join_init");
    init.Param("left", hashTableRefType)
        .Param("right", hashTableRefType)
        .Param("capacity", i64Type)
        .Return(boolType)
        .Stmt(Oz::Return(Oz::Bin(
            TOperator("&&"),
            Oz::Call("jt_init", {Oz::Ident("left"), Oz::Ident("capacity"), number(keySize)}),
            Oz::Call("jt_init", {Oz::Ident("right"), Oz::Ident("capacity"), number(keySize)}))));

    program.push_back(std::move(init).Build());
    slots.push_back(fnptrTo("join_init"));
    storeOrStream("join_update_left", processLeft());
    storeOrStream("join_update_right", updateRight());
    storeOrStream("join_stream_left", streamLeft());
    storeOrStream("join_stream_right", streamRight());
    finish("join_finalize", finalize());
    finish("join_finalize_stream", finalizeStream());
    slots.push_back(fnptrTo("jt_materialize"));
    slots.push_back(fnptrTo("jt_destroy"));
    for (auto& entry : GenStageEntriesAst(types, "join", std::move(slots))) {
        program.push_back(std::move(entry));
    }
    return Oz::Block(std::move(program));
}

std::vector<NQumir::NAst::TExprPtr> GenCrossJoinStageAst(
    NQumir::NAst::TTypeFactory& types,
    EJoinType type,
    NQumir::NAst::TTypePtr rowSetType,
    NQumir::NAst::TTypePtr pairBufferType)
{
    namespace Oz = NKernel::NOz;
    using namespace NQumir::NAst::NLiterals;

    auto i64Type = types.MakeInteger(TIntegerType::I64);
    auto boolType = types.Make<TBoolType>();
    auto u8PtrType =
        types.MakePointer(types.MakeInteger(TIntegerType::U8));
    auto ptrI8Type = types.MakePointer(types.MakeInteger(TIntegerType::I8));
    auto rowSetPtrType = types.MakePointer(AsNamed(types, "TRowSet", rowSetType));
    auto rowSetRefType = types.MakeReference(AsNamed(types, "TRowSet", rowSetType));
    auto pairBufferRefType =
        types.MakeReference(AsNamed(types, "PairBuffer", pairBufferType));

    const bool keepsUnmatchedLeft =
        type == EJoinType::Left || type == EJoinType::Full || type == EJoinType::LeftAnti;
    const bool keepsUnmatchedRight = type == EJoinType::Right || type == EJoinType::Full;
    const bool emitsPairs =
        type == EJoinType::Inner || type == EJoinType::Left || keepsUnmatchedRight;
    if (!emitsPairs && type != EJoinType::LeftSemi && type != EJoinType::LeftAnti) {
        throw NQumir::TError(
            "cross join: unsupported join type " + std::string(JoinTypeName(type)));
    }

    Oz::TFunBuilder emitLeft("cross_join_emit_left");
    emitLeft.Param("batch", rowSetRefType)
        .Param("right_store", rowSetPtrType)
        .Param("right_batch_count", i64Type)
        .Param("right_matched", u8PtrType)
        .Param("pairs", pairBufferRefType)
        .Param("arena", ptrI8Type)
        .Return(boolType)
        .Stmt(Oz::Return(Oz::Call(
            "xj_emit",
            {
                Oz::Ident("batch"),
                Oz::Ident("right_store"),
                Oz::Ident("right_batch_count"),
                Oz::Ident("right_matched"),
                Oz::Ident("pairs"),
                Oz::Ident("arena"),
                Oz::Bool(types, emitsPairs),
                Oz::Bool(types, type == EJoinType::LeftSemi),
                Oz::Bool(types, keepsUnmatchedLeft),
                Oz::Bool(types, keepsUnmatchedRight),
            })));

    auto slot = [&](bool used, const char* name, std::vector<NQumir::NAst::TTypePtr> params) -> TExprPtr {
        if (used) {
            return Oz::Unary("fnptr"_op, Oz::Ident(name));
        }
        return Oz::NullPtr(types, types.MakePointer(types.MakeFunction(std::move(params), boolType)));
    };
    std::vector<TExprPtr> program;
    program.push_back(std::move(emitLeft).Build());
    auto entries = GenStageEntriesAst(types, "cross_join", {
        slot(true, "cross_join_emit_left", {}),
        // Only an inner join may stream the right input: it pads no unmatched rows.
        slot(type == EJoinType::Inner, "xj_emit_right",
            {rowSetRefType, rowSetPtrType, i64Type, u8PtrType, pairBufferRefType, ptrI8Type}),
        slot(keepsUnmatchedRight, "xj_emit_unmatched_right",
            {rowSetPtrType, i64Type, u8PtrType, pairBufferRefType}),
        slot(true, "jt_materialize", {}),
    });
    program.insert(program.end(), std::make_move_iterator(entries.begin()), std::make_move_iterator(entries.end()));
    return program;
}

NQumir::NAst::TExprPtr GenKeyHashBatchAst(
    NQumir::NAst::TTypeFactory& types,
    const TAggregateKeyDescriptor& key,
    const std::string& funcName,
    NQumir::NAst::TTypePtr columnType,
    NQumir::NAst::TTypePtr rowSetType,
    NQumir::NAst::TTypePtr stringViewType)
{
    NQumir::TLocation loc{};

    auto i64Type = types.MakeInteger();
    auto u8Type = types.MakeInteger(TIntegerType::U8);
    auto u64Type = types.MakeInteger(TIntegerType::U64);
    auto boolType = types.Make<TBoolType>();
    auto ptrU8Type = types.MakePointer(u8Type);
    auto ptrU64Type = types.MakePointer(u64Type);
    auto ptrI64Type = types.MakePointer(i64Type);
    auto ptrLookupKeyType = types.MakePointer(key.LookupType);

    auto ident = [&](const std::string& name) -> TExprPtr {
        return NQumir::MakeIntrusive<TIdentExpr>(loc, name);
    };
    auto number = [&](int64_t value, TTypePtr type) -> TExprPtr {
        auto result = NQumir::MakeIntrusive<TNumberExpr>(loc, value, types);
        result->Type = std::move(type);
        return result;
    };
    auto numI64 = [&](int64_t value) {
        return number(value, i64Type);
    };
    auto binary = [&](const char* op, TExprPtr left, TExprPtr right) -> TExprPtr {
        return NQumir::MakeIntrusive<TBinaryExpr>(loc, TOperator(op), std::move(left), std::move(right));
    };
    auto cast = [&](TExprPtr expr, TTypePtr type) -> TExprPtr {
        return NQumir::MakeIntrusive<TCastExpr>(loc, std::move(expr), std::move(type));
    };
    auto call = [&](const std::string& name, std::vector<TExprPtr> args) -> TExprPtr {
        return NQumir::MakeIntrusive<TCallExpr>(loc, ident(name), std::move(args));
    };
    auto assign = [&](const std::string& name, TExprPtr value) -> TExprPtr {
        return NQumir::MakeIntrusive<TAssignExpr>(loc, name, std::move(value));
    };
    auto var = [&](const std::string& name, TTypePtr type) -> TExprPtr {
        return NQumir::MakeIntrusive<TVarStmt>(loc, name, std::move(type));
    };
    auto block = [&](std::vector<TExprPtr> stmts) -> TExprPtr {
        return NQumir::MakeIntrusive<TBlockExpr>(loc, std::move(stmts));
    };
    auto field = [&](const std::string& object, const std::string& name) -> TExprPtr {
        return NQumir::MakeIntrusive<TFieldAccessExpr>(loc, ident(object), name);
    };

    auto rowSetRefType = types.MakeReference(AsNamed(types, "TRowSet", rowSetType));
    std::vector<TParam> params{
        NQumir::MakeIntrusive<TVarStmt>(loc, "batch", rowSetRefType),
        NQumir::MakeIntrusive<TVarStmt>(loc, "hashes", ptrU64Type),
        NQumir::MakeIntrusive<TVarStmt>(loc, "key_columns", ptrI64Type),
        NQumir::MakeIntrusive<TVarStmt>(loc, "key_type_witness", ptrLookupKeyType),
    };

    auto ptrColumnType = ColumnPointerType(types, columnType, rowSetType);
    auto columnValueType = PointerPointeeOr(types, ptrColumnType, columnType);
    auto columnAt = [&](size_t fieldIndex) -> TExprPtr {
        return NQumir::MakeIntrusive<TIndexExpr>(
            loc,
            ident("cols"),
            NQumir::MakeIntrusive<TIndexExpr>(
                loc,
                ident("key_columns"),
                numI64(static_cast<int64_t>(fieldIndex))));
    };

    std::vector<TExprPtr> body;
    body.push_back(var("n", i64Type));
    body.push_back(assign("n", field("batch", "RowCount")));
    body.push_back(var("selection", ptrU8Type));
    body.push_back(assign("selection", field("batch", "Selection")));
    body.push_back(var("cols", ptrColumnType));
    body.push_back(assign("cols", field("batch", "Columns")));
    for (size_t fieldIndex = 0; fieldIndex < key.Fields.size(); ++fieldIndex) {
        const std::string name = "key_column_" + std::to_string(fieldIndex);
        body.push_back(var(name, columnValueType));
        body.push_back(assign(name, columnAt(fieldIndex)));
    }
    body.push_back(var("selection_is_null", boolType));
    body.push_back(
        assign("selection_is_null", binary("==", cast(ident("selection"), i64Type), numI64(0))));
    body.push_back(var("i", i64Type));
    body.push_back(assign("i", numI64(0)));

    auto keyRead = GenKeyReadAst(types, key, "i", "hash_key_value_", stringViewType);

    std::vector<TExprPtr> process;
    process.insert(
        process.end(),
        std::make_move_iterator(keyRead.Setup.begin()),
        std::make_move_iterator(keyRead.Setup.end()));
    process.push_back(
        NQumir::MakeIntrusive<TArrayAssignExpr>(
            loc,
            "hashes",
            std::vector<TExprPtr>{ident("i")},
            cast(call("rh_hash", {std::move(keyRead.Value)}), u64Type)));

    // A rejected row gets no hash: its slot keeps what the caller left there.
    auto selected = binary(
        "||",
        ident("selection_is_null"),
        binary(
            "!=",
            NQumir::MakeIntrusive<TIndexExpr>(loc, ident("selection"), ident("i")),
            number(0, u8Type)));
    auto loop = block({
        NQumir::MakeIntrusive<TIfExpr>(loc, std::move(selected), block(std::move(process)), nullptr),
        assign("i", binary("+", ident("i"), numI64(1))),
    });
    body.push_back(
        NQumir::MakeIntrusive<TWhileStmtExpr>(
            loc,
            binary("<", ident("i"), ident("n")),
            std::move(loop)));
    body.push_back(NQumir::MakeIntrusive<TReturnExpr>(loc, number(1, boolType)));

    auto function = NQumir::MakeIntrusive<TFunDecl>(
        loc,
        funcName,
        std::vector<TGenericParam>{},
        std::move(params),
        NQumir::MakeIntrusive<TBlockExpr>(loc, std::move(body)),
        boolType);
    function->Type = types.MakeFunction(
        std::vector<TTypePtr>{rowSetRefType, ptrU64Type, ptrI64Type, ptrLookupKeyType},
        boolType);
    function->Cacheable = true;
    return function;
}

NQumir::NAst::TExprPtr GenJoinHashBatchAst(
    NQumir::NAst::TTypeFactory& types,
    const TJoinKeyDescriptor& key,
    const std::string& funcName,
    NQumir::NAst::TTypePtr columnType,
    NQumir::NAst::TTypePtr rowSetType,
    NQumir::NAst::TTypePtr stringViewType)
{
    return GenKeyHashBatchAst(
        types, JoinKeyAggregateShim(key),
        funcName,
        columnType,
        rowSetType,
        stringViewType);
}

NQumir::NAst::TExprPtr GenKeyHashEntrypointAst(
    NQumir::NAst::TTypeFactory& types,
    const TAggregateKeyDescriptor& key,
    const std::string& funcName,
    const std::string& batchFuncName,
    NQumir::NAst::TTypePtr rowSetType)
{
    NQumir::TLocation loc{};
    auto i64Type = types.MakeInteger();
    auto u64Type = types.MakeInteger(TIntegerType::U64);
    auto boolType = types.Make<TBoolType>();
    auto ptrU64Type = types.MakePointer(u64Type);
    auto ptrI64Type = types.MakePointer(i64Type);
    auto ptrLookupKeyType = types.MakePointer(key.LookupType);
    auto rowSetRefType = types.MakeReference(AsNamed(types, "TRowSet", rowSetType));

    std::vector<TParam> params{
        NQumir::MakeIntrusive<TVarStmt>(loc, "batch", rowSetRefType),
        NQumir::MakeIntrusive<TVarStmt>(loc, "hashes", ptrU64Type),
        NQumir::MakeIntrusive<TVarStmt>(loc, "key_columns", ptrI64Type),
    };
    auto zero = NQumir::MakeIntrusive<TNumberExpr>(loc, int64_t{0}, types);
    zero->Type = i64Type;
    auto witness = NQumir::MakeIntrusive<TCastExpr>(loc, std::move(zero), ptrLookupKeyType);
    auto call = NQumir::MakeIntrusive<TCallExpr>(
        loc,
        NQumir::MakeIntrusive<TIdentExpr>(loc, batchFuncName),
        std::vector<TExprPtr>{
            NQumir::MakeIntrusive<TIdentExpr>(loc, "batch"),
            NQumir::MakeIntrusive<TIdentExpr>(loc, "hashes"),
            NQumir::MakeIntrusive<TIdentExpr>(loc, "key_columns"),
            std::move(witness),
        });
    auto body = NQumir::MakeIntrusive<TBlockExpr>(
        loc,
        std::vector<TExprPtr>{
            NQumir::MakeIntrusive<TReturnExpr>(loc, std::move(call)),
        });
    auto function = NQumir::MakeIntrusive<TFunDecl>(
        loc,
        funcName,
        std::vector<TGenericParam>{},
        std::move(params),
        std::move(body),
        boolType);
    function->Type = types.MakeFunction(
        std::vector<TTypePtr>{rowSetRefType, ptrU64Type, ptrI64Type},
        boolType);
    return function;
}

NQumir::NAst::TExprPtr GenJoinHashEntrypointAst(
    NQumir::NAst::TTypeFactory& types,
    const TJoinKeyDescriptor& key,
    const std::string& funcName,
    NQumir::NAst::TTypePtr rowSetType)
{
    return GenKeyHashEntrypointAst(
        types, JoinKeyAggregateShim(key),
        funcName,
        "jt_hash_batch",
        std::move(rowSetType));
}

NQumir::NAst::TExprPtr GenJoinKeyRangeAst(
    NQumir::NAst::TTypeFactory& types,
    const TJoinKeyDescriptor& key,
    const std::string& funcName,
    NQumir::NAst::TTypePtr columnType,
    NQumir::NAst::TTypePtr rowSetType)
{
    namespace Oz = NKernel::NOz;
    auto ptrI64Type = types.MakePointer(types.MakeInteger());
    auto ptrColumnType = ColumnPointerType(types, columnType, rowSetType);
    Oz::TFunBuilder builder(funcName);
    builder
        .Param("batch", types.MakeReference(AsNamed(types, "TRowSet", rowSetType)))
        .Param("key_columns", ptrI64Type)
        .Param("ranges", ptrI64Type)
        .Return(types.Make<TBoolType>())
        .Var("cols", ptrColumnType)
        .Assign("cols", Oz::Field("batch", "Columns"));
    for (size_t k = 0; k < key.Fields.size(); ++k) {
        const auto& field = key.Fields[k];
        auto index = Oz::Int(types, static_cast<int64_t>(k));
        auto integer = MaybeIntegerType(field.Type);
        // A range holds i64, so a wider or u64 key stays unbounded.
        if (!integer || integer.Cast()->BitWidth() > 64
            || integer.Cast()->Width == TIntegerType::U64)
        {
            builder.Stmt(Oz::Call("jt_unbounded_key_range", {Oz::Ident("ranges"), std::move(index)}));
            continue;
        }
        const auto column = "key_column_" + std::to_string(k);
        builder
            .Var(column, PointerPointeeOr(types, ptrColumnType, columnType))
            .Assign(column, Oz::Index("cols", Oz::Index("key_columns", Oz::Int(types, static_cast<int64_t>(k)))))
            .Stmt(Oz::Call("jt_widen_key_range", {
                Oz::Ident(column),
                Oz::Field("batch", "Selection"),
                Oz::Field("batch", "RowCount"),
                Oz::Ident("ranges"),
                std::move(index),
                Oz::Bool(types, field.NullsEqual),
                Oz::NullPtr(types, types.MakePointer(integer.Cast())),
            }));
    }
    builder.Stmt(Oz::Return(Oz::Bool(types, true)));
    return std::move(builder).Build();
}

namespace {

// One output column of the generated materializer: which side it reads,
// the source column index on that side, and its logical type.
struct TJoinOutputColumn {
    enum class EKind {
        Fixed,
        Bool,
        BinInt,
        String,
    };

    bool IsLeft = true;
    int32_t SrcColIdx = 0;
    NQumir::NAst::TTypePtr Type = nullptr;
    NQumir::NAst::TTypePtr StorageType = nullptr;
    EKind Kind = EKind::Fixed;
    int64_t FixedWidth = 0;
};

std::vector<TJoinOutputColumn> BuildJoinOutputColumns(
    NQumir::NAst::TTypeFactory& types,
    const TStructType& leftType,
    const TStructType& rightType,
    EJoinOutputColumns output)
{
    auto classify = [&types](const TTypePtr& type, TJoinOutputColumn& col) {
        if (IsDecimal128Type(type)) {
            col.Kind = TJoinOutputColumn::EKind::BinInt;
            return;
        }
        auto inner = PhysicalValueType(types, type);
        if (MaybeIntegerType(inner) || TMaybeType<TFloatType>(inner)) {
            col.StorageType = inner;
            col.FixedWidth = FixedValueWidth(type);
        } else if (TMaybeType<TBoolType>(inner)) {
            col.Kind = TJoinOutputColumn::EKind::Bool;
        } else if (TMaybeType<TStringType>(inner)) {
            col.Kind = TJoinOutputColumn::EKind::String;
        } else {
            throw NQumir::TError(
                "GenJoinMaterializeAst: cannot materialize column of type " +
                SqlTypeName(type));
        }
    };

    std::vector<TJoinOutputColumn> columns;
    for (int32_t i = 0; i < static_cast<int32_t>(leftType.Fields.size()); ++i) {
        TJoinOutputColumn col{.IsLeft = true, .SrcColIdx = i, .Type = leftType.Fields[i].second};
        classify(col.Type, col);
        columns.push_back(std::move(col));
    }
    if (output == EJoinOutputColumns::LeftRight) {
        for (int32_t i = 0; i < static_cast<int32_t>(rightType.Fields.size()); ++i) {
            TJoinOutputColumn col{
                .IsLeft = false,
                .SrcColIdx = i,
                .Type = rightType.Fields[i].second,
            };
            classify(col.Type, col);
            columns.push_back(std::move(col));
        }
    }
    return columns;
}

} // namespace

NQumir::NAst::TExprPtr GenJoinMaterializeAst(
    NQumir::NAst::TTypeFactory& types,
    const NQumir::NAst::TStructType& leftType,
    const NQumir::NAst::TStructType& rightType,
    EJoinOutputColumns output,
    NQumir::NAst::TTypePtr columnType,
    NQumir::NAst::TTypePtr rowSetType,
    NQumir::NAst::TTypePtr pairBufferType,
    NQumir::NAst::TTypePtr stringViewType)
{
    namespace Oz = NKernel::NOz;

    (void)stringViewType;

    const auto columns = BuildJoinOutputColumns(types, leftType, rightType, output);
    const int64_t columnCount = static_cast<int64_t>(columns.size());
    int64_t ownedPtrCount = 0; // Buffers after the columns.
    for (const auto& column : columns) {
        ownedPtrCount += column.Kind == TJoinOutputColumn::EKind::String
            ? 3
            : 2;
    }

    auto i64Type = types.MakeInteger(TIntegerType::I64);
    auto ptrColumnType = ColumnPointerType(types, columnType, rowSetType);
    auto rowSetRefType = types.MakeReference(AsNamed(types, "TRowSet", rowSetType));
    auto rowSetPtrType = types.MakePointer(AsNamed(types, "TRowSet", rowSetType));
    auto pairBufferRefType =
        types.MakeReference(AsNamed(types, "PairBuffer", pairBufferType));

    auto number = [&](int64_t value) -> TExprPtr {
        return Oz::TypedInt(types, value, i64Type);
    };
    auto outputColumn = [&](size_t index) -> TExprPtr {
        return Oz::Index("columns", number(static_cast<int64_t>(index)));
    };
    auto workerArgs = [&](const TJoinOutputColumn& column, size_t index) {
        const bool isLeft = column.IsLeft;
        return std::vector<TExprPtr>{
            Oz::Ident("pairs"),
            Oz::Ident(isLeft ? "left_store" : "right_store"),
            Oz::Ident(isLeft ? "stream_left" : "stream_right"),
            Oz::Ident("start"),
            Oz::Ident("n"),
            number(isLeft ? 0 : 1),
            number(column.SrcColIdx),
            outputColumn(index),
            Oz::Ident("out"),
        };
    };

    Oz::TFunBuilder builder("jt_materialize");
    builder.Param("pairs", pairBufferRefType)
        .Param("left_store", rowSetPtrType)
        .Param("right_store", rowSetPtrType)
        .Param("stream_left", rowSetRefType)
        .Param("stream_right", rowSetRefType)
        .Param("start", i64Type)
        .Param("limit", i64Type)
        .Param("out", rowSetRefType)
        .Return(i64Type)
        .Var("n", i64Type)
        .Assign("n", Oz::Sub(Oz::Field("pairs", "Count"), Oz::Ident("start")))
        .Stmt(
            Oz::If(
                Oz::Bin(TOperator("<"), Oz::Ident("limit"), Oz::Ident("n")),
                Oz::Block({Oz::Assign("n", Oz::Ident("limit"))})))
        .Stmt(
            Oz::If(
                Oz::Bin(TOperator("<="), Oz::Ident("n"), number(0)),
                Oz::Block({Oz::Return(number(0))})))
        .Var("columns", ptrColumnType)
        .Assign(
            "columns",
            Oz::Call(
                "qdb_rowset_begin",
                {
                    Oz::Ident("out"),
                    number(columnCount),
                    Oz::Ident("n"),
                    number(ownedPtrCount),
                    number(0),
                }));

    int64_t ownerIndex = 1;
    for (size_t index = 0; index < columns.size(); ++index) {
        const auto& column = columns[index];
        auto args = workerArgs(column, index);
        switch (column.Kind) {
        case TJoinOutputColumn::EKind::Fixed:
            args.push_back(number(ownerIndex++));
            args.push_back(number(ownerIndex++));
            args.push_back(number(column.FixedWidth));
            args.push_back(Oz::Cast(number(0), types.MakePointer(column.StorageType)));
            builder.Stmt(Oz::Call("jt_materialize_fixed_column", std::move(args)));
            break;
        case TJoinOutputColumn::EKind::Bool:
            args.push_back(number(ownerIndex++));
            args.push_back(number(ownerIndex++));
            builder.Stmt(Oz::Call("jt_materialize_bool_column", std::move(args)));
            break;
        case TJoinOutputColumn::EKind::BinInt:
            args.push_back(number(ownerIndex++));
            args.push_back(number(ownerIndex++));
            builder.Stmt(Oz::Call("jt_materialize_binint_column", std::move(args)));
            break;
        case TJoinOutputColumn::EKind::String:
            args.push_back(number(ownerIndex++));
            args.push_back(number(ownerIndex++));
            args.push_back(number(ownerIndex++));
            builder.Stmt(Oz::Call("jt_materialize_string_column", std::move(args)));
            break;
        }
    }

    builder.Stmt(Oz::Return(Oz::Ident("n")));
    return std::move(builder).Build();
}

// ---------------------------------------------------------------------------
// Row join table (kernel/join/join_rows.oz)
// ---------------------------------------------------------------------------

namespace Oz = NOz;

namespace {

// Byte size and alignment of one payload column in a build row.
void ClassifyRowJoinColumn(
    NQumir::NAst::TTypeFactory& types,
    const TTypePtr& type,
    TRowJoinColumn& col,
    int64_t& size,
    int64_t& alignment)
{
    if (IsDecimal128Type(type)) {
        col.Kind = TRowJoinColumn::EKind::BinInt;
        size = 16;
        alignment = 16;
        return;
    }
    auto inner = PhysicalValueType(types, type);
    if (MaybeIntegerType(inner) || TMaybeType<TFloatType>(inner)) {
        col.Kind = TRowJoinColumn::EKind::Fixed;
        col.StorageType = inner;
        col.FixedWidth = FixedValueWidth(type);
        size = col.FixedWidth;
        alignment = col.FixedWidth;
    } else if (TMaybeType<TBoolType>(inner)) {
        col.Kind = TRowJoinColumn::EKind::Bool;
        size = 1;
        alignment = 1;
    } else if (TMaybeType<TStringType>(inner)) {
        col.Kind = TRowJoinColumn::EKind::String;
        size = 16;
        alignment = 8;
    } else {
        throw NQumir::TError(
            "BuildRowJoinLayout: cannot store column of type " +
            SqlTypeName(type));
    }
}

int64_t AlignUpI64(int64_t value, int64_t alignment) {
    return (value + alignment - 1) / alignment * alignment;
}

// Batch prologue shared by append and probe: n, selection, cols, the key
// columns (cols[key_columns[k]]) and, when present, the precomputed hashes.
void GenBatchPrologue(
    NQumir::NAst::TTypeFactory& types,
    Oz::TFunBuilder& builder,
    const TJoinKeyDescriptor& key,
    const TRowJoinGenTypes& joinTypes,
    bool hasPrecomputedHash)
{
    auto i64Type = types.MakeInteger(TIntegerType::I64);
    auto u8Type = types.MakeInteger(TIntegerType::U8);
    auto u64Type = types.MakeInteger(TIntegerType::U64);
    auto boolType = types.Make<TBoolType>();
    auto ptrColumnType = ColumnPointerType(types, joinTypes.Column, joinTypes.RowSet);
    auto columnValueType = PointerPointeeOr(types, ptrColumnType, joinTypes.Column);
    builder.Var("n", i64Type)
        .Assign("n", Oz::Field("batch", "RowCount"))
        .Var("selection", types.MakePointer(u8Type))
        .Assign("selection", Oz::Field("batch", "Selection"))
        .Var("cols", ptrColumnType)
        .Assign("cols", Oz::Field("batch", "Columns"))
        .Var("selection_is_null", boolType)
        .Assign(
            "selection_is_null",
            Oz::Bin(
                TOperator("=="),
                Oz::Cast(Oz::Ident("selection"), i64Type),
                Oz::TypedInt(types, 0, i64Type)));
    for (size_t fieldIndex = 0; fieldIndex < key.Fields.size(); ++fieldIndex) {
        const std::string name = "key_column_" + std::to_string(fieldIndex);
        builder.Var(name, columnValueType)
            .Assign(
                name,
                Oz::Index(
                    "cols",
                    Oz::Index(
                        "key_columns",
                        Oz::TypedInt(types, static_cast<int64_t>(fieldIndex), i64Type))));
    }
    if (hasPrecomputedHash) {
        builder.Var("hash_ptr", types.MakePointer(u64Type))
            .Assign("hash_ptr", Oz::Field("batch", "Hash"));
    }
}

// hash_value = hash_ptr ? hash_ptr[row] : rh_hash(key_value), as u64.
std::vector<TExprPtr>
GenHashValue(NQumir::NAst::TTypeFactory& types, const std::string& rowVar, const std::string& keyVar, bool hasPrecomputedHash) {
    auto i64Type = types.MakeInteger(TIntegerType::I64);
    auto u64Type = types.MakeInteger(TIntegerType::U64);
    std::vector<TExprPtr> stmts;
    stmts.push_back(Oz::Var("hash_value", u64Type));
    auto computed = Oz::Cast(Oz::Call("rh_hash", {Oz::Ident(keyVar)}), u64Type);
    if (hasPrecomputedHash) {
        // The shuffle leaves Hash null on its multi-batch gather path.
        stmts.push_back(
            Oz::If(
                Oz::Bin(
                    TOperator("!="),
                    Oz::Cast(Oz::Ident("hash_ptr"), i64Type),
                    Oz::TypedInt(types, 0, i64Type)),
                Oz::Block({Oz::Assign("hash_value", Oz::Index("hash_ptr", Oz::Ident(rowVar)))}),
                Oz::Block({Oz::Assign("hash_value", std::move(computed))})));
    } else {
        stmts.push_back(Oz::Assign("hash_value", std::move(computed)));
    }
    return stmts;
}

TExprPtr RowSelected(NQumir::NAst::TTypeFactory& types, const std::string& rowVar) {
    auto u8Type = types.MakeInteger(TIntegerType::U8);
    return Oz::Bin(
        TOperator("||"),
        Oz::Ident("selection_is_null"),
        Oz::Bin(
            TOperator("!="),
            Oz::Index("selection", Oz::Ident(rowVar)),
            Oz::TypedInt(types, 0, u8Type)));
}

// (cast (+ (cast row i64) offset) <ptr T>)
TExprPtr RowFieldPointer(NQumir::NAst::TTypeFactory& types, const std::string& rowVar, int64_t offset, const TTypePtr& pointeeType) {
    auto i64Type = types.MakeInteger(TIntegerType::I64);
    return Oz::Cast(
        Oz::Add(Oz::Cast(Oz::Ident(rowVar), i64Type), Oz::TypedInt(types, offset, i64Type)),
        types.MakePointer(pointeeType));
}

TTypePtr RefType(NQumir::NAst::TTypeFactory& types, const char* name, const TTypePtr& type) {
    return types.MakeReference(AsNamed(types, name, type));
}

} // namespace

TRowJoinLayout BuildRowJoinLayout(
    NQumir::NAst::TTypeFactory& types,
    const TStructType& payloadType,
    const TJoinKeyDescriptor& key,
    bool buildIsLeft,
    bool marked)
{
    TRowJoinLayout layout;
    // A key with strings has a distinct stored type, whose strings the row owns.
    layout.HasString = key.HasDistinctLookupType();
    bool hasBinInt = false;
    int64_t cursor = 0;
    std::vector<std::pair<int64_t, int64_t>> sizes;
    for (int32_t i = 0; i < static_cast<int32_t>(payloadType.Fields.size()); ++i) {
        TRowJoinColumn col{.SrcColIdx = i};
        int64_t size = 0;
        int64_t alignment = 1;
        ClassifyRowJoinColumn(types, payloadType.Fields[i].second, col, size, alignment);
        hasBinInt = hasBinInt || col.Kind == TRowJoinColumn::EKind::BinInt;
        layout.HasString = layout.HasString || col.Kind == TRowJoinColumn::EKind::String;
        for (int32_t k = 0; k < std::ssize(key.Fields); ++k) {
            const auto& field = key.Fields[k];
            if (col.Kind == TRowJoinColumn::EKind::String
                && (buildIsLeft ? field.LeftColumnIndex : field.RightColumnIndex) == i)
            {
                col.KeyField = k;
                break;
            }
        }
        layout.Columns.push_back(std::move(col));
        sizes.emplace_back(size, alignment);
    }
    const bool keyHasBinInt = std::ranges::any_of(key.Fields, [](const auto& field) {
        return IsBinIntStorageType(field.Type);
    });
    const int64_t rowAlignment = (hasBinInt || keyHasBinInt)
        ? 16
        : 8;
    // The hash/next word, then the key struct at the row alignment.
    layout.KeyOffset = AlignUpI64(8, rowAlignment);
    cursor = layout.KeyOffset + static_cast<int64_t>(key.Size);
    for (size_t i = 0; i < layout.Columns.size(); ++i) {
        if (IsNullableType(payloadType.Fields[i].second)) {
            layout.Columns[i].ValidOffset = cursor++;
        }
    }
    if (marked) {
        layout.MarkOffset = cursor++;
    }
    for (size_t i = 0; i < layout.Columns.size(); ++i) {
        cursor = AlignUpI64(cursor, sizes[i].second);
        layout.Columns[i].Offset = cursor;
        cursor += sizes[i].first;
    }
    layout.RowBytes = AlignUpI64(cursor, rowAlignment);
    return layout;
}

NQumir::NAst::TExprPtr GenRowJoinAppendAst(
    NQumir::NAst::TTypeFactory& types,
    const TJoinKeyDescriptor& key,
    const TRowJoinLayout& layout,
    const std::string& funcName,
    const TRowJoinGenTypes& joinTypes,
    bool hasPrecomputedHash,
    bool nullKeys)
{
    auto i64Type = types.MakeInteger(TIntegerType::I64);
    auto u8Type = types.MakeInteger(TIntegerType::U8);
    auto u64Type = types.MakeInteger(TIntegerType::U64);
    auto boolType = types.Make<TBoolType>();
    auto number = [&](int64_t value) {
        return Oz::TypedInt(types, value, i64Type);
    };

    auto ptrU8Type = types.MakePointer(u8Type);
    Oz::TFunBuilder builder(funcName);
    builder.Param("arena", RefType(types, "RowArena", joinTypes.Arena))
        .Param("batch", RefType(types, "TRowSet", joinTypes.RowSet))
        .Param("key_columns", types.MakePointer(i64Type))
        .Param("owned_blocks", types.MakeReference(types.MakePointer(ptrU8Type)))
        .Param("owned_count", types.MakeReference(i64Type))
        .Param("owned_capacity", types.MakeReference(i64Type))
        .Return(boolType);
    GenBatchPrologue(types, builder, key, joinTypes, hasPrecomputedHash);

    auto keyRead = GenKeyReadAst(types, key, "i", "key_value_", joinTypes.StringView);
    std::vector<TExprPtr> store = std::move(keyRead.Setup);
    store.push_back(Oz::Var("key_value", key.LookupType));
    store.push_back(Oz::Assign("key_value", std::move(keyRead.Value)));

    // A row that no table indexes needs no hash.
    std::vector<TExprPtr> valid;
    if (nullKeys) {
        valid.push_back(Oz::Var("hash_value", u64Type));
        valid.push_back(Oz::Assign("hash_value", Oz::TypedInt(types, 0, u64Type)));
    } else {
        valid = GenHashValue(types, "i", "key_value", hasPrecomputedHash);
    }
    auto isNull = [&](const char* pointer) {
        return Oz::Bin(TOperator("=="), Oz::Cast(Oz::Ident(pointer), i64Type), number(0));
    };
    auto stringName = [](const TRowJoinColumn& col) {
        return "string_" + std::to_string(col.SrcColIdx);
    };
    valid.push_back(Oz::Var("row", ptrU8Type));
    valid.push_back(Oz::Assign("row", Oz::Call("ra_new_row", {Oz::Ident("arena")})));
    valid.push_back(Oz::If(isNull("row"), Oz::Block({Oz::Return(Oz::Bool(types, false))})));
    valid.push_back(Oz::Var("words", types.MakePointer(u64Type)));
    valid.push_back(
        Oz::Assign("words", Oz::Cast(Oz::Ident("row"), types.MakePointer(u64Type))));
    valid.push_back(Oz::ArrayAssign("words", number(0), Oz::Ident("hash_value")));
    valid.push_back(Oz::Var("key_slot", types.MakePointer(key.StoredType)));
    valid.push_back(
        Oz::Assign("key_slot", RowFieldPointer(types, "row", layout.KeyOffset, key.StoredType)));
    if (!layout.HasString) {
        // Without strings the stored key is the lookup key.
        valid.push_back(Oz::ArrayAssign("key_slot", number(0), Oz::Ident("key_value")));
    } else {
        // One owned slice per row: the key's strings, then those of the payload
        // columns that do not share them.
        valid.push_back(Oz::Var("key_bytes", i64Type));
        valid.push_back(Oz::Assign("key_bytes", Oz::Call("key_owned_bytes", {Oz::Ident("key_value")})));
        auto ownedBytes = Oz::Ident("key_bytes");
        for (const auto& col : layout.Columns) {
            if (col.Kind != TRowJoinColumn::EKind::String || col.KeyField >= 0) {
                continue;
            }
            valid.push_back(Oz::Var(stringName(col), joinTypes.StringView));
            valid.push_back(Oz::Assign(stringName(col),
                Oz::Call("jr_string_at", {Oz::Index("cols", number(col.SrcColIdx)), Oz::Ident("i")})));
            ownedBytes = Oz::Add(std::move(ownedBytes), Oz::Field(stringName(col), "Size"));
        }
        valid.push_back(Oz::Var("owned_bytes", i64Type));
        valid.push_back(Oz::Assign("owned_bytes", std::move(ownedBytes)));
        valid.push_back(Oz::Var("owned", ptrU8Type));
        valid.push_back(Oz::Assign("owned", Oz::NullPtr(types, ptrU8Type)));
        valid.push_back(Oz::If(
            Oz::Bin(TOperator(">"), Oz::Ident("owned_bytes"), number(0)),
            Oz::Block({
                Oz::Assign("owned", Oz::Call("owned_arena_alloc", {
                    Oz::Ident("owned_blocks"),
                    Oz::Ident("owned_count"),
                    Oz::Ident("owned_capacity"),
                    Oz::Ident("owned_bytes"),
                })),
                Oz::If(isNull("owned"), Oz::Block({Oz::Return(Oz::Bool(types, false))})),
            })));
        valid.push_back(Oz::Var("stored_key", key.StoredType));
        valid.push_back(Oz::Assign("stored_key",
            Oz::Call("key_clone_owned", {Oz::Ident("key_value"), Oz::Ident("owned")})));
        valid.push_back(Oz::ArrayAssign("key_slot", number(0), Oz::Ident("stored_key")));
        valid.push_back(Oz::Var("owned_at", i64Type));
        valid.push_back(Oz::Assign("owned_at",
            Oz::Add(Oz::Cast(Oz::Ident("owned"), i64Type), Oz::Ident("key_bytes"))));
    }
    if (layout.MarkOffset >= 0) {
        valid.push_back(
            Oz::ArrayAssign("row", number(layout.MarkOffset), Oz::TypedInt(types, 0, u8Type)));
    }
    for (const auto& col : layout.Columns) {
        std::vector<TExprPtr> args = {
            Oz::Ident("row"),
            number(col.Offset),
            number(col.ValidOffset),
            Oz::Index("cols", number(col.SrcColIdx)),
            Oz::Ident("i"),
        };
        switch (col.Kind) {
        case TRowJoinColumn::EKind::Fixed:
            args.push_back(Oz::Cast(number(0), types.MakePointer(col.StorageType)));
            valid.push_back(Oz::Call("jr_store_fixed", std::move(args)));
            break;
        case TRowJoinColumn::EKind::Bool:
            valid.push_back(Oz::Call("jr_store_bool", std::move(args)));
            break;
        case TRowJoinColumn::EKind::BinInt:
            valid.push_back(Oz::Call("jr_store_binint", std::move(args)));
            break;
        case TRowJoinColumn::EKind::String:
            if (col.KeyField >= 0) {
                auto keyString = Oz::Field("stored_key", "key_" + std::to_string(col.KeyField));
                args.push_back(Oz::Call("qdb_sv_from_ptr",
                    {Oz::Field(keyString, "Data"), Oz::Field(keyString, "Size")}));
            } else {
                args.push_back(Oz::Call("jr_own_string", {Oz::Ident(stringName(col)), Oz::Ident("owned_at")}));
            }
            valid.push_back(Oz::Call("jr_store_string", std::move(args)));
            break;
        }
    }
    auto keyValid = Oz::Call("jt_key_valid", {Oz::Ident("key_value")});
    store.push_back(
        Oz::If(
            nullKeys ? Oz::Unary(TOperator("!"), std::move(keyValid)) : std::move(keyValid),
            Oz::Block(std::move(valid))));

    builder.Var("i", i64Type)
        .Assign("i", number(0))
        .Stmt(
            Oz::While(
                Oz::Bin(TOperator("<"), Oz::Ident("i"), Oz::Ident("n")),
                Oz::Block({
                    Oz::If(RowSelected(types, "i"), Oz::Block(std::move(store))),
                    Oz::Assign("i", Oz::Add(Oz::Ident("i"), number(1))),
                })))
        .Stmt(Oz::Return(Oz::Bool(types, true)));
    return std::move(builder).Build();
}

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
    bool hasPrecomputedHash)
{
    auto i64Type = types.MakeInteger(TIntegerType::I64);
    auto u8Type = types.MakeInteger(TIntegerType::U8);
    auto u64Type = types.MakeInteger(TIntegerType::U64);
    auto boolType = types.Make<TBoolType>();
    auto ptrKeyType = types.MakePointer(key.LookupType);
    auto number = [&](int64_t value) {
        return Oz::TypedInt(types, value, i64Type);
    };

    Oz::TFunBuilder builder(funcName);
    builder.Param("table", RefType(types, "RowTable", joinTypes.Table))
        .Param("scratch", RefType(types, "RowScratch", joinTypes.Scratch))
        .Param("batch", RefType(types, "TRowSet", joinTypes.RowSet))
        .Param("key_columns", types.MakePointer(i64Type))
        .Param("pairs", RefType(types, "PairBuffer", joinTypes.PairBuffer))
        .Param("strings", types.MakePointer(types.MakeInteger(TIntegerType::I8)))
        .Return(boolType);
    GenBatchPrologue(types, builder, key, joinTypes, hasPrecomputedHash);
    builder
        .Stmt(
            Oz::If(
                Oz::Unary(
                    TOperator("!"),
                    Oz::Call(
                        "rt_scratch_reserve",
                        {
                            Oz::Ident("scratch"),
                            Oz::Ident("n"),
                            number(static_cast<int64_t>(key.Size)),
                        })),
                Oz::Block({Oz::Return(Oz::Bool(types, false))})))
        .Var("hashes", types.MakePointer(u64Type))
        .Assign("hashes", Oz::Field("scratch", "Hashes"))
        .Var("rows", types.MakePointer(i64Type))
        .Assign("rows", Oz::Field("scratch", "Rows"))
        .Var("keys", ptrKeyType)
        .Assign("keys", Oz::Cast(Oz::Field("scratch", "Keys"), ptrKeyType))
        .Var("cnt", i64Type)
        .Assign("cnt", number(0));

    // Pass 1, the only one that reads the batch: the key and hash of every
    // selected row with a valid key. The pointer and key passes are
    // rt_seek_all of the row table and jr_probe_candidates of join_rows.oz.
    auto keyRead = GenKeyReadAst(types, key, "i", "key_value_", joinTypes.StringView);
    std::vector<TExprPtr> collect = std::move(keyRead.Setup);
    collect.push_back(Oz::Var("key_value", key.LookupType));
    collect.push_back(Oz::Assign("key_value", std::move(keyRead.Value)));
    std::vector<TExprPtr> valid = GenHashValue(types, "i", "key_value", hasPrecomputedHash);
    valid.push_back(Oz::ArrayAssign("rows", Oz::Ident("cnt"), Oz::Ident("i")));
    valid.push_back(Oz::ArrayAssign("hashes", Oz::Ident("cnt"), Oz::Ident("hash_value")));
    valid.push_back(Oz::ArrayAssign("keys", Oz::Ident("cnt"), Oz::Ident("key_value")));
    valid.push_back(Oz::Assign("cnt", Oz::Add(Oz::Ident("cnt"), number(1))));
    TExprPtr nullKey;
    if (emitUnmatched) {
        // A NULL key matches nothing, so its row is emitted at once.
        auto padded = Oz::Call(
            "jr_push_pair",
            {
                Oz::Ident("pairs"),
                Oz::Ident("i"),
                Oz::NullPtr(types, types.MakePointer(u8Type)),
                Oz::Bool(types, probeIsLeft),
            });
        nullKey = Oz::Block({
            Oz::If(
                Oz::Unary(TOperator("!"), std::move(padded)),
                Oz::Block({Oz::Return(Oz::Bool(types, false))})),
        });
    }
    collect.push_back(
        Oz::If(
            Oz::Call("jt_key_valid", {Oz::Ident("key_value")}),
            Oz::Block(std::move(valid)),
            std::move(nullKey)));
    builder.Var("i", i64Type)
        .Assign("i", number(0))
        .Stmt(
            Oz::While(
                Oz::Bin(TOperator("<"), Oz::Ident("i"), Oz::Ident("n")),
                Oz::Block({
                    Oz::If(RowSelected(types, "i"), Oz::Block(std::move(collect))),
                    Oz::Assign("i", Oz::Add(Oz::Ident("i"), number(1))),
                })))
        .Stmt(Oz::Call("rt_seek_all", {Oz::Ident("table"), Oz::Ident("scratch"), Oz::Ident("cnt")}))
        .Stmt(
            Oz::Return(
                Oz::Call(
                    "jr_probe_candidates",
                    {
                        Oz::Ident("table"),
                        Oz::Ident("scratch"),
                        Oz::Ident("pairs"),
                        Oz::Ident("batch"),
                        Oz::Ident("cnt"),
                        number(layout.KeyOffset),
                        Oz::Bool(types, probeIsLeft),
                        Oz::Bool(types, emitUnmatched),
                        number(static_cast<int64_t>(onMatch)),
                        number(layout.MarkOffset),
                        Oz::Bool(types, hasResidual),
                        Oz::Ident("strings"),
                        Oz::Cast(number(0), types.MakePointer(key.StoredType)),
                        Oz::Cast(number(0), ptrKeyType),
                    })));
    return std::move(builder).Build();
}

std::vector<NQumir::NAst::TExprPtr> GenRowJoinStageAst(
    NQumir::NAst::TTypeFactory& types,
    const TJoinKeyDescriptor& key,
    const TRowJoinLayout& layout,
    const TRowJoinGenTypes& joinTypes,
    EJoinType type)
{
    auto i64Type = types.MakeInteger(TIntegerType::I64);
    auto boolType = types.Make<TBoolType>();
    auto arenaType = RefType(types, "RowArena", joinTypes.Arena);
    auto batchType = RefType(types, "TRowSet", joinTypes.RowSet);
    auto pairsType = RefType(types, "PairBuffer", joinTypes.PairBuffer);
    auto number = [&](int64_t value) {
        return Oz::TypedInt(types, value, i64Type);
    };
    auto fnptrTo = [](const char* name) {
        return Oz::Unary(TOperator("fnptr"), Oz::Ident(name));
    };
    auto nullSlot = [&](std::vector<TTypePtr> params) {
        return Oz::NullPtr(types, types.MakePointer(types.MakeFunction(std::move(params), boolType)));
    };
    // Rows per arena block: a few hundred KiB per block for typical rows.
    constexpr int64_t blockRows = 16384;

    std::vector<TExprPtr> program;
    Oz::TFunBuilder init("row_join_init");
    init.Param("arena", arenaType)
        .Return(types.Make<TVoidType>())
        .Stmt(Oz::Call("ra_init", {Oz::Ident("arena"), number(layout.RowBytes), number(blockRows)}));
    program.push_back(std::move(init).Build());
    Oz::TFunBuilder build("row_join_build");
    build.Param("table", RefType(types, "RowTable", joinTypes.Table))
        .Param("arena", arenaType)
        .Return(boolType)
        .Stmt(Oz::Return(Oz::Call(
            "jr_build_rows",
            {
                Oz::Ident("table"),
                Oz::Ident("arena"),
                number(layout.KeyOffset),
                Oz::Cast(number(0), types.MakePointer(key.StoredType)),
            })));
    program.push_back(std::move(build).Build());
    const bool marked = layout.MarkOffset >= 0;
    if (marked) {
        Oz::TFunBuilder emit("row_join_emit_by_mark");
        emit.Param("arena", arenaType)
            .Param("pairs", pairsType)
            .Return(boolType)
            .Stmt(Oz::Return(Oz::Call(
                "jr_emit_by_mark",
                {
                    Oz::Ident("arena"),
                    Oz::Ident("pairs"),
                    number(layout.MarkOffset),
                    Oz::Bool(types, type == EJoinType::LeftSemi),
                })));
        program.push_back(std::move(emit).Build());
    }

    // The slots of qdb_row_join_create, in its order.
    std::vector<TExprPtr> slots = {
        fnptrTo("row_join_init"),
        fnptrTo("jr_append_batch"),
        marked && type == EJoinType::LeftAnti
            ? fnptrTo("jr_append_null_keys")
            : nullSlot({
                arenaType,
                batchType,
                types.MakePointer(i64Type),
                types.MakeReference(types.MakePointer(types.MakePointer(types.MakeInteger(TIntegerType::U8)))),
                types.MakeReference(i64Type),
                types.MakeReference(i64Type),
            }),
        fnptrTo("row_join_build"),
        fnptrTo("jr_probe_batch"),
        marked
            ? fnptrTo("row_join_emit_by_mark")
            : nullSlot({arenaType, pairsType}),
        fnptrTo("jr_materialize"),
        fnptrTo("qdb_instrumentation_rows"),
    };
    for (auto& entry : GenStageEntriesAst(types, "row_join", std::move(slots))) {
        program.push_back(std::move(entry));
    }
    return program;
}

NQumir::NAst::TExprPtr GenRowJoinResidualAst(
    NQumir::NAst::TTypeFactory& types,
    NQumir::NAst::TExprPtr predicate,
    const TStructType& innerType,
    size_t leftFieldCount,
    bool buildIsLeft,
    const TRowJoinLayout& layout,
    const TRowJoinGenTypes& joinTypes)
{
    auto i64Type = types.MakeInteger(TIntegerType::I64);
    auto u8Type = types.MakeInteger(TIntegerType::U8);
    auto number = [&](int64_t value) {
        return Oz::TypedInt(types, value, i64Type);
    };
    auto byteSet = [&](int64_t offset) {
        return Oz::Bin(
            TOperator("!="), Oz::Index("row", number(offset)), Oz::TypedInt(types, 0, u8Type));
    };
    auto ptrColumnType = ColumnPointerType(types, joinTypes.Column, joinTypes.RowSet);
    auto columnValueType = PointerPointeeOr(types, ptrColumnType, joinTypes.Column);
    auto param = [&](const char* name, TTypePtr type) {
        return NQumir::MakeIntrusive<TVarStmt>(NQumir::TLocation{}, name, std::move(type));
    };
    std::vector<TParam> params = {
        param("row", types.MakePointer(u8Type)),
        param("batch", RefType(types, "TRowSet", joinTypes.RowSet)),
        param("probe_row", i64Type),
        param("__arena__", types.MakePointer(types.MakeInteger(TIntegerType::I8))),
    };
    std::vector<TExprPtr> prologue = {
        Oz::Var("probe_cols", ptrColumnType),
        Oz::Assign("probe_cols", Oz::Field("batch", "Columns")),
    };
    auto load = [&](int32_t idx, const TTypePtr& type, const std::string& binding) -> TColumnValueAst {
        const bool isLeft = static_cast<size_t>(idx) < leftFieldCount;
        const int32_t colIdx = isLeft
            ? idx
            : idx - static_cast<int32_t>(leftFieldCount);
        if (isLeft != buildIsLeft) {
            return BindColumnValueAst(types, "probe_cols", colIdx, "probe_row", binding, type,
                columnValueType, joinTypes.StringView);
        }
        // jr_store_* wrote the build value with a zero for NULL.
        const auto& col = layout.Columns[colIdx];
        TColumnValueAst value{
            .IsValid = col.ValidOffset < 0 ? Oz::Bool(types, true) : byteSet(col.ValidOffset),
            .ValueType = ColumnValueType(types, type, joinTypes.StringView),
        };
        if (col.Kind == TRowJoinColumn::EKind::Bool) {
            value.Value = byteSet(col.Offset);
            return value;
        }
        const auto slot = binding + "_slot";
        value.Setup = {
            Oz::Var(slot, types.MakePointer(value.ValueType)),
            Oz::Assign(slot, RowFieldPointer(types, "row", col.Offset, value.ValueType)),
        };
        value.Value = Oz::Index(slot, number(0));
        return value;
    };
    return GenPairPredicateAst(types, std::move(predicate), innerType, "jr_residual",
        std::move(params), std::move(prologue), load);
}

NQumir::NAst::TExprPtr GenRowJoinMaterializeAst(
    NQumir::NAst::TTypeFactory& types,
    const TStructType& leftType,
    const TStructType& rightType,
    bool buildIsLeft,
    EJoinOutputColumns output,
    const TRowJoinLayout& layout,
    const TRowJoinGenTypes& joinTypes)
{
    auto i64Type = types.MakeInteger(TIntegerType::I64);
    auto number = [&](int64_t value) {
        return Oz::TypedInt(types, value, i64Type);
    };
    auto ptrColumnType = ColumnPointerType(types, joinTypes.Column, joinTypes.RowSet);
    auto rowSetPtrType = types.MakePointer(AsNamed(types, "TRowSet", joinTypes.RowSet));

    const auto& probeType = buildIsLeft
        ? rightType
        : leftType;
    // A Left-only output reads the build rows when the left side is built, else
    // the stream; the rows of a right build side then serve the residual alone.
    const auto probeColumns = output == EJoinOutputColumns::Left && buildIsLeft
        ? std::vector<TJoinOutputColumn>{}
        : BuildJoinOutputColumns(types, probeType, probeType, EJoinOutputColumns::Left);
    const auto buildColumns = output == EJoinOutputColumns::Left && !buildIsLeft
        ? std::span<const TRowJoinColumn>{}
        : std::span<const TRowJoinColumn>{layout.Columns};
    const int64_t probePair = buildIsLeft
        ? 1
        : 0;
    const int64_t buildPair = buildIsLeft
        ? 0
        : 1;
    const int64_t columnCount = static_cast<int64_t>(leftType.Fields.size())
        + (output == EJoinOutputColumns::LeftRight
            ? static_cast<int64_t>(rightType.Fields.size())
            : 0);
    int64_t ownedPtrCount = 0; // Buffers after the columns.
    for (const auto& column : probeColumns) {
        ownedPtrCount += column.Kind == TJoinOutputColumn::EKind::String
            ? 3
            : 2;
    }
    for (const auto& column : buildColumns) {
        ownedPtrCount += column.Kind == TRowJoinColumn::EKind::String
            ? 3
            : 2;
    }

    Oz::TFunBuilder builder("jr_materialize");
    builder.Param("pairs", RefType(types, "PairBuffer", joinTypes.PairBuffer))
        .Param("stream", RefType(types, "TRowSet", joinTypes.RowSet))
        .Param("start", i64Type)
        .Param("limit", i64Type)
        .Param("out", RefType(types, "TRowSet", joinTypes.RowSet))
        .Return(i64Type)
        .Var("n", i64Type)
        .Assign("n", Oz::Sub(Oz::Field("pairs", "Count"), Oz::Ident("start")))
        .Stmt(
            Oz::If(
                Oz::Bin(TOperator("<"), Oz::Ident("limit"), Oz::Ident("n")),
                Oz::Block({Oz::Assign("n", Oz::Ident("limit"))})))
        .Stmt(
            Oz::If(
                Oz::Bin(TOperator("<="), Oz::Ident("n"), number(0)),
                Oz::Block({Oz::Return(number(0))})))
        .Var("columns", ptrColumnType)
        .Assign(
            "columns",
            Oz::Call(
                "qdb_rowset_begin",
                {Oz::Ident("out"), number(columnCount), Oz::Ident("n"), number(ownedPtrCount), number(0)}));

    int64_t ownerIndex = 1;
    auto emitProbeColumn = [&](const TJoinOutputColumn& column, int64_t outIndex) {
        std::vector<TExprPtr> args = {
            Oz::Ident("pairs"),
            Oz::NullPtr(types, rowSetPtrType),
            Oz::Ident("stream"),
            Oz::Ident("start"),
            Oz::Ident("n"),
            number(probePair),
            number(column.SrcColIdx),
            Oz::Index("columns", number(outIndex)),
            Oz::Ident("out"),
        };
        switch (column.Kind) {
        case TJoinOutputColumn::EKind::Fixed:
            args.push_back(number(ownerIndex++));
            args.push_back(number(ownerIndex++));
            args.push_back(number(column.FixedWidth));
            args.push_back(Oz::Cast(number(0), types.MakePointer(column.StorageType)));
            builder.Stmt(Oz::Call("jt_materialize_fixed_column", std::move(args)));
            break;
        case TJoinOutputColumn::EKind::Bool:
            args.push_back(number(ownerIndex++));
            args.push_back(number(ownerIndex++));
            builder.Stmt(Oz::Call("jt_materialize_bool_column", std::move(args)));
            break;
        case TJoinOutputColumn::EKind::BinInt:
            args.push_back(number(ownerIndex++));
            args.push_back(number(ownerIndex++));
            builder.Stmt(Oz::Call("jt_materialize_binint_column", std::move(args)));
            break;
        case TJoinOutputColumn::EKind::String:
            args.push_back(number(ownerIndex++));
            args.push_back(number(ownerIndex++));
            args.push_back(number(ownerIndex++));
            builder.Stmt(Oz::Call("jt_materialize_string_column", std::move(args)));
            break;
        }
    };
    auto emitBuildColumn = [&](const TRowJoinColumn& column, int64_t outIndex) {
        std::vector<TExprPtr> args = {
            Oz::Ident("pairs"),
            Oz::Ident("start"),
            Oz::Ident("n"),
            number(buildPair),
            number(column.Offset),
            number(column.ValidOffset),
            Oz::Index("columns", number(outIndex)),
            Oz::Ident("out"),
        };
        switch (column.Kind) {
        case TRowJoinColumn::EKind::Fixed:
            args.push_back(number(ownerIndex++));
            args.push_back(number(ownerIndex++));
            args.push_back(number(column.FixedWidth));
            args.push_back(Oz::Cast(number(0), types.MakePointer(column.StorageType)));
            builder.Stmt(Oz::Call("jr_gather_fixed_column", std::move(args)));
            break;
        case TRowJoinColumn::EKind::Bool:
            args.push_back(number(ownerIndex++));
            args.push_back(number(ownerIndex++));
            builder.Stmt(Oz::Call("jr_gather_bool_column", std::move(args)));
            break;
        case TRowJoinColumn::EKind::BinInt:
            args.push_back(number(ownerIndex++));
            args.push_back(number(ownerIndex++));
            builder.Stmt(Oz::Call("jr_gather_binint_column", std::move(args)));
            break;
        case TRowJoinColumn::EKind::String:
            args.push_back(number(ownerIndex++));
            args.push_back(number(ownerIndex++));
            args.push_back(number(ownerIndex++));
            builder.Stmt(Oz::Call("jr_gather_string_column", std::move(args)));
            break;
        }
    };

    // Output order is left columns then right columns, whichever side is built.
    int64_t outIndex = 0;
    if (buildIsLeft) {
        for (const auto& column : buildColumns) {
            emitBuildColumn(column, outIndex++);
        }
        for (const auto& column : probeColumns) {
            emitProbeColumn(column, outIndex++);
        }
    } else {
        for (const auto& column : probeColumns) {
            emitProbeColumn(column, outIndex++);
        }
        for (const auto& column : buildColumns) {
            emitBuildColumn(column, outIndex++);
        }
    }
    builder.Stmt(Oz::Return(Oz::Ident("n")));
    return std::move(builder).Build();
}
} // namespace NQdb::NKernel
