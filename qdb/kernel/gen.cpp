#include <qdb/kernel/gen.h>
#include <qdb/kernel/builder.h>
#include <qdb/kernel/common_subexpressions.h>
#include <qdb/kernel/column_value.h>
#include <qdb/io/io.h>
#include <qdb/plan/clone_expr.h>
#include <qdb/plan/passes/unbound_vars.h>
#include <qdb/modules/qumirdb.h>
#include <qdb/plan/types/date.h>
#include <qdb/plan/types/dict_string.h>
#include <qdb/plan/types/decimal.h>
#include <qdb/plan/types/nullable.h>
#include <qdb/plan/types/type_text.h>

#include <qumir/parser/ast.h>
#include <qumir/parser/operator.h>
#include <qumir/location.h>

#include <algorithm>
#include <array>
#include <functional>
#include <iterator>
#include <map>
#include <stdexcept>
#include <string_view>

namespace NQdb {
namespace NKernel {

namespace {

using NQumir::NRegistry::QumirDbNamedType;

NQumir::NAst::TTypePtr ColumnPointerType(
    NQumir::NAst::TTypeFactory& types,
    const NQumir::NAst::TTypePtr& columnType,
    const NQumir::NAst::TTypePtr& rowSetType)
{
    using namespace NQumir::NAst;
    auto rowSetStruct = TMaybeType<TStructType>(UnwrapNamedValueType(rowSetType));
    if (rowSetStruct) {
        for (const auto& [name, type] : rowSetStruct.Cast()->Fields) {
            if (name == "Columns") {
                return type;
            }
        }
    }
    return types.MakePointer(
        columnType ? columnType : QumirDbNamedType(types, "TColumn"));
}

NQumir::NAst::TTypePtr PointerPointeeOr(
    NQumir::NAst::TTypeFactory& types,
    const NQumir::NAst::TTypePtr& pointerType,
    const NQumir::NAst::TTypePtr& fallback)
{
    using namespace NQumir::NAst;
    if (auto pointer = TMaybeType<TPointerType>(pointerType)) {
        return pointer.Cast()->PointeeType;
    }
    return fallback ? fallback : QumirDbNamedType(types, "TColumn");
}

// A BinInt or a decimal stored in i128; a decimal stored in i64 is a plain i64.
bool IsBinIntValueType(const NQumir::NAst::TTypePtr& type) {
    return IsBinIntStorageType(type) || IsDecimal128Type(type);
}

NQumir::NAst::TTypePtr AggregateStorageType(
    NQumir::NAst::TTypeFactory& types,
    const NQumir::NAst::TTypePtr& type)
{
    if (auto decimal = DecimalSpecOf(type)) {
        return DecimalStorageType(types, *decimal);
    }
    return type;
}

NQumir::NAst::TTypePtr ColumnBufferElementType(
    NQumir::NAst::TTypeFactory& types,
    const NQumir::NAst::TTypePtr& valueType)
{
    using namespace NQumir::NAst;
    // Bitmap buffers are byte-addressed; scalar bool storage is not their layout.
    if (TMaybeType<TBoolType>(UnwrapNamedValueType(valueType))) {
        return types.MakeInteger(TIntegerType::U8);
    }
    return valueType;
}

int64_t AggStateByteWidth(const TAggReducerInfo& reducer) {
    return reducer.IsBinInt() ? 16 : 8;
}

bool HasStringReducer(const TAggReducerLayout& layout) {
    return std::ranges::any_of(
        layout.Reducers, [](const auto& reducer) { return reducer.IsString(); });
}

std::vector<NQumir::NAst::TExprPtr> StringCleanupCalls(
    NQumir::NAst::TTypeFactory& types,
    const TAggReducerLayout& layout)
{
    using namespace NQumir::NAst;
    auto i64Type = types.MakeInteger();
    std::vector<TExprPtr> result;
    for (const auto& reducer : layout.Reducers) {
        if (reducer.IsString()) {
            result.push_back(NOz::Call("agg_string_cleanup_at", {
                NOz::Ident("ht"), NOz::TypedInt(types, reducer.ValueBufIdx, i64Type),
                NOz::TypedInt(types, reducer.ExtraBufIdx, i64Type)}));
        }
    }
    return result;
}

// Binds every column reference of `expr` to the variable holding its value, in one pass:
// the names it introduces are not visited again. Callees and kernel parameters are not
// column references. String literals and comparisons stay as they are - the qumirdb module
// registers == / != overloads for (StringView, StringView) and (StringView, string).
void BindColumnRefs(
    NQumir::NAst::TTypeFactory& types,
    NQumir::NAst::TExprPtr& expr,
    const std::unordered_map<std::string, std::string>& values)
{
    using namespace NQumir::NAst;
    if (auto ident = TMaybeNode<TIdentExpr>(expr)) {
        if (auto it = values.find(ident.Cast()->Name);
            it != values.end() && !IsKernelParamIdent(*ident.Cast()))
        {
            expr = NQumir::MakeIntrusive<TIdentExpr>(expr->Location, it->second);
        }
        return;
    }
    // cast("lit", StringView) would call qdb_sv_from_ptr (strlen) on every row.
    if (auto cast = TMaybeNode<TCastExpr>(expr)) {
        auto literal = TMaybeNode<TStringLiteralExpr>(cast.Cast()->Operand);
        auto target = TMaybeType<TNamedType>(cast.Cast()->Type);
        if (literal && target && target.Cast()->Name == "StringView") {
            const auto loc = expr->Location;
            auto size = NQumir::MakeIntrusive<TNumberExpr>(
                loc, static_cast<int64_t>(literal.Cast()->Value.size()), types);
            size->Type = types.MakeInteger();
            auto data = NQumir::MakeIntrusive<TBitcastExpr>(loc, cast.Cast()->Operand,
                types.MakePointer(
                    types.MakeInteger(TIntegerType::U8)));
            expr = NQumir::MakeIntrusive<TCallExpr>(loc,
                NQumir::MakeIntrusive<TIdentExpr>(loc, "qdb_sv_from_ptr"),
                std::vector<TExprPtr>{std::move(data), std::move(size)});
            return;
        }
    }
    const TExpr* callee = nullptr;
    if (auto call = TMaybeNode<TCallExpr>(expr)) {
        callee = call.Cast()->Callee().Get();
    }
    for (auto& child : expr->MutableChildren()) {
        if (child.Get() != callee) {
            BindColumnRefs(types, child, values);
        }
    }
}

NQumir::NAst::TIntegerType::EKind UnsignedIntegerKind(
    NQumir::NAst::TIntegerType::EKind kind)
{
    using TIntegerType = NQumir::NAst::TIntegerType;
    switch (kind) {
        case TIntegerType::I8:
        case TIntegerType::U8:
            return TIntegerType::U8;
        case TIntegerType::I16:
        case TIntegerType::U16:
            return TIntegerType::U16;
        case TIntegerType::I32:
        case TIntegerType::U32:
            return TIntegerType::U32;
        case TIntegerType::I64:
        case TIntegerType::U64:
            return TIntegerType::U64;
        case TIntegerType::I128:
        case TIntegerType::U128:
            return TIntegerType::U128;
    }
    throw std::logic_error("unsupported integer kind");
}

NQumir::NAst::TExprPtr KeyValueExpr(
    const std::string& root,
    const std::vector<std::string>& path)
{
    using namespace NQumir::NAst;
    NQumir::TLocation loc{};
    TExprPtr result = NQumir::MakeIntrusive<TIdentExpr>(loc, root);
    for (const auto& field : path) {
        result = NQumir::MakeIntrusive<TFieldAccessExpr>(loc, std::move(result), field);
    }
    return result;
}

// Float key bits with +0/-0 and all NaNs collapsed; u32 for f32, u64 for f64.
NQumir::NAst::TExprPtr CanonicalFloatBits(
    NQumir::NAst::TTypeFactory& types,
    const NQumir::NAst::TTypePtr& floatType,
    const std::string& root,
    const std::vector<std::string>& path)
{
    using namespace NQumir::NAst;
    NQumir::TLocation loc{};
    const bool single = FixedValueWidth(floatType) == 4;
    auto bitsType = types.MakeInteger(
        single ? TIntegerType::U32 : TIntegerType::U64);
    const int64_t absMask = single ? 0x7fffffffLL : 0x7fffffffffffffffLL;
    const int64_t expMask = single ? 0x7f800000LL : 0x7ff0000000000000LL;
    const int64_t fracMask = single ? 0x007fffffLL : 0x000fffffffffffffLL;
    const int64_t quietNaN = single ? 0x7fc00000LL : 0x7ff8000000000000LL;
    auto number = [&](int64_t value) -> TExprPtr {
        auto result = NQumir::MakeIntrusive<TNumberExpr>(loc, value, types);
        result->Type = bitsType;
        return result;
    };
    auto binary = [&](const char* op, TExprPtr left, TExprPtr right) -> TExprPtr {
        return NQumir::MakeIntrusive<TBinaryExpr>(
            loc, TOperator(op), std::move(left), std::move(right));
    };
    auto bitcast = [&](TExprPtr e, TTypePtr type) -> TExprPtr {
        return NQumir::MakeIntrusive<TBitcastExpr>(loc,
            std::move(e),
            std::move(type));
    };
    auto masked = [&](int64_t mask) -> TExprPtr {
        return binary("&", bitcast(KeyValueExpr(root, path), bitsType), number(mask));
    };
    auto isZero = binary("==", masked(absMask), number(0));
    auto isNaN = binary("&&",
        binary("==", masked(expMask), number(expMask)),
        binary("!=", masked(fracMask), number(0)));
    return NQumir::MakeIntrusive<TIfExpr>(loc, std::move(isZero), number(0),
        NQumir::MakeIntrusive<TIfExpr>(loc, std::move(isNaN),
            number(quietNaN), bitcast(KeyValueExpr(root, path), bitsType)));
}

NQumir::NAst::TExprPtr HashKeyValue(
    NQumir::NAst::TTypeFactory& types,
    const NQumir::NAst::TTypePtr& originalType,
    const std::string& root,
    std::vector<std::string>& path,
    std::vector<NQumir::NAst::TExprPtr>& body,
    size_t& nextTemporary)
{
    using namespace NQumir::NAst;
    NQumir::TLocation loc{};
    auto named = TMaybeType<TNamedType>(originalType);
    if (named && (named.Cast()->Name == "StringView" ||
                  named.Cast()->Name == "OwnedString" ||
                  named.Cast()->Name == "DictKey" ||
                  named.Cast()->Name == "DictString")) {
        // qdb_dict_hash equals qdb_string_hash of the entry: a code meets its stored string.
        const char* hash = named.Cast()->Name == "DictString" ? "qdb_dict_hash" : "qdb_string_hash";
        return NQumir::MakeIntrusive<TCastExpr>(loc,
            NQumir::MakeIntrusive<TCallExpr>(loc,
                NQumir::MakeIntrusive<TIdentExpr>(loc, hash),
                std::vector<TExprPtr>{KeyValueExpr(root, path)}),
            types.MakeInteger(TIntegerType::U64));
    }
    auto u64Type = types.MakeInteger(TIntegerType::U64);
    auto ident = [&](const std::string& name) -> TExprPtr {
        return NQumir::MakeIntrusive<TIdentExpr>(loc, name);
    };
    auto number = [&](int64_t value) -> TExprPtr {
        auto result = NQumir::MakeIntrusive<TNumberExpr>(loc, value, types);
        result->Type = u64Type;
        return result;
    };
    auto binary = [&](const char* op, TExprPtr left, TExprPtr right) -> TExprPtr {
        return NQumir::MakeIntrusive<TBinaryExpr>(
            loc, TOperator(op), std::move(left), std::move(right));
    };
    auto assign = [&](const std::string& name, TExprPtr value) {
        body.push_back(NQumir::MakeIntrusive<TAssignExpr>(
            loc, name, std::move(value)));
    };
    auto mixU64 = [&](const std::string& name) {
        assign(name, binary("^", ident(name),
            binary(">>", ident(name), number(12))));
        assign(name, binary("^", ident(name),
            binary("<<", ident(name), number(25))));
        assign(name, binary("^", ident(name),
            binary(">>", ident(name), number(27))));
        assign(name, binary("*", ident(name), number(2685821657736338717LL)));
    };

    if (IsBinIntStorageType(originalType)) {
        const std::string loName = "key_hash_" + std::to_string(nextTemporary++);
        const std::string hiName = "key_hash_" + std::to_string(nextTemporary++);
        const std::string name = "key_hash_" + std::to_string(nextTemporary++);
        body.push_back(NQumir::MakeIntrusive<TVarStmt>(loc, loName, u64Type));
        body.push_back(NQumir::MakeIntrusive<TVarStmt>(loc, hiName, u64Type));
        body.push_back(NQumir::MakeIntrusive<TVarStmt>(loc, name, u64Type));
        auto i128Type = types.MakeInteger(TIntegerType::I128);
        auto raw = [&]() -> TExprPtr {
            return NQumir::MakeIntrusive<TFieldAccessExpr>(
                loc, KeyValueExpr(root, path), "V");
        };
        auto shift64 = NQumir::MakeIntrusive<TNumberExpr>(loc, int64_t{64}, types);
        shift64->Type = i128Type;
        assign(loName, NQumir::MakeIntrusive<TCastExpr>(loc, raw(), u64Type));
        assign(hiName, NQumir::MakeIntrusive<TCastExpr>(loc,
            NQumir::MakeIntrusive<TBinaryExpr>(loc, TOperator(">>"),
                raw(), std::move(shift64)),
            u64Type));
        mixU64(loName);
        mixU64(hiName);
        auto combined = binary("+", ident(hiName), number(-7046029254386353131LL));
        combined = binary("+", std::move(combined),
            binary("<<", ident(loName), number(6)));
        combined = binary("+", std::move(combined),
            binary(">>", ident(loName), number(2)));
        assign(name, binary("^", ident(loName), std::move(combined)));
        return ident(name);
    }

    const auto type = UnwrapNamedValueType(originalType);

    if (auto integer = MaybeIntegerType(type)) {
        const std::string name = "key_hash_" + std::to_string(nextTemporary++);
        body.push_back(NQumir::MakeIntrusive<TVarStmt>(loc, name, u64Type));
        auto unsignedType = types.MakeInteger(
            UnsignedIntegerKind(integer.Cast()->Width));
        auto bits = NQumir::MakeIntrusive<TCastExpr>(
            loc, KeyValueExpr(root, path), std::move(unsignedType));
        assign(name, NQumir::MakeIntrusive<TCastExpr>(loc, std::move(bits), u64Type));
        mixU64(name);
        return ident(name);
    }

    if (TMaybeType<TBoolType>(type)) {
        const std::string name = "key_hash_" + std::to_string(nextTemporary++);
        body.push_back(NQumir::MakeIntrusive<TVarStmt>(loc, name, u64Type));
        assign(name, NQumir::MakeIntrusive<TCastExpr>(loc,
            KeyValueExpr(root, path), u64Type));
        assign(name, binary("*", ident(name), number(2685821657736338717LL)));
        return ident(name);
    }

    if (TMaybeType<TFloatType>(type)) {
        const std::string name = "key_hash_" + std::to_string(nextTemporary++);
        body.push_back(NQumir::MakeIntrusive<TVarStmt>(loc, name, u64Type));
        TExprPtr bits = CanonicalFloatBits(types, type, root, path);
        if (FixedValueWidth(type) == 4) {
            bits = NQumir::MakeIntrusive<TCastExpr>(loc, std::move(bits), u64Type);
        }
        assign(name, std::move(bits));
        mixU64(name);
        return ident(name);
    }

    if (auto structure = TMaybeType<TStructType>(type)) {
        const std::string name = "key_hash_" + std::to_string(nextTemporary++);
        body.push_back(NQumir::MakeIntrusive<TVarStmt>(loc, name, u64Type));
        assign(name, number(0));
        for (const auto& [fieldName, fieldType] : structure.Cast()->Fields) {
            path.push_back(fieldName);
            auto fieldHash = HashKeyValue(
                types, fieldType, root, path, body, nextTemporary);
            path.pop_back();
            const std::string validityName = fieldName.starts_with("key_")
                ? "valid_" + fieldName.substr(std::string("key_").size())
                : std::string{};
            const bool hasValidity = !validityName.empty() && std::ranges::any_of(
                structure.Cast()->Fields,
                [&](const auto& field) { return field.first == validityName; });
            if (hasValidity) {
                auto validPath = path;
                validPath.push_back(validityName);
                fieldHash = NQumir::MakeIntrusive<TIfExpr>(loc,
                    KeyValueExpr(root, validPath), std::move(fieldHash), number(0));
            }
            // boost-style ordered combine over already mixed field hashes.
            auto combined = binary("+", std::move(fieldHash), number(-7046029254386353131LL));
            combined = binary("+", std::move(combined),
                binary("<<", ident(name), number(6)));
            combined = binary("+", std::move(combined),
                binary(">>", ident(name), number(2)));
            assign(name, binary("^", ident(name), std::move(combined)));
        }
        return ident(name);
    }

    throw std::logic_error(
        "GenKeyOperationFunDecls: unsupported key leaf type " +
        SqlTypeName(originalType));
}

NQumir::NAst::TExprPtr EqualKeyValue(
    NQumir::NAst::TTypeFactory& types,
    const NQumir::NAst::TTypePtr& leftType,
    const NQumir::NAst::TTypePtr& rightType,
    std::vector<std::string>& path)
{
    using namespace NQumir::NAst;
    NQumir::TLocation loc{};
    auto leftNamed = TMaybeType<TNamedType>(leftType);
    auto rightNamed = TMaybeType<TNamedType>(rightType);
    const bool leftString = leftNamed &&
        (leftNamed.Cast()->Name == "StringView" ||
         leftNamed.Cast()->Name == "OwnedString");
    const bool rightString = rightNamed &&
        (rightNamed.Cast()->Name == "StringView" ||
         rightNamed.Cast()->Name == "OwnedString");
    auto binary = [&](const char* op, TExprPtr left, TExprPtr right) -> TExprPtr {
        return NQumir::MakeIntrusive<TBinaryExpr>(
            loc, TOperator(op), std::move(left), std::move(right));
    };
    const bool leftCode = IsDictStringValueType(leftType);
    const bool rightCode = IsDictStringValueType(rightType);
    // A stored key of an interned column compares by its code (qdb_dict_eq overloads).
    if ((leftCode || IsDictKeyType(leftType)) && (rightCode || IsDictKeyType(rightType))) {
        const bool swap = leftCode && !rightCode;
        return NQumir::MakeIntrusive<TCallExpr>(loc,
            NQumir::MakeIntrusive<TIdentExpr>(loc, "qdb_dict_eq"),
            std::vector<TExprPtr>{
                KeyValueExpr(swap ? "right" : "left", path), KeyValueExpr(swap ? "left" : "right", path)});
    }
    if (leftString || rightString || leftCode || rightCode) {
        if (!(leftString || leftCode) || !(rightString || rightCode)) {
            throw std::logic_error(
                "GenKeyOperationFunDecls: mismatched string key leaves");
        }
        // A code compares with a string through the view of its entry.
        auto side = [&](const char* root, bool code) -> TExprPtr {
            auto value = KeyValueExpr(root, path);
            return code
                ? NQumir::MakeIntrusive<TCallExpr>(loc,
                    NQumir::MakeIntrusive<TIdentExpr>(loc, "qdb_dict_view"),
                    std::vector<TExprPtr>{std::move(value)})
                : value;
        };
        return NQumir::MakeIntrusive<TCallExpr>(loc,
            NQumir::MakeIntrusive<TIdentExpr>(loc, "qdb_string_equal"),
            std::vector<TExprPtr>{side("left", leftCode), side("right", rightCode)});
    }
    if (IsBinIntStorageType(leftType) || IsBinIntStorageType(rightType)) {
        if (!IsBinIntStorageType(leftType) || !IsBinIntStorageType(rightType)) {
            throw std::logic_error(
                "GenKeyOperationFunDecls: mismatched BinInt key leaves");
        }
        return binary("==", KeyValueExpr("left", path), KeyValueExpr("right", path));
    }
    const auto left = UnwrapNamedValueType(leftType);
    const auto right = UnwrapNamedValueType(rightType);
    if (MaybeIntegerType(left) && MaybeIntegerType(right)) {
        return binary("==", KeyValueExpr("left", path), KeyValueExpr("right", path));
    }
    if (TMaybeType<TBoolType>(left) && TMaybeType<TBoolType>(right)) {
        return binary("==", KeyValueExpr("left", path), KeyValueExpr("right", path));
    }
    if (TMaybeType<TFloatType>(left) && TMaybeType<TFloatType>(right)) {
        if (FixedValueWidth(left) != FixedValueWidth(right)) {
            throw std::logic_error(
                "GenKeyOperationFunDecls: mismatched float key widths");
        }
        return binary("==",
            CanonicalFloatBits(types, left, "left", path),
            CanonicalFloatBits(types, right, "right", path));
    }
    if (auto leftStruct = TMaybeType<TStructType>(left)) {
        auto rightStruct = TMaybeType<TStructType>(right);
        if (!rightStruct) {
            throw std::logic_error(
                "GenKeyOperationFunDecls: mismatched struct key leaves");
        }
        TExprPtr result;
        for (const auto& [fieldName, fieldType] : leftStruct.Cast()->Fields) {
            auto rightField = std::find_if(
                rightStruct.Cast()->Fields.begin(), rightStruct.Cast()->Fields.end(),
                [&](const auto& field) { return field.first == fieldName; });
            if (rightField == rightStruct.Cast()->Fields.end()) {
                throw std::logic_error(
                    "GenKeyOperationFunDecls: mismatched struct key fields");
            }
            path.push_back(fieldName);
            auto fieldEqual = EqualKeyValue(types, fieldType, rightField->second, path);
            path.pop_back();
            const std::string validityName = fieldName.starts_with("key_")
                ? "valid_" + fieldName.substr(std::string("key_").size())
                : std::string{};
            const bool hasValidity = !validityName.empty() && std::ranges::any_of(
                leftStruct.Cast()->Fields,
                [&](const auto& field) { return field.first == validityName; });
            if (hasValidity) {
                auto validPath = path;
                validPath.push_back(validityName);
                fieldEqual = binary("||",
                    NQumir::MakeIntrusive<TUnaryExpr>(loc, TOperator("!"),
                        KeyValueExpr("left", validPath)),
                    std::move(fieldEqual));
            }
            result = result
                ? binary("&&", std::move(result), std::move(fieldEqual))
                : std::move(fieldEqual);
        }
        // The empty key of an aggregate without keys equals itself.
        if (!result) {
            return NOz::Bool(types, true);
        }
        return result;
    }
    throw std::logic_error(
        "GenKeyOperationFunDecls: unsupported equality leaf type " +
        SqlTypeName(leftType));
}

bool IsStringHandleType(const NQumir::NAst::TTypePtr& type) {
    auto named = NQumir::NAst::TMaybeType<NQumir::NAst::TNamedType>(type);
    return named && (named.Cast()->Name == "StringView" ||
                     named.Cast()->Name == "OwnedString" ||
                     named.Cast()->Name == "DictKey");
}

NQumir::NAst::TTypePtr FindStringViewType(
    const NQumir::NAst::TTypePtr& originalType)
{
    using namespace NQumir::NAst;
    if (auto named = TMaybeType<TNamedType>(originalType)) {
        if (named.Cast()->Name == "StringView") {
            return named.Cast()->UnderlyingType();
        }
    }
    auto type = UnwrapNamedValueType(originalType);
    if (auto structure = TMaybeType<TStructType>(type)) {
        for (const auto& [_, fieldType] : structure.Cast()->Fields) {
            if (auto result = FindStringViewType(fieldType)) {
                return result;
            }
        }
    }
    return nullptr;
}

bool ContainsLogicalString(const NQumir::NAst::TTypePtr& originalType) {
    using namespace NQumir::NAst;
    auto type = UnwrapNamedValueType(originalType);
    if (TMaybeType<TStringType>(type)) {
        return true;
    }
    if (auto structure = TMaybeType<TStructType>(type)) {
        return std::any_of(structure.Cast()->Fields.begin(),
            structure.Cast()->Fields.end(), [](const auto& field) {
                return ContainsLogicalString(field.second);
            });
    }
    return false;
}

NQumir::NAst::TExprPtr KeyOwnedBytesExpr(
    NQumir::NAst::TTypeFactory& types,
    const NQumir::NAst::TTypePtr& originalType,
    const std::string& root,
    std::vector<std::string>& path)
{
    using namespace NQumir::NAst;
    NQumir::TLocation loc{};
    auto i64Type = types.MakeInteger(TIntegerType::I64);
    auto zero = [&]() -> TExprPtr {
        auto value = NQumir::MakeIntrusive<TNumberExpr>(loc, int64_t{0}, types);
        value->Type = i64Type;
        return value;
    };
    if (IsStringHandleType(originalType)) {
        return NQumir::MakeIntrusive<TFieldAccessExpr>(
            loc, KeyValueExpr(root, path), "Size");
    }
    if (IsDictStringValueType(originalType)) {
        return NQumir::MakeIntrusive<TFieldAccessExpr>(loc,
            NQumir::MakeIntrusive<TCallExpr>(loc,
                NQumir::MakeIntrusive<TIdentExpr>(loc, "qdb_dict_view"),
                std::vector<TExprPtr>{KeyValueExpr(root, path)}),
            "Size");
    }
    if (IsBinIntStorageType(originalType)) {
        return zero();
    }
    auto type = UnwrapNamedValueType(originalType);
    if (MaybeIntegerType(type) || TMaybeType<TFloatType>(type) ||
        TMaybeType<TBoolType>(type)) {
        return zero();
    }
    if (auto structure = TMaybeType<TStructType>(type)) {
        TExprPtr result = zero();
        for (const auto& [fieldName, fieldType] : structure.Cast()->Fields) {
            path.push_back(fieldName);
            auto fieldBytes = KeyOwnedBytesExpr(types, fieldType, root, path);
            path.pop_back();
            const std::string validityName = fieldName.starts_with("key_")
                ? "valid_" + fieldName.substr(std::string("key_").size())
                : std::string{};
            const bool hasValidity = !validityName.empty() && std::ranges::any_of(
                structure.Cast()->Fields,
                [&](const auto& field) { return field.first == validityName; });
            if (hasValidity) {
                auto validPath = path;
                validPath.push_back(validityName);
                fieldBytes = NQumir::MakeIntrusive<TIfExpr>(loc,
                    KeyValueExpr(root, validPath), std::move(fieldBytes), zero());
            }
            result = NQumir::MakeIntrusive<TBinaryExpr>(loc, TOperator("+"),
                std::move(result), std::move(fieldBytes));
        }
        return result;
    }
    throw std::logic_error(
        "GenKeyOwnershipFunDecls: unsupported key leaf type " +
        SqlTypeName(originalType));
}

NQumir::NAst::TExprPtr CloneKeyValue(
    NQumir::NAst::TTypeFactory& types,
    const NQumir::NAst::TTypePtr& lookupType,
    const NQumir::NAst::TTypePtr& storedType,
    const std::string& root,
    std::vector<std::string>& path,
    std::vector<NQumir::NAst::TExprPtr>& body,
    size_t& nextTemporary,
    const std::vector<std::string>& validPath = {})
{
    using namespace NQumir::NAst;
    NQumir::TLocation loc{};
    auto i64Type = types.MakeInteger(TIntegerType::I64);
    auto u8Type = types.MakeInteger(TIntegerType::U8);
    auto ptrU8Type = types.MakePointer(u8Type);
    auto ident = [&](const std::string& name) -> TExprPtr {
        return NQumir::MakeIntrusive<TIdentExpr>(loc, name);
    };
    // A code is copied as the string of its entry. A NULL row has code 0, whose entry
    // may be any string: it copies nothing, as KeyOwnedBytesExpr counts nothing for it.
    const bool code = IsDictStringValueType(lookupType);
    std::string viewName;
    // A DictKey keeps the code of its string in the query's TStringCodes, -1 for NULL.
    std::string codeName;
    if (IsDictKeyType(storedType)) {
        codeName = "owned_code_" + std::to_string(nextTemporary++);
        body.push_back(NQumir::MakeIntrusive<TVarStmt>(loc, codeName, i64Type));
        auto none = NQumir::MakeIntrusive<TNumberExpr>(loc, int64_t{-1}, types);
        none->Type = i64Type;
        body.push_back(NQumir::MakeIntrusive<TAssignExpr>(loc, codeName,
            IsDictKeyType(lookupType)
                ? TExprPtr(NQumir::MakeIntrusive<TFieldAccessExpr>(loc, KeyValueExpr(root, path), "Code"))
                : TExprPtr(std::move(none))));
    }
    if (code && IsStringHandleType(storedType)) {
        viewName = "owned_view_" + std::to_string(nextTemporary++);
        auto view = NQumir::MakeIntrusive<TCallExpr>(loc, ident("qdb_dict_view"),
            std::vector<TExprPtr>{KeyValueExpr(root, path)});
        body.push_back(NQumir::MakeIntrusive<TVarStmt>(loc, viewName,
            NQumir::NRegistry::QumirDbNamedType(types, "StringView")));
        std::vector<TExprPtr> taken;
        taken.push_back(NQumir::MakeIntrusive<TAssignExpr>(loc, viewName, std::move(view)));
        if (!codeName.empty()) {
            taken.push_back(NQumir::MakeIntrusive<TAssignExpr>(loc, codeName,
                NQumir::MakeIntrusive<TCallExpr>(loc, ident("qdb_dict_code"),
                    std::vector<TExprPtr>{KeyValueExpr(root, path)})));
        }
        if (validPath.empty()) {
            for (auto& stmt : taken) {
                body.push_back(std::move(stmt));
            }
        } else {
            auto zero = NQumir::MakeIntrusive<TNumberExpr>(loc, int64_t{0}, types);
            zero->Type = i64Type;
            body.push_back(NQumir::MakeIntrusive<TAssignExpr>(loc, viewName,
                NQumir::MakeIntrusive<TCallExpr>(loc, ident("qdb_sv_from_ptr"),
                    std::vector<TExprPtr>{
                        NQumir::MakeIntrusive<TCastExpr>(loc, zero, ptrU8Type), zero})));
            body.push_back(NQumir::MakeIntrusive<TIfExpr>(loc, KeyValueExpr(root, validPath),
                NQumir::MakeIntrusive<TBlockExpr>(loc, std::move(taken)), nullptr));
        }
    }
    auto field = [&](const std::string& name) -> TExprPtr {
        return NQumir::MakeIntrusive<TFieldAccessExpr>(
            loc, viewName.empty() ? KeyValueExpr(root, path) : ident(viewName), name);
    };

    if ((IsStringHandleType(lookupType) || code) && IsStringHandleType(storedType)) {
        const std::string dataName =
            "owned_data_" + std::to_string(nextTemporary++);
        const std::string valueName =
            "owned_value_" + std::to_string(nextTemporary++);
        const std::string copyName =
            "owned_copy_" + std::to_string(nextTemporary++);
        body.push_back(NQumir::MakeIntrusive<TVarStmt>(loc, dataName, ptrU8Type));
        auto address = NQumir::MakeIntrusive<TBinaryExpr>(loc, TOperator("+"),
            NQumir::MakeIntrusive<TCastExpr>(loc, ident("owned_buffer"), i64Type),
            ident("owned_offset"));
        body.push_back(NQumir::MakeIntrusive<TAssignExpr>(loc, dataName,
            NQumir::MakeIntrusive<TCastExpr>(loc, std::move(address), ptrU8Type)));
        body.push_back(NQumir::MakeIntrusive<TVarStmt>(loc, copyName, i64Type));
        body.push_back(NQumir::MakeIntrusive<TAssignExpr>(loc, copyName,
            NQumir::MakeIntrusive<TCallExpr>(loc,
                ident("qdb_string_copy_bytes"),
                std::vector<TExprPtr>{
                    ident(dataName), field("Data"), field("Size")})));
        body.push_back(NQumir::MakeIntrusive<TVarStmt>(loc, valueName, storedType));
        std::vector<TExprPtr> fields{ident(dataName), field("Size")};
        if (!codeName.empty()) {
            fields.push_back(ident(codeName));
        }
        body.push_back(NQumir::MakeIntrusive<TAssignExpr>(loc, valueName,
            NQumir::MakeIntrusive<TStructConstructExpr>(loc, storedType, std::move(fields))));
        body.push_back(NQumir::MakeIntrusive<TAssignExpr>(loc, "owned_offset",
            NQumir::MakeIntrusive<TBinaryExpr>(loc, TOperator("+"),
                ident("owned_offset"), field("Size"))));
        return ident(valueName);
    }

    auto lookup = UnwrapNamedValueType(lookupType);
    auto stored = UnwrapNamedValueType(storedType);
    if (IsBinIntStorageType(lookupType) && IsBinIntStorageType(storedType)) {
        return KeyValueExpr(root, path);
    }
    if ((MaybeIntegerType(lookup) && MaybeIntegerType(stored)) ||
        (TMaybeType<TFloatType>(lookup) && TMaybeType<TFloatType>(stored)) ||
        (TMaybeType<TBoolType>(lookup) && TMaybeType<TBoolType>(stored))) {
        return KeyValueExpr(root, path);
    }
    if (auto storedStruct = TMaybeType<TStructType>(stored)) {
        auto lookupStruct = TMaybeType<TStructType>(lookup);
        if (!lookupStruct) {
            throw std::logic_error(
                "GenKeyOwnershipFunDecls: mismatched struct key types");
        }
        std::vector<TExprPtr> fields;
        fields.reserve(storedStruct.Cast()->Fields.size());
        for (const auto& [fieldName, fieldType] : storedStruct.Cast()->Fields) {
            auto lookupField = std::find_if(
                lookupStruct.Cast()->Fields.begin(), lookupStruct.Cast()->Fields.end(),
                [&](const auto& item) { return item.first == fieldName; });
            if (lookupField == lookupStruct.Cast()->Fields.end()) {
                throw std::logic_error(
                    "GenKeyOwnershipFunDecls: mismatched struct key fields");
            }
            const std::string validityName = fieldName.starts_with("key_")
                ? "valid_" + fieldName.substr(std::string("key_").size())
                : std::string{};
            const bool hasValidity = !validityName.empty() && std::ranges::any_of(
                lookupStruct.Cast()->Fields,
                [&](const auto& field) { return field.first == validityName; });
            auto validPath = path;
            if (hasValidity) {
                validPath.push_back(validityName);
            } else {
                validPath.clear();
            }
            path.push_back(fieldName);
            fields.push_back(CloneKeyValue(types, lookupField->second, fieldType,
                root, path, body, nextTemporary, validPath));
            path.pop_back();
        }
        return NQumir::MakeIntrusive<TStructConstructExpr>(
            loc, storedType, std::move(fields));
    }
    throw std::logic_error(
        "GenKeyOwnershipFunDecls: unsupported clone type " +
        SqlTypeName(lookupType));
}

// A user column name never becomes an oz identifier: it could meet a local of the
// kernel (n, i, cols). Input column `idx` binds as __c<idx>, its value as __c<idx>_value.
std::string ColumnBindingName(int32_t idx)
{
    return "__c" + std::to_string(idx);
}

std::string ColumnValueName(int32_t idx)
{
    return ColumnBindingName(idx) + "_value";
}

} // namespace

NQumir::NAst::TExprPtr KernelParamIdent(
    NQumir::NAst::TTypeFactory& types, const std::string& name, NQumir::TLocation loc)
{
    auto ptrI8Type = types.MakePointer(types.MakeInteger(NQumir::NAst::TIntegerType::I8));
    auto ident = NQumir::MakeIntrusive<NQumir::NAst::TIdentExpr>(loc, name);
    ident->Type = name == "__regexes__" ? types.MakePointer(ptrI8Type) : ptrI8Type;
    return ident;
}

// A kernel parameter is a raw pointer and an SQL value never is, so a column reference stays
// one even when annotation has typed it. Create parameters only through KernelParamIdent.
bool IsKernelParamIdent(const NQumir::NAst::TIdentExpr& ident)
{
    return NQumir::NAst::TMaybeType<NQumir::NAst::TPointerType>(ident.Type);
}

NQumir::NAst::TExprPtr ZeroValueExpr(
    NQumir::NAst::TTypeFactory& types,
    const NQumir::NAst::TTypePtr& originalType)
{
    using namespace NQumir::NAst;
    NQumir::TLocation loc{};
    auto i64Type = types.MakeInteger(TIntegerType::I64);
    auto u64Type = types.MakeInteger(TIntegerType::U64);
    auto zero = NQumir::MakeIntrusive<TNumberExpr>(loc, int64_t{0}, types);
    zero->Type = i64Type;
    if (IsBinIntStorageType(originalType)) {
        auto zeroI128 = NQumir::MakeIntrusive<TNumberExpr>(loc, int64_t{0}, types);
        zeroI128->Type = types.MakeInteger(TIntegerType::I128);
        return NQumir::MakeIntrusive<TStructConstructExpr>(loc, originalType,
            std::vector<TExprPtr>{std::move(zeroI128)},
            std::vector<std::string>{"V"});
    }
    auto type = UnwrapNamedValueType(originalType);
    if (MaybeIntegerType(type)) {
        auto value = NQumir::MakeIntrusive<TNumberExpr>(loc, int64_t{0}, types);
        value->Type = originalType;
        return value;
    }
    if (TMaybeType<TFloatType>(type) || TMaybeType<TBoolType>(type) ||
        TMaybeType<TPointerType>(type)) {
        return NQumir::MakeIntrusive<TCastExpr>(loc, std::move(zero), originalType);
    }
    if (auto structure = TMaybeType<TStructType>(type)) {
        std::vector<TExprPtr> fields;
        fields.reserve(structure.Cast()->Fields.size());
        for (const auto& [_, fieldType] : structure.Cast()->Fields) {
            fields.push_back(ZeroValueExpr(types, fieldType));
        }
        return NQumir::MakeIntrusive<TStructConstructExpr>(
            loc, originalType, std::move(fields));
    }
    throw std::logic_error(
        "ZeroValueExpr: unsupported type " +
        SqlTypeName(originalType));
}

std::vector<NQumir::NAst::TExprPtr> GenKeyOperationFunDecls(
    NQumir::NAst::TTypeFactory& types,
    const TAggregateKeyDescriptor& key)
{
    using namespace NQumir::NAst;
    NQumir::TLocation loc{};

    auto i64Type = types.MakeInteger(TIntegerType::I64);
    auto boolType = types.Make<TBoolType>();

    auto makeHash = [&](const TTypePtr& type) -> TExprPtr {
        std::vector<TExprPtr> body;
        size_t nextTemporary = 0;
        std::vector<std::string> path;
        auto value = HashKeyValue(types, type, "key", path, body, nextTemporary);
        body.push_back(NQumir::MakeIntrusive<TReturnExpr>(loc,
            NQumir::MakeIntrusive<TCastExpr>(loc, std::move(value), i64Type)));
        std::vector<TParam> params = {
            NQumir::MakeIntrusive<TVarStmt>(loc, "key", type),
        };
        auto function = NQumir::MakeIntrusive<TFunDecl>(loc, "rh_hash", std::vector<TGenericParam>{}, std::move(params),
            NQumir::MakeIntrusive<TBlockExpr>(loc, std::move(body)), i64Type);
        function->Type = types.MakeFunction(
            std::vector<TTypePtr>{type}, i64Type);
        function->Cacheable = true;
        return function;
    };
    auto makeEqual = [&](const TTypePtr& leftType,
                         const TTypePtr& rightType) -> TExprPtr {
        std::vector<TParam> params = {
            NQumir::MakeIntrusive<TVarStmt>(loc, "left", leftType),
            NQumir::MakeIntrusive<TVarStmt>(loc, "right", rightType),
        };
        std::vector<std::string> path;
        std::vector<TExprPtr> body = {
            NQumir::MakeIntrusive<TReturnExpr>(
                loc, EqualKeyValue(types, leftType, rightType, path)),
        };
        auto function = NQumir::MakeIntrusive<TFunDecl>(loc, "rh_key_equal",
            std::vector<TGenericParam>{}, std::move(params), NQumir::MakeIntrusive<TBlockExpr>(loc, std::move(body)),
            boolType);
        function->Type = types.MakeFunction(
            std::vector<TTypePtr>{leftType, rightType}, boolType);
        function->Cacheable = true;
        return function;
    };

    std::vector<TExprPtr> result;
    result.push_back(makeHash(key.LookupType));
    if (key.HasDistinctLookupType()) {
        result.push_back(makeHash(key.StoredType));
        result.push_back(makeEqual(key.StoredType, key.LookupType));
    }
    result.push_back(makeEqual(key.StoredType, key.StoredType));
    return result;
}

std::vector<NQumir::NAst::TExprPtr> GenKeyOwnershipFunDecls(
    NQumir::NAst::TTypeFactory& types,
    const TAggregateKeyDescriptor& key)
{
    using namespace NQumir::NAst;
    NQumir::TLocation loc{};
    auto i64Type = types.MakeInteger(TIntegerType::I64);
    auto u8Type = types.MakeInteger(TIntegerType::U8);
    auto ptrU8Type = types.MakePointer(u8Type);

    std::vector<std::string> path;
    auto bytesExpr = KeyOwnedBytesExpr(types, key.LookupType, "key", path);
    std::vector<TParam> bytesParams = {
        NQumir::MakeIntrusive<TVarStmt>(loc, "key", key.LookupType),
    };
    auto bytes = NQumir::MakeIntrusive<TFunDecl>(loc, "key_owned_bytes",
        std::vector<TGenericParam>{},
        std::move(bytesParams), NQumir::MakeIntrusive<TBlockExpr>(loc,
            std::vector<TExprPtr>{
                NQumir::MakeIntrusive<TReturnExpr>(loc, std::move(bytesExpr))}),
        i64Type);
    bytes->Type = types.MakeFunction(
        std::vector<TTypePtr>{key.LookupType}, i64Type);
    bytes->Cacheable = true;

    std::vector<TExprPtr> cloneBody;
    TExprPtr cloneValue;
    if (key.HasDistinctLookupType()) {
        auto offset = NQumir::MakeIntrusive<TVarStmt>(loc, "owned_offset", i64Type);
        offset->Init() = NQumir::MakeIntrusive<TNumberExpr>(loc, int64_t{0}, types);
        cloneBody.push_back(std::move(offset));
        size_t nextTemporary = 0;
        path.clear();
        cloneValue = CloneKeyValue(types, key.LookupType, key.StoredType,
            "key", path, cloneBody, nextTemporary);
    } else {
        cloneValue = NQumir::MakeIntrusive<TIdentExpr>(loc, "key");
    }
    cloneBody.push_back(
        NQumir::MakeIntrusive<TReturnExpr>(loc, std::move(cloneValue)));
    std::vector<TParam> cloneParams = {
        NQumir::MakeIntrusive<TVarStmt>(loc, "key", key.LookupType),
        NQumir::MakeIntrusive<TVarStmt>(loc, "owned_buffer", ptrU8Type),
    };
    auto clone = NQumir::MakeIntrusive<TFunDecl>(loc, "key_clone_owned",
        std::vector<TGenericParam>{},
        std::move(cloneParams),
        NQumir::MakeIntrusive<TBlockExpr>(loc, std::move(cloneBody)), key.StoredType);
    clone->Type = types.MakeFunction(
        std::vector<TTypePtr>{key.LookupType, ptrU8Type}, key.StoredType);
    clone->Cacheable = true;

    return {std::move(bytes), std::move(clone)};
}

bool UsesNullableValue(
    const NQumir::NAst::TExprPtr& expr,
    const std::unordered_map<std::string, std::string>& validityNames)
{
    using namespace NQumir::NAst;
    if (!expr) {
        return false;
    }
    if (auto ident = TMaybeNode<TIdentExpr>(expr)) {
        return validityNames.contains(ident.Cast()->Name);
    }
    return std::ranges::any_of(expr->Children(), [&](const auto& child) {
        return UsesNullableValue(child, validityNames);
    });
}

bool IsNullableBoolType(const NQumir::NAst::TTypePtr& type) {
    using namespace NQumir::NAst;
    auto named = TMaybeType<TNamedType>(type);
    if (!named || named.Cast()->Name != "Nullable" ||
        named.Cast()->TypeArgs.size() != 1)
    {
        return false;
    }
    const auto& arg = named.Cast()->TypeArgs.front();
    return arg.Kind == TGenericArg::EKind::Type &&
        static_cast<bool>(TMaybeType<TBoolType>(arg.Type));
}

bool HasNullableBoolCast(const NQumir::NAst::TExprPtr& expr) {
    using namespace NQumir::NAst;
    if (!expr) {
        return false;
    }
    if (TMaybeNode<TCastExpr>(expr) && IsNullableBoolType(expr->Type)) {
        return true;
    }
    return std::ranges::any_of(expr->Children(), [](const auto& child) {
        return HasNullableBoolCast(child);
    });
}


NQumir::NAst::TExprPtr BuildNullableStruct(
    NQumir::NAst::TTypeFactory& types,
    NQumir::NAst::TExprPtr value,
    NQumir::NAst::TExprPtr valid,
    const NQumir::NAst::TTypePtr& valueType)
{
    using namespace NQumir::NAst;
    NQumir::TLocation loc{};
    // Mirror the .oz operators: (cast (struct ((Value v) (Valid b))) <named Nullable[T]>).
    // A cast constructs the named struct; a bare `(:)` annotation is weaker and leaves
    // operator resolution unable to pick the nullable overloads.
    auto anonStruct = types.MakeStruct(
        std::vector<std::pair<std::string, TTypePtr>>{
            {"Value", valueType}, {"Valid", types.Make<TBoolType>()}});
    auto structLit = NQumir::MakeIntrusive<TStructConstructExpr>(loc, anonStruct,
        std::vector<TExprPtr>{std::move(value), std::move(valid)},
        std::vector<std::string>{"Value", "Valid"});
    return NQumir::MakeIntrusive<TCastExpr>(loc, structLit, MakeNullableType(types, valueType));
}

namespace {

// The types the stage entries and the filter's row entry share.
struct TStageTypes {
    NQumir::NAst::TTypePtr PtrU8;
    NQumir::NAst::TTypePtr RowSet;
    NQumir::NAst::TTypePtr RowSetRef;
};

TStageTypes StageTypes(NQumir::NAst::TTypeFactory& types)
{
    auto rowSet = NQumir::NRegistry::QumirDbNamedType(types, "TRowSet");
    return {
        .PtrU8 = types.MakePointer(types.MakeInteger(NQumir::NAst::TIntegerType::U8)),
        .RowSet = rowSet,
        .RowSetRef = types.MakeReference(rowSet),
    };
}

// Operators and runtime functions that cannot fail on any input, NULL included (#1064).
// An eager conjunct runs for every row, so only cheap functions belong here (no IN-list search).
constexpr std::array TotalOperators{
    NQumir::NAst::TOperator("=="), NQumir::NAst::TOperator("!="), NQumir::NAst::TOperator("<"),
    NQumir::NAst::TOperator("<="), NQumir::NAst::TOperator(">"), NQumir::NAst::TOperator(">="),
    NQumir::NAst::TOperator("&&"), NQumir::NAst::TOperator("||"), NQumir::NAst::TOperator("&"),
    NQumir::NAst::TOperator("|"), NQumir::NAst::TOperator("+"), NQumir::NAst::TOperator("-"),
    NQumir::NAst::TOperator("*"), NQumir::NAst::TOperator("!"),
};
const std::unordered_set<std::string_view> TotalFunctions{
    "qdb_sql_null", "qdb_is_null", "qdb_bool_to_i64",
    "qdb_decimal64_scale_up", "qdb_decimal64_narrow", "qdb_decimal_scale_up",
    "qdb_decimal_from_unscaled", "qdb_decimal_wide", "qdb_decimal_neg", "qdb_decimal_mul",
    "qdb_decimal_mul_i64", "qdb_decimal_eq", "qdb_decimal_ne", "qdb_decimal_lt",
    "qdb_decimal_le", "qdb_decimal_gt", "qdb_decimal_ge", "qdb_sv_from_ptr",
};

// A cast is total into a float, a bool, i64 or i128 (Qumir defines float -> i64 for every
// value), or a Nullable of one; a float into a narrower integer has no defined result.
bool IsTotalCastTarget(const NQumir::NAst::TTypePtr& type)
{
    using namespace NQumir::NAst;
    if (IsNullableType(type)) {
        return IsTotalCastTarget(UnwrapNullableType(type));
    }
    if (TMaybeType<TFloatType>(type) || TMaybeType<TBoolType>(type)) {
        return true;
    }
    auto integer = TMaybeType<TIntegerType>(type);
    return integer && (integer.Cast()->Width == TIntegerType::I64 ||
        integer.Cast()->Width == TIntegerType::I128);
}

} // namespace

// Values (string literals included), local bindings, TotalOperators, TotalFunctions, total
// casts, bitcasts, and / or % by a literal other than 0 and -1 (no MIN / -1).
bool IsTotal(
    const NQumir::NAst::TExprPtr& expr, const std::unordered_set<const NQumir::NAst::TExpr*>& locals)
{
    using namespace NQumir::NAst;
    using namespace NQumir::NAst::NLiterals;
    if (locals.contains(expr.Get())) {
        return true;
    }
    if (auto call = TMaybeNode<TCallExpr>(expr)) {
        auto callee = TMaybeNode<TIdentExpr>(call.Cast()->Callee());
        if (!callee || !TotalFunctions.contains(callee.Cast()->Name)) {
            return false;
        }
        return std::ranges::all_of(call.Cast()->Args(), [&](const TExprPtr& arg) {
            return IsTotal(arg, locals);
        });
    }
    bool total = TMaybeNode<TIdentExpr>(expr) || TMaybeNode<TNumberExpr>(expr) ||
        TMaybeNode<TStringLiteralExpr>(expr) || TMaybeNode<TBitcastExpr>(expr) ||
        TMaybeNode<TBlockExpr>(expr) || TMaybeNode<TVarStmt>(expr) || TMaybeNode<TIfExpr>(expr) ||
        TMaybeNode<TFieldAccessExpr>(expr) || TMaybeNode<TStructConstructExpr>(expr);
    if (auto binary = TMaybeNode<TBinaryExpr>(expr)) {
        const auto op = binary.Cast()->Operator;
        if (op == "/"_op || op == "%"_op) {
            auto divisor = TMaybeNode<TNumberExpr>(binary.Cast()->Right());
            total = divisor && (divisor.Cast()->IsFloat()
                ? divisor.Cast()->FloatValue != 0.0
                : divisor.Cast()->IntValue != 0 && divisor.Cast()->IntValue != -1);
        } else {
            total = std::ranges::find(TotalOperators, op) != TotalOperators.end();
        }
    } else if (auto unary = TMaybeNode<TUnaryExpr>(expr)) {
        total = std::ranges::find(TotalOperators, unary.Cast()->Operator) != TotalOperators.end();
    } else if (auto cast = TMaybeNode<TCastExpr>(expr)) {
        total = IsTotalCastTarget(cast.Cast()->Type);
    }
    return total && std::ranges::all_of(expr->Children(), [&](const TExprPtr& child) {
        return !child || IsTotal(child, locals);
    });
}

namespace {

// Whether the filter may compute `conjunct` for every row its input selects, whatever the
// other conjuncts decide: it is total and reads only fixed-width columns. A string conjunct
// stays lazy for its byte loads and cost, not for a semantic reason.
bool IsEagerConjunct(
    const NQumir::NAst::TExprPtr& conjunct,
    const NQumir::NAst::TStructType& inputType)
{
    const auto reads = FindUnboundVars(conjunct);
    for (const auto& [name, type] : inputType.Fields) {
        if (reads.contains(name) && FixedValueWidth(type) == 0) {
            return false;
        }
    }
    return IsTotal(conjunct);
}

// `&&` and `||` as `&` and `|` of bytes, for an eager conjunct: the loop vectorizes only
// when its body has no branches (#1064).
void EvaluateLogicEagerly(NQumir::NAst::TTypeFactory& types, NQumir::NAst::TExprPtr& expr)
{
    using namespace NQumir::NAst;
    using namespace NQumir::NAst::NLiterals;
    for (auto& child : expr->MutableChildren()) {
        if (child) {
            EvaluateLogicEagerly(types, child);
        }
    }
    auto binary = TMaybeNode<TBinaryExpr>(expr);
    if (!binary || (binary.Cast()->Operator != "&&"_op && binary.Cast()->Operator != "||"_op)) {
        return;
    }
    const auto u8 = types.MakeInteger(TIntegerType::U8);
    auto bytes = NOz::Bin(binary.Cast()->Operator == "&&"_op ? "&"_op : "|"_op,
        NOz::Cast(binary.Cast()->Left(), u8), NOz::Cast(binary.Cast()->Right(), u8));
    expr = NOz::Bin("!="_op, std::move(bytes), NOz::TypedInt(types, 0, u8));
}

} // namespace

std::vector<NQumir::NAst::TExprPtr> GenStageEntriesAst(
    NQumir::NAst::TTypeFactory& types,
    const std::string& op,
    std::vector<NQumir::NAst::TExprPtr> slots)
{
    using namespace NQumir::NAst;
    auto i64Type = types.MakeInteger();
    const auto stage = StageTypes(types);
    std::vector<TExprPtr> createArgs{NOz::Ident("params")};
    createArgs.insert(createArgs.end(),
        std::make_move_iterator(slots.begin()), std::make_move_iterator(slots.end()));
    NOz::TFunBuilder create(op + "_create");
    create
        .Param("params", types.MakePointer(NQumir::NRegistry::QumirDbNamedType(types, "KernelParams")))
        .Return(stage.PtrU8)
        .Stmt(NOz::Return(NOz::Call("qdb_" + op + "_create", std::move(createArgs))));
    NOz::TFunBuilder execute(op + "_execute");
    execute
        .Param("state", stage.PtrU8)
        .Param("port", i64Type)
        .Param("input", types.MakePointer(stage.RowSet))
        .Param("output", stage.RowSetRef)
        .Return(i64Type)
        .Stmt(NOz::Return(NOz::Call("qdb_" + op + "_execute", {
            NOz::Ident("state"), NOz::Ident("port"), NOz::Ident("input"), NOz::Ident("output")})));
    std::vector<TExprPtr> entries;
    entries.push_back(std::move(create).Build());
    entries.push_back(std::move(execute).Build());
    return entries;
}

NQumir::NAst::TExprPtr SelectedRowsLoopAst(
    NQumir::NAst::TTypeFactory& types,
    const std::string& row,
    const std::string& rows,
    const std::string& selection,
    NQumir::NAst::TExprPtr body,
    NQumir::NAst::TExprPtr rejected)
{
    using namespace NQumir::NAst;
    auto i64Type = types.MakeInteger();
    auto loop = [&](TExprPtr step) {
        return NOz::While(NOz::Bin(TOperator("<"), NOz::Ident(row), NOz::Ident(rows)), NOz::Block({
            std::move(step),
            NOz::Assign(row, NOz::Bin(TOperator("+"), NOz::Ident(row), NOz::TypedInt(types, 1, i64Type))),
        }));
    };
    auto everyRow = loop(DeepCloneExpr(body));
    auto selected = NOz::Bin(TOperator("!="), NOz::Index(selection, NOz::Ident(row)),
        NOz::TypedInt(types, 0, types.MakeInteger(TIntegerType::U8)));
    auto selectedRows = loop(NOz::If(std::move(selected), std::move(body), std::move(rejected)));
    return NOz::Block({
        NOz::Var(row, i64Type),
        NOz::Assign(row, NOz::TypedInt(types, 0, i64Type)),
        NOz::If(
            NOz::Bin(TOperator("=="), NOz::Cast(NOz::Ident(selection), i64Type), NOz::TypedInt(types, 0, i64Type)),
            NOz::Block({std::move(everyRow)}),
            NOz::Block({std::move(selectedRows)})),
    });
}

namespace {

// Points each dictionary table at the bytes the step's tables function filled.
std::vector<NQumir::NAst::TExprPtr> DictTablesRead(
    NQumir::NAst::TTypeFactory& types,
    const std::vector<TDictTable>& tables)
{
    using namespace NQumir::NAst;
    std::vector<TExprPtr> stmts;
    for (size_t j = 0; j < tables.size(); ++j) {
        stmts.push_back(NOz::Var(tables[j].Name, types.MakePointer(types.MakeInteger(TIntegerType::U8))));
        stmts.push_back(NOz::Assign(tables[j].Name, NOz::Index("__tables__", NOz::Int(types, static_cast<int64_t>(j)))));
    }
    return stmts;
}

// void <name>(rowSet, arena, regexHandles, tables): fills tables[j] with the predicate
// of table j over every entry of the batch dictionary of its column (#790), so a row
// reads one byte by its code. A pipeline calls it once per input batch: the cost is
// the dictionary's size, which the scan bounds by its chunk.
NQumir::NAst::TExprPtr GenDictTablesAst(
    NQumir::NAst::TTypeFactory& types,
    const std::string& name,
    const std::vector<TDictTable>& tables,
    const std::unordered_map<std::string, int32_t>& fieldIndices,
    NQumir::NAst::TTypePtr columnType,
    NQumir::NAst::TTypePtr rowSetType)
{
    using namespace NQumir::NAst;
    using namespace NQumir::NAst::NLiterals;
    const auto stage = StageTypes(types);
    auto i64Type = types.MakeInteger();
    auto u8Type = types.MakeInteger(TIntegerType::U8);
    auto ptrI8Type = types.MakePointer(types.MakeInteger(TIntegerType::I8));
    NOz::TFunBuilder builder(name);
    builder
        .Param("rowSet", stage.RowSetRef)
        .Param("__arena__", ptrI8Type)
        .Param("__regexes__", types.MakePointer(ptrI8Type))
        .Param("__tables__", types.MakePointer(stage.PtrU8))
        .Return(types.Make<TVoidType>())
        .Var("cols", ColumnPointerType(types, columnType, rowSetType))
        .Assign("cols", NOz::Field("rowSet", "Columns"));
    for (size_t j = 0; j < tables.size(); ++j) {
        const auto& table = tables[j];
        auto dictionary = [&]() {
            return NOz::Field(NOz::Index("cols", NOz::Int(types, fieldIndices.at(table.Column))), "Dictionary");
        };
        auto previous = [&]() {
            return NOz::Index("__tables__", NOz::Int(types, static_cast<int64_t>(j)));
        };
        const auto size = table.Name + "size";
        const auto entry = table.Name + "at";
        auto predicate = CloneExpr(table.Predicate);
        EvaluateRepeatsOnce(predicate);
        builder
            .Var(size, i64Type)
            .Assign(size, NOz::Call("qdb_dict_size", {dictionary()}))
            .Stmt(NOz::If(NOz::Bin("!="_op, NOz::Cast(previous(), i64Type), NOz::Int(types, 0)),
                NOz::Block({NOz::Call("qdb_free", {NOz::Cast(previous(), ptrI8Type)})})))
            .Var(table.Name, stage.PtrU8)
            .Assign(table.Name, NOz::Cast(NOz::Call("qdb_alloc", {NOz::Ident(size)}), stage.PtrU8))
            .Var(entry, i64Type)
            .Assign(entry, NOz::Int(types, 0))
            .Stmt(NOz::While(NOz::Bin("<"_op, NOz::Ident(entry), NOz::Ident(size)), NOz::Block({
                NOz::Var(table.Entry, QumirDbNamedType(types, "StringView")),
                NOz::Assign(table.Entry, NOz::Call("qdb_dict_entry", {dictionary(), NOz::Ident(entry)})),
                NOz::ArrayAssign(table.Name, NOz::Ident(entry), NOz::Cast(predicate, u8Type)),
                NOz::Assign(entry, NOz::Add(NOz::Ident(entry), NOz::Int(types, 1))),
            })))
            .Stmt(NOz::ArrayAssign("__tables__", NOz::Int(types, static_cast<int64_t>(j)), NOz::Ident(table.Name)));
    }
    builder.Stmt(NOz::Call("qdb_string_arena_reset", {NOz::Ident("__arena__")}));
    return std::move(builder).Build();
}

} // namespace

// Kernel takes (ref TRowSet) directly. Column data pointers are extracted via
// TRowSet.Columns[colIdx].Data with a two-step cast: <ptr i8> -> i64 -> <ptr T>.
NQumir::NAst::TExprPtr GenFilterKernelAst(
    NQumir::NAst::TTypeFactory& types,
    std::vector<NQumir::NAst::TExprPtr> conjuncts,
    const NQumir::NAst::TStructType& inputType,
    const std::unordered_map<std::string, int32_t>& fieldIndices,
    NQumir::NAst::TTypePtr columnType,
    NQumir::NAst::TTypePtr rowSetType,
    NQumir::NAst::TTypePtr stringViewType,
    const std::vector<TDictTable>& tables)
{
    using namespace NQumir::NAst;
    using namespace NQumir::NAst::NLiterals;
    NQumir::TLocation loc{};

    // Only columns the predicate actually reads need materializing. This mirrors
    // TFilterOperator::ComputeReferencedColumns (FindUnboundVars over the
    // predicate). Skipping unread columns avoids wasted work and, for string
    // columns, a dead StringView build the wasm -O3 backend miscompiles.
    std::unordered_set<std::string> referenced;
    std::vector<bool> eager;
    for (const auto& conjunct : conjuncts) {
        referenced.merge(FindUnboundVars(conjunct));
        eager.push_back(IsEagerConjunct(conjunct, inputType));
    }

    std::unordered_map<std::string, std::string> values;
    for (const auto& [name, type] : inputType.Fields) {
        const auto valueName = ColumnValueName(fieldIndices.at(name));
        values.emplace(name, valueName);
    }

    for (auto& conjunct : conjuncts) {
        BindColumnRefs(types, conjunct, values);
    }

    const auto stage = StageTypes(types);

    std::vector<TExprPtr> bodyStmts;
    auto identRowSet = NOz::Ident("rowSet");

    auto fieldOf = [&](const std::string& name) {
        return NQumir::MakeIntrusive<TFieldAccessExpr>(loc, identRowSet, name);
    };

    // Extract n, selection, cols from rowSet
    bodyStmts.push_back(NOz::Var("n", types.MakeInteger()));
    bodyStmts.push_back(NOz::Assign("n", fieldOf("RowCount")));

    bodyStmts.push_back(NOz::Var("__input_selection__", stage.PtrU8));
    bodyStmts.push_back(NOz::Assign("__input_selection__", fieldOf("Selection")));

    auto ptrColumnType = ColumnPointerType(types, columnType, rowSetType);
    auto columnValueType = PointerPointeeOr(types, ptrColumnType, columnType);
    bodyStmts.push_back(NOz::Var("cols", ptrColumnType));
    bodyStmts.push_back(NOz::Assign("cols", fieldOf("Columns")));

    // Bind every input field through the common nullable column materializer.
    std::vector<TExprPtr> loopSetup;
    std::unordered_map<std::string, std::string> validityNames;
    for (const auto& [name, type] : inputType.Fields) {
        if (!referenced.contains(name)) {
            continue;
        }
        int32_t idx = fieldIndices.at(name);
        auto colElem = NQumir::MakeIntrusive<TIndexExpr>(loc,
            NQumir::MakeIntrusive<TIdentExpr>(loc, "cols"),
            NQumir::MakeIntrusive<TNumberExpr>(loc, int64_t(idx), types));
        const auto binding = ColumnBindingName(idx);
        bodyStmts.push_back(NOz::Var(binding, columnValueType));
        bodyStmts.push_back(NOz::Assign(binding, colElem));
        const std::string prefix = binding + "_filter";
        auto materialized = BuildColumnValueAst(
            types, binding, "i", prefix, type, stringViewType);
        loopSetup.insert(loopSetup.end(),
            std::make_move_iterator(materialized.Setup.begin()),
            std::make_move_iterator(materialized.Setup.end()));
        const std::string valueName = values.at(name);
        if (IsNullableType(type)) {
            // Bind as Nullable[T] so predicate operators resolve to the .oz nullable
            // overloads (comparisons -> Nullable[bool], qdb_is_null -> bool).
            validityNames.emplace(valueName, prefix + "_valid");
            auto nt = MakeNullableType(types, materialized.ValueType);
            loopSetup.push_back(NOz::Var(valueName, nt));
            loopSetup.push_back(NOz::Assign(valueName, BuildNullableStruct(
                types, std::move(materialized.Value), std::move(materialized.IsValid),
                materialized.ValueType)));
        } else {
            loopSetup.push_back(NOz::Var(valueName, materialized.ValueType));
            loopSetup.push_back(NOz::Assign(valueName, std::move(materialized.Value)));
        }
    }

    // The eager conjuncts first, all computed and combined with `&` into the mask byte;
    // then the others, each in its short-circuit position after them.
    const auto u8Type = types.MakeInteger(TIntegerType::U8);
    TExprPtr mask;
    std::vector<TExprPtr> lazy;
    for (size_t k = 0; k < conjuncts.size(); ++k) {
        auto& conjunct = conjuncts[k];
        if (eager[k]) {
            EvaluateLogicEagerly(types, conjunct);
        }
        if (HasNullableBoolCast(conjunct) ||
            (!validityNames.empty() && UsesNullableValue(conjunct, validityNames)))
        {
            // A conjunct over nullable values is Nullable[bool] (or plain bool), and
            // qdb_is_true takes it as TRUE only (NULL is not TRUE).
            conjunct = NOz::Call("qdb_is_true", {std::move(conjunct)});
        }
        if (!eager[k]) {
            lazy.push_back(std::move(conjunct));
            continue;
        }
        auto byte = NOz::Cast(std::move(conjunct), u8Type);
        mask = mask ? NOz::Bin("&"_op, std::move(mask), std::move(byte)) : std::move(byte);
    }
    if (!lazy.empty()) {
        TExprPtr passes = mask
            ? NOz::Bin("!="_op, std::move(mask), NOz::TypedInt(types, 0, u8Type))
            : nullptr;
        for (auto& conjunct : lazy) {
            passes = passes
                ? NOz::Bin("&&"_op, std::move(passes), std::move(conjunct))
                : std::move(conjunct);
        }
        mask = NOz::Cast(std::move(passes), u8Type);
    }
    EvaluateRepeatsOnce(mask);
    auto writeSel = NQumir::MakeIntrusive<TArrayAssignExpr>(loc, "selection",
        std::vector<TExprPtr>{NQumir::MakeIntrusive<TIdentExpr>(loc, "i")},
        std::move(mask));
    for (auto& stmt : DictTablesRead(types, tables)) {
        bodyStmts.push_back(std::move(stmt));
    }
    loopSetup.push_back(std::move(writeSel));
    // The kept rows choose the loop of the project steps after the filter.
    bodyStmts.push_back(NOz::Var("kept", types.MakeInteger()));
    bodyStmts.push_back(NOz::Assign("kept", NOz::TypedInt(types, 0, types.MakeInteger())));
    loopSetup.push_back(NOz::If(
        NOz::Bin(TOperator("!="), NOz::Index("selection", NOz::Ident("i")),
            NOz::TypedInt(types, 0, types.MakeInteger(TIntegerType::U8))),
        NOz::Block({NOz::Assign("kept", NOz::Bin(TOperator("+"), NOz::Ident("kept"),
            NOz::TypedInt(types, 1, types.MakeInteger())))})));

    // A row an earlier operator rejected is not evaluated: the predicate may
    // be expensive, and may fail on a value that was filtered out on purpose.
    auto writeRejected = NQumir::MakeIntrusive<TArrayAssignExpr>(loc, "selection",
        std::vector<TExprPtr>{NQumir::MakeIntrusive<TIdentExpr>(loc, "i")},
        NOz::TypedInt(types, 0, types.MakeInteger(TIntegerType::U8)));
    bodyStmts.push_back(SelectedRowsLoopAst(types, "i", "n", "__input_selection__",
        NQumir::MakeIntrusive<TBlockExpr>(loc, std::move(loopSetup)),
        NQumir::MakeIntrusive<TBlockExpr>(loc, std::vector<TExprPtr>{std::move(writeRejected)})));

    if (referenced.contains("__arena__")) {
        bodyStmts.push_back(NOz::Call("qdb_string_arena_reset", {NOz::Ident("__arena__")}));
    }
    bodyStmts.push_back(NOz::Return(NOz::Ident("kept")));

    auto ptrI8Type = types.MakePointer(
        types.MakeInteger(TIntegerType::I8));
    auto ptrPtrI8Type = types.MakePointer(ptrI8Type);
    auto builder = NOz::TFunBuilder("filter_entry")
        .Param("rowSet", stage.RowSetRef)
        .Param("selection", stage.PtrU8)
        .Param("__arena__", ptrI8Type)
        .Param("__regexes__", ptrPtrI8Type)
        .Param("__tables__", types.MakePointer(stage.PtrU8))
        .Return(types.MakeInteger());
    for (auto& stmt : bodyStmts) {
        builder.Stmt(std::move(stmt));
    }
    std::vector<TExprPtr> program{std::move(builder).Build()};
    if (!tables.empty()) {
        program.push_back(GenDictTablesAst(types, "filter_tables", tables, fieldIndices, columnType, rowSetType));
    }
    return NQumir::MakeIntrusive<TBlockExpr>(loc, std::move(program));
}

namespace {

// Recursively collects all identifier names referenced in an expression.
void CollectIdentNames(
    const NQumir::NAst::TExprPtr& expr,
    std::unordered_set<std::string>& out)
{
    using namespace NQumir::NAst;
    if (!expr) {
        return;
    }
    if (auto ident = TMaybeNode<TIdentExpr>(expr)) {
        out.insert(ident.Cast()->Name);
        return;
    }
    for (const auto& child : expr->Children()) {
        CollectIdentNames(child, out);
    }
}

// Deep-copies a filter predicate AST so the in-place rewrites
// (BindColumnRefs) don't mutate a predicate
// shared across multiple compilations (CompileJoin compiles each entry from a
// fresh program). Covers the node kinds that appear in filter predicates.
NQumir::NAst::TExprPtr CloneFilterExpr(NQumir::NAst::TTypeFactory& types, const NQumir::NAst::TExprPtr& expr) {
    using namespace NQumir::NAst;
    if (!expr) {
        return nullptr;
    }
    const NQumir::TLocation loc = expr->Location;
    TExprPtr out;
    if (auto n = TMaybeNode<TIdentExpr>(expr)) {
        out = NQumir::MakeIntrusive<TIdentExpr>(loc, n.Cast()->Name);
    } else if (auto n = TMaybeNode<TNumberExpr>(expr)) {
        out = n.Cast()->IsFloat()
            ? NQumir::MakeIntrusive<TNumberExpr>(loc, n.Cast()->FloatValue, types)
            : NQumir::MakeIntrusive<TNumberExpr>(loc, n.Cast()->IntValue, types);
    } else if (auto n = TMaybeNode<TStringLiteralExpr>(expr)) {
        out = NQumir::MakeIntrusive<TStringLiteralExpr>(loc, n.Cast()->Value, types);
    } else if (auto n = TMaybeNode<TUnaryExpr>(expr)) {
        out = NQumir::MakeIntrusive<TUnaryExpr>(loc, n.Cast()->Operator,
            CloneFilterExpr(types, n.Cast()->Operand));
    } else if (auto n = TMaybeNode<TBinaryExpr>(expr)) {
        out = NQumir::MakeIntrusive<TBinaryExpr>(loc, n.Cast()->Operator,
            CloneFilterExpr(types, n.Cast()->Left()), CloneFilterExpr(types, n.Cast()->Right()));
    } else if (auto n = TMaybeNode<TCallExpr>(expr)) {
        std::vector<TExprPtr> args;
        args.reserve(n.Cast()->Args().size());
        for (const auto& a : n.Cast()->Args()) {
            args.push_back(CloneFilterExpr(types, a));
        }
        out = NQumir::MakeIntrusive<TCallExpr>(loc,
            CloneFilterExpr(types, n.Cast()->Callee()), std::move(args));
    } else if (auto n = TMaybeNode<TCastExpr>(expr)) {
        out = NQumir::MakeIntrusive<TCastExpr>(loc,
            CloneFilterExpr(types, n.Cast()->Operand), n.Cast()->Type);
    } else if (auto n = TMaybeNode<TIndexExpr>(expr)) {
        out = NQumir::MakeIntrusive<TIndexExpr>(loc,
            CloneFilterExpr(types, n.Cast()->Collection()), CloneFilterExpr(types, n.Cast()->Index()));
    } else if (auto n = TMaybeNode<TIfExpr>(expr)) {
        auto ifExpr = n.Cast();
        out = NQumir::MakeIntrusive<TIfExpr>(loc,
            CloneFilterExpr(types, ifExpr->Cond()), CloneFilterExpr(types, ifExpr->Then()),
            ifExpr->Else() ? CloneFilterExpr(types, ifExpr->Else()) : nullptr);
    } else if (auto n = TMaybeNode<TFieldAccessExpr>(expr)) {
        out = NQumir::MakeIntrusive<TFieldAccessExpr>(loc,
            CloneFilterExpr(types, n.Cast()->Object), n.Cast()->FieldName);
    } else if (auto n = TMaybeNode<TBlockExpr>(expr)) {
        std::vector<TExprPtr> stmts;
        stmts.reserve(n.Cast()->Stmts.size());
        for (const auto& s : n.Cast()->Stmts) stmts.push_back(CloneFilterExpr(types, s));
        out = NQumir::MakeIntrusive<TBlockExpr>(loc, std::move(stmts));
    } else if (auto n = TMaybeNode<TVarStmt>(expr)) {
        auto v = NQumir::MakeIntrusive<TVarStmt>(loc, n.Cast()->Name, n.Cast()->Type);
        if (n.Cast()->Init()) v->Init() = CloneFilterExpr(types, n.Cast()->Init());
        out = std::move(v);
    } else {
        throw std::logic_error(
            "residual filter: cannot clone predicate node '" +
            expr->Kind.ToString() + "'");
    }
    out->Type = expr->Type;
    return out;
}

} // namespace

NQumir::NAst::TExprPtr GenPairPredicateAst(
    NQumir::NAst::TTypeFactory& types,
    NQumir::NAst::TExprPtr predicate,
    const NQumir::NAst::TStructType& innerType,
    const std::string& name,
    std::vector<NQumir::NAst::TParam> params,
    std::vector<NQumir::NAst::TExprPtr> prologue,
    const TPairFieldLoader& load)
{
    using namespace NQumir::NAst;
    NQumir::TLocation loc{};

    auto boolType = types.Make<TBoolType>();

    // Work on a private copy - a compiler builds each entry from a fresh
    // program, so the shared predicate must not be mutated in place.
    predicate = CloneFilterExpr(types, predicate);

    // Per-field value-variable names (matching GenFilterKernelAst's scheme).
    std::unordered_map<std::string, std::string> values;
    int32_t valueIndex = 0;
    for (const auto& [name, type] : innerType.Fields) {
        const auto valueName = ColumnValueName(valueIndex++);
        values.emplace(name, valueName);
    }

    // Which columns the predicate actually touches (collect before renaming).
    std::unordered_set<std::string> referenced;
    CollectIdentNames(predicate, referenced);

    BindColumnRefs(types, predicate, values);

    auto ident = [&](const std::string& name) -> TExprPtr {
        return NQumir::MakeIntrusive<TIdentExpr>(loc, name);
    };
    auto var = [&](const std::string& name, TTypePtr type) -> TExprPtr {
        return NQumir::MakeIntrusive<TVarStmt>(loc, name, std::move(type));
    };
    auto assign = [&](const std::string& name, TExprPtr value) -> TExprPtr {
        return NQumir::MakeIntrusive<TAssignExpr>(loc, name, std::move(value));
    };

    std::vector<TExprPtr> body = std::move(prologue);
    // Load only the referenced columns.
    std::unordered_map<std::string, std::string> validityNames;
    int32_t fieldIndex = 0;
    for (const auto& [name, type] : innerType.Fields) {
        const int32_t idx = fieldIndex++;
        if (!referenced.contains(name)) {
            continue;
        }
        const auto binding = ColumnBindingName(idx);
        auto materialized = load(idx, type, binding);
        body.insert(body.end(),
            std::make_move_iterator(materialized.Setup.begin()),
            std::make_move_iterator(materialized.Setup.end()));
        const std::string valueName = values.at(name);
        if (IsNullableType(type)) {
            validityNames.emplace(valueName, binding + "_residual_valid");
            auto nt = MakeNullableType(types, materialized.ValueType);
            body.push_back(var(valueName, nt));
            body.push_back(assign(valueName, BuildNullableStruct(
                types, std::move(materialized.Value), std::move(materialized.IsValid),
                materialized.ValueType)));
        } else {
            body.push_back(var(valueName, materialized.ValueType));
            body.push_back(assign(valueName, std::move(materialized.Value)));
        }
    }

    EvaluateRepeatsOnce(predicate);
    // Evaluate the predicate (with three-valued-logic truth when nullable).
    TExprPtr result;
    if (!HasNullableBoolCast(predicate) &&
        (validityNames.empty() || !UsesNullableValue(predicate, validityNames)))
    {
        result = std::move(predicate);
    } else {
        result = NQumir::MakeIntrusive<TCallExpr>(loc,
            NQumir::MakeIntrusive<TIdentExpr>(loc, "qdb_is_true"),
            std::vector<TExprPtr>{std::move(predicate)});
    }
    TExprPtr castedResult = NQumir::MakeIntrusive<TCastExpr>(loc, std::move(result), boolType);
    if (referenced.contains("__arena__")) {
        // The strings of one pair are dead once its truth is known. Releasing
        // them keeps the scratch of a kernel call at one pair, however many
        // pairs the call evaluates.
        body.push_back(var("pair_matched", boolType));
        body.push_back(assign("pair_matched", std::move(castedResult)));
        body.push_back(NQumir::MakeIntrusive<TCallExpr>(loc,
            ident("qdb_string_arena_reset"), std::vector<TExprPtr>{ident("__arena__")}));
        castedResult = ident("pair_matched");
    }
    body.push_back(NQumir::MakeIntrusive<TReturnExpr>(loc, std::move(castedResult)));

    return NQumir::MakeIntrusive<TFunDecl>(loc, name,
        std::vector<TGenericParam>{},
        std::move(params), NQumir::MakeIntrusive<TBlockExpr>(loc, std::move(body)),
        boolType);
}

// Residual join filter: evaluates `predicate` on a single (left_row, right_row)
// pair. Columns are read directly from the two row stores (contiguous TRowSet
// arrays) by decoding the packed row IDs. Mirrors GenFilterKernelAst's column
// binding, but with no loop and per-side store/row selection: inner-schema
// fields with index < leftFieldCount come from left_store at left_row, the rest
// from right_store at right_row.
NQumir::NAst::TExprPtr GenJoinResidualFilterAst(
    NQumir::NAst::TTypeFactory& types,
    NQumir::NAst::TExprPtr predicate,
    const NQumir::NAst::TStructType& innerType,
    size_t leftFieldCount,
    NQumir::NAst::TTypePtr columnType,
    NQumir::NAst::TTypePtr rowSetType,
    NQumir::NAst::TTypePtr stringViewType)
{
    using namespace NQumir::NAst;
    NQumir::TLocation loc{};

    auto i64Type = types.MakeInteger();

    auto rowSetPtrType = types.MakePointer(
        AsNamed(types, "TRowSet", rowSetType));
    auto rowSetRefType = types.MakeReference(
        AsNamed(types, "TRowSet", rowSetType));
    auto ptrI8Type = types.MakePointer(
        types.MakeInteger(TIntegerType::I8));
    std::vector<TParam> params = {
        NQumir::MakeIntrusive<TVarStmt>(loc, "left_store", rowSetPtrType),
        NQumir::MakeIntrusive<TVarStmt>(loc, "right_store", rowSetPtrType),
        NQumir::MakeIntrusive<TVarStmt>(loc, "__arena__", ptrI8Type),
        NQumir::MakeIntrusive<TVarStmt>(loc, "stream_left_batch", rowSetRefType),
        NQumir::MakeIntrusive<TVarStmt>(loc, "stream_right_batch", rowSetRefType),
        NQumir::MakeIntrusive<TVarStmt>(loc, "left_row_id", i64Type),
        NQumir::MakeIntrusive<TVarStmt>(loc, "right_row_id", i64Type),
    };

    auto ident = [&](const std::string& name) -> TExprPtr {
        return NQumir::MakeIntrusive<TIdentExpr>(loc, name);
    };
    auto numI64 = [&](int64_t value) -> TExprPtr {
        auto result = NQumir::MakeIntrusive<TNumberExpr>(loc, value, types);
        result->Type = i64Type;
        return result;
    };
    auto binary = [&](const char* op, TExprPtr l, TExprPtr r) -> TExprPtr {
        return NQumir::MakeIntrusive<TBinaryExpr>(loc, TOperator(op),
            std::move(l), std::move(r));
    };
    auto var = [&](const std::string& name, TTypePtr type) -> TExprPtr {
        return NQumir::MakeIntrusive<TVarStmt>(loc, name, std::move(type));
    };
    auto assign = [&](const std::string& name, TExprPtr value) -> TExprPtr {
        return NQumir::MakeIntrusive<TAssignExpr>(loc, name, std::move(value));
    };
    auto block = [&](std::vector<TExprPtr> stmts) -> TExprPtr {
        return NQumir::MakeIntrusive<TBlockExpr>(loc, std::move(stmts));
    };

    auto ptrColumnType = ColumnPointerType(types, columnType, rowSetType);
    auto columnValueType = PointerPointeeOr(types, ptrColumnType, columnType);

    std::vector<TExprPtr> prologue;
    // Decode packed row IDs: batch = id >> 32, row = id & 0xffffffff.
    prologue.push_back(var("left_batch", i64Type));
    prologue.push_back(assign("left_batch", binary(">>", ident("left_row_id"), numI64(32))));
    prologue.push_back(var("left_row", i64Type));
    prologue.push_back(assign("left_row", binary("&", ident("left_row_id"), numI64(0xffffffff))));
    prologue.push_back(var("right_batch", i64Type));
    prologue.push_back(assign("right_batch", binary(">>", ident("right_row_id"), numI64(32))));
    prologue.push_back(var("right_row", i64Type));
    prologue.push_back(assign("right_row", binary("&", ident("right_row_id"), numI64(0xffffffff))));

    // Per-side Columns pointers. Batch index -1 means the side is the current
    // stream batch and is not present in the row store.
    auto storeColumns = [&](const char* store, const char* batchVar) -> TExprPtr {
        auto rs = NQumir::MakeIntrusive<TIndexExpr>(loc, ident(store), ident(batchVar));
        return NQumir::MakeIntrusive<TFieldAccessExpr>(loc, rs, "Columns");
    };
    auto streamColumns = [&](const char* streamBatch) -> TExprPtr {
        return NQumir::MakeIntrusive<TFieldAccessExpr>(loc, ident(streamBatch), "Columns");
    };
    prologue.push_back(var("left_cols", ptrColumnType));
    prologue.push_back(NQumir::MakeIntrusive<TIfExpr>(loc,
        binary("==", ident("left_batch"), numI64(-1)),
        block({assign("left_cols", streamColumns("stream_left_batch"))}),
        block({assign("left_cols", storeColumns("left_store", "left_batch"))})));
    prologue.push_back(var("right_cols", ptrColumnType));
    prologue.push_back(NQumir::MakeIntrusive<TIfExpr>(loc,
        binary("==", ident("right_batch"), numI64(-1)),
        block({assign("right_cols", streamColumns("stream_right_batch"))}),
        block({assign("right_cols", storeColumns("right_store", "right_batch"))})));

    // Bind only the referenced columns through the shared materializer.
    auto load = [&](int32_t idx, const TTypePtr& type, const std::string& binding) {
        const bool isLeft = static_cast<size_t>(idx) < leftFieldCount;
        const int32_t colIdx = isLeft ? idx
            : idx - static_cast<int32_t>(leftFieldCount);
        return BindColumnValueAst(types, isLeft ? "left_cols" : "right_cols", colIdx,
            isLeft ? "left_row" : "right_row", binding, type, columnValueType, stringViewType);
    };
    return GenPairPredicateAst(types, std::move(predicate), innerType, "jt_residual_filter",
        std::move(params), std::move(prologue), load);
}

TColumnValueAst BindColumnValueAst(
    NQumir::NAst::TTypeFactory& types,
    const std::string& columnsName,
    int32_t columnIndex,
    const std::string& rowName,
    const std::string& binding,
    const NQumir::NAst::TTypePtr& logicalType,
    const NQumir::NAst::TTypePtr& columnValueType,
    const NQumir::NAst::TTypePtr& stringViewType)
{
    using namespace NQumir::NAst;
    NQumir::TLocation loc{};
    auto column = NQumir::MakeIntrusive<TIndexExpr>(loc,
        NQumir::MakeIntrusive<TIdentExpr>(loc, columnsName),
        NOz::TypedInt(types, columnIndex, types.MakeInteger()));
    auto materialized = BuildColumnValueAst(
        types, binding, rowName, binding + "_residual", logicalType, stringViewType);
    materialized.Setup.insert(materialized.Setup.begin(), {
        NQumir::MakeIntrusive<TVarStmt>(loc, binding, columnValueType),
        NQumir::MakeIntrusive<TAssignExpr>(loc, binding, std::move(column)),
    });
    return materialized;
}

// Project kernel for COMPUTED columns. Mirrors GenFilterKernelAst's column
// binding/materialization (column refs in the exprs are rewritten to {name}_value
// temps), but instead of writing a selection mask it writes computed values to
// output buffers. A struct expression is evaluated once into a temporary and
// its fields are scattered into adjacent scalar buffers.
NQumir::NAst::TExprPtr GenProjectKernelAst(
    NQumir::NAst::TTypeFactory& types,
    std::vector<NQumir::NAst::TExprPtr> computedExprs,
    const std::vector<NQumir::NAst::TTypePtr>& computedTypes,
    const NQumir::NAst::TStructType& inputType,
    const std::unordered_map<std::string, int32_t>& fieldIndices,
    NQumir::NAst::TTypePtr columnType,
    NQumir::NAst::TTypePtr rowSetType,
    NQumir::NAst::TTypePtr stringViewType,
    const std::vector<TDictTable>& tables)
{
    using namespace NQumir::NAst;
    using namespace NQumir::NAst::NLiterals;
    NQumir::TLocation loc{};

    auto ident = [&](const std::string& name) -> TExprPtr {
        return NQumir::MakeIntrusive<TIdentExpr>(loc, name);
    };
    auto numI64 = [&](int64_t v) -> TExprPtr {
        auto r = NQumir::MakeIntrusive<TNumberExpr>(loc, v, types);
        r->Type = types.MakeInteger();
        return r;
    };
    auto var = [&](const std::string& name, TTypePtr type) -> TExprPtr {
        return NQumir::MakeIntrusive<TVarStmt>(loc, name, std::move(type));
    };
    auto assign = [&](const std::string& name, TExprPtr value) -> TExprPtr {
        return NQumir::MakeIntrusive<TAssignExpr>(loc, name, std::move(value));
    };
    auto cast = [&](TExprPtr e, TTypePtr t) -> TExprPtr {
        return NQumir::MakeIntrusive<TCastExpr>(loc, std::move(e), std::move(t));
    };

    auto i64Type = types.MakeInteger();
    auto u8Type = types.MakeInteger(TIntegerType::U8);
    auto ptrU8Type = types.MakePointer(u8Type);
    auto ptrPtrU8Type = types.MakePointer(ptrU8Type);

    // Kernels carry nullable values as qumirdb.oz's Nullable[T] struct so the .oz
    // operators apply; on output the struct is split back into a data buffer (Value)
    // and a validity mask (Valid).
    auto nullableType = [&](const TTypePtr& valueType) {
        return MakeNullableType(types, valueType);
    };
    auto field = [&](const std::string& name, const std::string& f) -> TExprPtr {
        return NQumir::MakeIntrusive<TFieldAccessExpr>(loc, ident(name), f);
    };

    // Collect column names referenced in computed expressions before substitution.
    std::unordered_set<std::string> referencedCols;
    {
        std::function<void(const TExprPtr&)> collect = [&](const TExprPtr& e) {
            if (!e) return;
            if (auto id = TMaybeNode<TIdentExpr>(e)) {
                referencedCols.insert(id.Cast()->Name);
                return;
            }
            for (const auto& child : e->Children()) collect(child);
        };
        for (const auto& expr : computedExprs) collect(expr);
    }

    // Value-variable naming, identical to the filter kernel.
    std::unordered_map<std::string, std::string> values;
    for (const auto& [name, type] : inputType.Fields) {
        const auto valueName = ColumnValueName(fieldIndices.at(name));
        values.emplace(name, valueName);
    }
    for (auto& expr : computedExprs) {
        BindColumnRefs(types, expr, values);
    }

    auto rowSetRefType = types.MakeReference(rowSetType);
    // `__arena__` is the string-concat scratch arena (opaque TStringArena*). It is
    // always passed even when unused; qdb_string_concat(__arena__, ...) references it.
    auto ptrI8Type = types.MakePointer(
        types.MakeInteger(TIntegerType::I8));
    auto ptrPtrI8Type = types.MakePointer(ptrI8Type);
    std::vector<TParam> params = {
        NQumir::MakeIntrusive<TVarStmt>(loc, "rowSet", rowSetRefType),
        NQumir::MakeIntrusive<TVarStmt>(loc, "out", ptrPtrU8Type),
        NQumir::MakeIntrusive<TVarStmt>(loc, "__arena__", ptrI8Type),
        NQumir::MakeIntrusive<TVarStmt>(loc, "__regexes__", ptrPtrI8Type),
        NQumir::MakeIntrusive<TVarStmt>(loc, "__input_selection__", ptrU8Type),
        NQumir::MakeIntrusive<TVarStmt>(loc, "__tables__", ptrPtrU8Type),
    };
    // project_entry passes these on to project_rows, which runs the loops and
    // takes the output buffers as parameters of their own.
    std::vector<TParam> rowsParams;
    std::vector<TExprPtr> rowsArgs;
    for (const auto& param : params) {
        if (param->Name != "out") {
            rowsParams.push_back(NQumir::MakeIntrusive<TVarStmt>(loc, param->Name, param->Type));
            rowsArgs.push_back(ident(param->Name));
        }
    }

    std::vector<TExprPtr> bodyStmts;
    auto identRowSet = ident("rowSet");
    auto fieldOf = [&](const std::string& name) {
        return NQumir::MakeIntrusive<TFieldAccessExpr>(loc, identRowSet, name);
    };
    bodyStmts.push_back(var("n", i64Type));
    bodyStmts.push_back(assign("n", fieldOf("RowCount")));

    auto ptrColumnType = ColumnPointerType(types, columnType, rowSetType);
    auto columnValueType = PointerPointeeOr(types, ptrColumnType, columnType);
    bodyStmts.push_back(var("cols", ptrColumnType));
    bodyStmts.push_back(assign("cols", fieldOf("Columns")));

    // Bind + materialize only columns referenced in computed expressions.
    std::vector<TExprPtr> loopSetup;
    for (const auto& [name, type] : inputType.Fields) {
        if (!referencedCols.contains(name)) {
            continue;
        }
        const int32_t idx = fieldIndices.at(name);
        auto colElem = NQumir::MakeIntrusive<TIndexExpr>(loc, ident("cols"), numI64(idx));
        const auto binding = ColumnBindingName(idx);
        bodyStmts.push_back(var(binding, columnValueType));
        bodyStmts.push_back(assign(binding, colElem));
        auto materialized = BuildColumnValueAst(types, binding, "i", binding + "_proj", type, stringViewType);
        loopSetup.insert(loopSetup.end(),
            std::make_move_iterator(materialized.Setup.begin()),
            std::make_move_iterator(materialized.Setup.end()));
        const std::string valueName = values.at(name);
        if (IsNullableType(type)) {
            // Bind the column as a Nullable[T] struct so nullable operators apply.
            loopSetup.push_back(var(valueName, nullableType(materialized.ValueType)));
            loopSetup.push_back(assign(valueName, BuildNullableStruct(
                types, std::move(materialized.Value), std::move(materialized.IsValid),
                materialized.ValueType)));
        } else {
            loopSetup.push_back(var(valueName, materialized.ValueType));
            loopSetup.push_back(assign(valueName, std::move(materialized.Value)));
        }
    }

    // A struct-valued expression still occupies one entry in computedExprs, but
    // each field has its own physical output buffer.
    std::vector<TTypePtr> outputTypes;
    for (const auto& type : computedTypes) {
        if (const auto* structType = RecordFields(type)) {
            for (const auto& [_, fieldType] : structType->Fields) {
                outputTypes.push_back(fieldType);
            }
        } else {
            outputTypes.push_back(type);
        }
    }

    // Data buffers live at out[k]; validity masks for nullable columns at
    // out[numComputed + k]. As parameters they do not alias (oz's rule for
    // pointer parameters), so the loop needs no runtime overlap checks.
    const size_t numComputed = outputTypes.size();
    auto passBuffer = [&](const std::string& name, TTypePtr type, size_t slot) {
        const std::string param = name + "_buffer";
        rowsParams.push_back(NQumir::MakeIntrusive<TVarStmt>(loc, param, ptrU8Type));
        rowsArgs.push_back(NOz::Index("out", numI64(int64_t(slot))));
        bodyStmts.push_back(var(name, type));
        bodyStmts.push_back(assign(name, cast(ident(param), type)));
    };
    for (size_t k = 0; k < numComputed; ++k) {
        const bool nullable = IsNullableType(outputTypes[k]);
        auto valueType = nullable ? UnwrapNullableType(outputTypes[k]) : outputTypes[k];
        passBuffer("out_" + std::to_string(k),
            types.MakePointer(ColumnBufferElementType(types, valueType)), k);
        if (nullable) {
            passBuffer("out_mask_" + std::to_string(k), ptrU8Type, numComputed + k);
        }
    }

    for (auto& stmt : DictTablesRead(types, tables)) {
        bodyStmts.push_back(std::move(stmt));
    }
    size_t outputIndex = 0;
    auto emitOutput = [&](TExprPtr value, const TTypePtr& type) {
        const size_t k = outputIndex++;
        auto emitValue = [&](TExprPtr result) {
            const auto valueType = UnwrapNullableType(type);
            if (TMaybeType<TBoolType>(UnwrapNamedValueType(valueType))) {
                loopSetup.push_back(NQumir::MakeIntrusive<TCallExpr>(loc,
                    ident("qdb_bitmap_set_valid"),
                    std::vector<TExprPtr>{ident("out_" + std::to_string(k)),
                        ident("i"), cast(std::move(result), valueType)}));
            } else {
                loopSetup.push_back(NQumir::MakeIntrusive<TArrayAssignExpr>(loc,
                    "out_" + std::to_string(k), std::vector<TExprPtr>{ident("i")},
                    cast(std::move(result), valueType)));
            }
        };
        if (IsNullableType(type)) {
            // Split the Nullable[T] result: Value -> data buffer, Valid -> mask.
            auto nt = nullableType(UnwrapNullableType(type));
            const std::string rName = "r_" + std::to_string(k);
            loopSetup.push_back(var(rName, nt));
            loopSetup.push_back(assign(rName, std::move(value)));
            emitValue(field(rName, "Value"));
            loopSetup.push_back(NQumir::MakeIntrusive<TCallExpr>(loc,
                ident("qdb_bitmap_set_valid"),
                std::vector<TExprPtr>{ident("out_mask_" + std::to_string(k)),
                    ident("i"), field(rName, "Valid")}));
        } else {
            emitValue(std::move(value));
        }
    };
    // The columns run in order, so a later column may read a local bound for an earlier
    // one: EvaluateRepeatsOnce puts the bindings between them, and they go into the loop body.
    TExprPtr columns = NOz::Block(std::move(computedExprs));
    EvaluateRepeatsOnce(columns);
    size_t column = 0;
    for (auto& expr : TMaybeNode<TBlockExpr>(columns).Cast()->Stmts) {
        if (TMaybeNode<TVarStmt>(expr)) {
            loopSetup.push_back(std::move(expr));
            continue;
        }
        const size_t k = column++;
        const auto* structType = RecordFields(computedTypes[k]);
        if (!structType) {
            emitOutput(std::move(expr), computedTypes[k]);
            continue;
        }

        const std::string resultName = "project_result_" + std::to_string(k);
        loopSetup.push_back(var(resultName, computedTypes[k]));
        loopSetup.push_back(assign(resultName, std::move(expr)));
        for (const auto& [fieldName, fieldType] : structType->Fields) {
            emitOutput(field(resultName, fieldName), fieldType);
        }
    }
    // Null evaluates every row; otherwise only the rows the mask selects, so that
    // the errors of a deferred first pass are raised for the output rows alone.
    bodyStmts.push_back(SelectedRowsLoopAst(types, "i", "n", "__input_selection__",
        NQumir::MakeIntrusive<TBlockExpr>(loc, std::move(loopSetup))));

    auto rows = NQumir::MakeIntrusive<TFunDecl>(loc, "project_rows",
        std::vector<TGenericParam>{}, std::move(rowsParams),
        NQumir::MakeIntrusive<TBlockExpr>(loc, std::move(bodyStmts)), types.Make<TVoidType>());
    auto entry = NQumir::MakeIntrusive<TFunDecl>(loc, "project_entry",
        std::vector<TGenericParam>{}, std::move(params),
        NQumir::MakeIntrusive<TBlockExpr>(loc,
            std::vector<TExprPtr>{NOz::Call("project_rows", std::move(rowsArgs))}),
        types.Make<TVoidType>());

    std::vector<TExprPtr> program{std::move(rows), std::move(entry)};
    if (!tables.empty()) {
        program.push_back(GenDictTablesAst(types, "project_tables", tables, fieldIndices, columnType, rowSetType));
    }
    return NQumir::MakeIntrusive<TBlockExpr>(loc, std::move(program));
}

TAggReducerLayout BuildAggReducerLayout(
    const std::vector<std::string>& funcs,
    const std::vector<TAggArg>& args)
{
    TAggReducerLayout layout;
    layout.Reducers.reserve(funcs.size());
    int nextBufIdx = 0;
    for (size_t i = 0; i < funcs.size(); ++i) {
        TAggReducerInfo info;
        info.Func = funcs[i];
        const TAggArg& arg = args[i];
        info.HasArg = arg.ColumnIndex >= 0;
        info.ArgColumnIndex = arg.ColumnIndex;
        info.NeedsValidity = arg.IsNullable && info.HasArg;
        const bool isAggFunc =
            info.Func == "sum" || info.Func == "min" || info.Func == "max";
        info.ValueKind = info.HasArg && isAggFunc
            ? arg.ValueKind
            : EAggValueKind::Int64;
        info.ValueBufIdx = nextBufIdx++;
        if (info.IsBinInt() || info.IsString()) {
            info.ExtraBufIdx = nextBufIdx++;
        }
        info.IsNullableOutput = info.NeedsValidity && isAggFunc;
        if (info.IsNullableOutput) {
            info.ValidBufIdx = nextBufIdx++;
        }
        layout.Reducers.push_back(std::move(info));
    }
    layout.NumAggBuffers = static_cast<size_t>(nextBufIdx);
    return layout;
}

std::optional<TAggRowLayout> BuildAggRowLayout(
    const TAggregateKeyDescriptor& key,
    const TAggReducerLayout& layout)
{
    // A string key is a fixed-width handle in the row, with its bytes in the
    // owned arena; a string reducer's state is not.
    if (HasStringReducer(layout)) {
        return std::nullopt;
    }
    TAggRowLayout rows;
    rows.KeyAlignment = std::max<int64_t>(8, static_cast<int64_t>(key.Alignment));
    const auto alignment = static_cast<size_t>(rows.KeyAlignment);
    rows.KeyOffset = static_cast<int64_t>(AlignUp(8, alignment));
    rows.KeyStride = static_cast<int64_t>(AlignUp(key.Size, alignment));
    rows.StateOffset = rows.KeyOffset + rows.KeyStride;
    rows.RowBytes = static_cast<int64_t>(AlignUp(
        static_cast<size_t>(rows.StateOffset) + 8 * layout.NumAggBuffers, alignment));
    return rows;
}

namespace {

// Rows of a batch that one find-or-insert of the row layout takes at a time.
// A chunk bounds the lookup scratch, and the groups it touches are still in
// the cache when its last pass applies the values to them.
constexpr int64_t AggRowChunkRows = 2048;
// Rows per arena block of the row layout, as in the row join table.
constexpr int64_t AggRowBlockRows = 16384;

// The per-row parts of the aggregate update, shared by the swiss loop of
// aggregate_dispatch and the passes of agg_rows_update. Each call builds new AST
// nodes, so a part can be placed in both functions.
class TAggregateUpdateAst {
public:
    TAggregateUpdateAst(
        NQumir::NAst::TTypeFactory& types,
        const NQumir::NAst::TStructType& inputType,
        const TAggregateKeyDescriptor& key,
        const TAggReducerLayout& layout,
        const NQumir::NAst::TTypePtr& columnType,
        const NQumir::NAst::TTypePtr& rowSetType,
        bool hasPrecomputedHash)
        : Types_(types)
        , Key_(key)
        , Layout_(layout)
        , PtrColumnType_(ColumnPointerType(Types_, columnType, rowSetType))
        , ColumnValueType_(PointerPointeeOr(Types_, PtrColumnType_, columnType))
        , StringViewType_(FindStringViewType(key.LookupType))
        , HasPrecomputedHash_(hasPrecomputedHash)
    {
        using namespace NQumir::NAst;
        if (!StringViewType_ && HasStringReducer(layout)) {
            StringViewType_ = QumirDbNamedType(Types_, "StringView");
        }
        // Each argument column is read at most once per row. Count-only
        // arguments need no value; nullable ones read only their validity.
        for (const auto& r : layout.Reducers) {
            if (r.ArgColumnIndex < 0 || ArgColumns_.contains(r.ArgColumnIndex)) {
                continue;
            }
            const int32_t idx = r.ArgColumnIndex;
            TArgColumn ac;
            ac.Type = inputType.Fields[idx].second;
            ac.NeedValue = std::ranges::any_of(layout.Reducers,
                [&](const auto& candidate) {
                    return candidate.ArgColumnIndex == idx &&
                        candidate.Func != "count";
                });
            const auto valueType = UnwrapNullableType(ac.Type);
            if (IsBinIntValueType(valueType)) {
                ac.ValueKind = EAggValueKind::BinInt;
            } else if (IsDictStringValueType(valueType)) {
                ac.ValueKind = EAggValueKind::String;
            } else if (TMaybeType<TFloatType>(UnwrapNamedValueType(valueType))) {
                ac.ValueKind = EAggValueKind::Float64;
            } else if (TMaybeType<TStringType>(UnwrapNamedValueType(valueType))) {
                ac.ValueKind = EAggValueKind::String;
            } else if (TMaybeType<TBoolType>(UnwrapNamedValueType(valueType))) {
                ac.ValueKind = EAggValueKind::Bool;
            }
            ac.Nullable = IsNullableType(ac.Type);
            // A string is variable-width and a bool bit-packed: neither is indexed.
            const bool packed = ac.ValueKind == EAggValueKind::String ||
                ac.ValueKind == EAggValueKind::Bool;
            ac.Materialized = ac.Nullable || (ac.NeedValue && packed);
            ArgColumns_.emplace(idx, std::move(ac));
        }
    }

    // The batch row count, selection and the columns the update reads.
    std::vector<NQumir::NAst::TExprPtr> Prologue() const {
        using namespace NQumir::NAst;
        auto u8Type = Types_.MakeInteger(TIntegerType::U8);
        auto u64Type = Types_.MakeInteger(TIntegerType::U64);
        std::vector<TExprPtr> stmts;
        auto bind = [&](const std::string& name, TTypePtr type, TExprPtr value) {
            stmts.push_back(NOz::Var(name, std::move(type)));
            stmts.push_back(NOz::Assign(name, std::move(value)));
        };
        bind("n", I64(), NOz::Field("batch", "RowCount"));
        bind("selection", Types_.MakePointer(u8Type),
            NOz::Field("batch", "Selection"));
        bind("cols", PtrColumnType_, NOz::Field("batch", "Columns"));
        if (HasPrecomputedHash_) {
            bind("hash_ptr", Types_.MakePointer(u64Type),
                NOz::Field("batch", "Hash"));
        }
        for (size_t fieldIndex = 0; fieldIndex < Key_.Fields.size(); ++fieldIndex) {
            bind("key_column_" + std::to_string(fieldIndex), ColumnValueType_,
                ColumnAt(Key_.Fields[fieldIndex].ColumnIndex));
        }
        for (const auto& [idx, ac] : ArgColumns_) {
            if (ac.Materialized) {
                bind("arg_column_" + std::to_string(idx), ColumnValueType_, ColumnAt(idx));
            } else if (ac.NeedValue) {
                auto ptrValType = Types_.MakePointer(
                    AggregateStorageType(Types_, UnwrapNullableType(ac.Type)));
                bind("values_" + std::to_string(idx), ptrValType, NOz::Cast(
                    NOz::Cast(NOz::Field(ColumnAt(idx), "Data"), I64()), ptrValType));
            }
        }
        bind("selection_is_null", Types_.Make<TBoolType>(),
            NOz::Bin(TOperator("=="), NOz::Cast(NOz::Ident("selection"), I64()),
                NOz::TypedInt(Types_, 0, I64())));
        return stmts;
    }

    NQumir::NAst::TExprPtr Selected(const std::string& row) const {
        using namespace NQumir::NAst;
        auto u8Type = Types_.MakeInteger(TIntegerType::U8);
        return NOz::Bin(TOperator("||"), NOz::Ident("selection_is_null"),
            NOz::Bin(TOperator("!="), NOz::Index("selection", NOz::Ident(row)),
                NOz::TypedInt(Types_, 0, u8Type)));
    }

    // key_value and hash_value of batch row `row`.
    std::vector<NQumir::NAst::TExprPtr> Key(const std::string& row) const {
        using namespace NQumir::NAst;
        NQumir::TLocation loc{};
        auto u64Type = Types_.MakeInteger(TIntegerType::U64);
        std::vector<TExprPtr> stmts;
        std::vector<TColumnValueAst> keyFields;
        keyFields.reserve(Key_.Fields.size());
        for (size_t fieldIndex = 0; fieldIndex < Key_.Fields.size(); ++fieldIndex) {
            const auto& keyField = Key_.Fields[fieldIndex];
            auto logicalType = KeyColumnType(
                Types_, keyField.LookupType, keyField.Type, keyField.IsNullable);
            keyFields.push_back(BuildColumnValueAst(
                Types_, "key_column_" + std::to_string(fieldIndex), row,
                "key_value_" + std::to_string(fieldIndex),
                std::move(logicalType), StringViewType_));
            stmts.insert(stmts.end(),
                std::make_move_iterator(keyFields.back().Setup.begin()),
                std::make_move_iterator(keyFields.back().Setup.end()));
        }
        auto namedKey = TMaybeType<TNamedType>(Key_.LookupType);
        auto keyStruct = namedKey
            ? TMaybeType<TStructType>(namedKey.Cast()->UnderlyingType())
            : TMaybeType<TStructType>(Key_.LookupType);
        if (!keyStruct) {
            throw std::logic_error(
                "GenGenericAggregateDispatchAst: key must be a struct");
        }
        std::vector<TExprPtr> fields;
        fields.reserve(keyStruct.Cast()->Fields.size());
        for (const auto& [fieldName, fieldType] : keyStruct.Cast()->Fields) {
            const bool validity = fieldName.starts_with("valid_");
            const std::string_view prefix = validity ? "valid_" : "key_";
            if (!fieldName.starts_with(prefix)) {
                throw std::logic_error(
                    "GenGenericAggregateDispatchAst: unexpected key field '" +
                    fieldName + "'");
            }
            const size_t fieldIndex = std::stoull(fieldName.substr(prefix.size()));
            if (fieldIndex >= Key_.Fields.size()) {
                throw std::logic_error(
                    "GenGenericAggregateDispatchAst: invalid key field '" +
                    fieldName + "'");
            }
            fields.push_back(validity
                ? keyFields[fieldIndex].IsValid
                : keyFields[fieldIndex].Value);
        }
        stmts.push_back(NOz::Var("key_value", Key_.LookupType));
        stmts.push_back(NOz::Assign("key_value", NQumir::MakeIntrusive<TStructConstructExpr>(
            loc, Key_.LookupType, std::move(fields))));
        stmts.push_back(NOz::Var("hash_value", u64Type));
        auto computed = NOz::Cast(NOz::Call("rh_hash", {NOz::Ident("key_value")}), u64Type);
        if (HasPrecomputedHash_) {
            // hash_ptr is only guaranteed non-null when the shuffle upstream
            // produced a single-batch (view) output; the rarer multi-batch
            // gather path leaves it null, so fall back to rh_hash per row.
            stmts.push_back(NOz::If(
                NOz::Bin(TOperator("!="), NOz::Cast(NOz::Ident("hash_ptr"), I64()),
                    NOz::TypedInt(Types_, 0, I64())),
                NOz::Block({NOz::Assign("hash_value",
                    NOz::Index("hash_ptr", NOz::Ident(row)))}),
                NOz::Block({NOz::Assign("hash_value", std::move(computed))})));
        } else {
            stmts.push_back(NOz::Assign("hash_value", std::move(computed)));
        }
        return stmts;
    }

    // arg_val_<c> and arg_valid_<c> of batch row `row`. Scalar integers and
    // floats are carried as i64 bits, booleans as 0/1; BinInt stays typed.
    std::vector<NQumir::NAst::TExprPtr> Arguments(const std::string& row) const {
        using namespace NQumir::NAst;
        NQumir::TLocation loc{};
        auto boolType = Types_.Make<TBoolType>();
        std::vector<TExprPtr> stmts;
        for (const auto& [idx, ac] : ArgColumns_) {
            std::optional<TColumnValueAst> mat;
            if (ac.Materialized) {
                mat = BuildColumnValueAst(
                    Types_, "arg_column_" + std::to_string(idx), row,
                    "arg_value_" + std::to_string(idx), ac.Type,
                    StringViewType_, ac.NeedValue);
                stmts.insert(stmts.end(),
                    std::make_move_iterator(mat->Setup.begin()),
                    std::make_move_iterator(mat->Setup.end()));
            }
            const std::string validName = "arg_valid_" + std::to_string(idx);
            if (!ac.NeedValue) {
                if (ac.Nullable) {
                    stmts.push_back(NOz::Var(validName, boolType));
                    stmts.push_back(NOz::Assign(validName, mat->IsValid));
                }
                continue;
            }
            // One float state kind: an f32 argument is widened to f64 before the bitcast.
            auto floatBits = [&](TExprPtr value) -> TExprPtr {
                auto floating = TMaybeType<TFloatType>(UnwrapNamedValueType(UnwrapNullableType(ac.Type)));
                if (floating && floating.Cast()->BitWidth() == 32) {
                    value = NOz::Cast(std::move(value), Types_.MakeFloat());
                }
                return NQumir::MakeIntrusive<TBitcastExpr>(loc, std::move(value), I64());
            };
            TExprPtr valExpr;
            if (mat) {
                if (IsDictStringType(ac.Type)) {
                    valExpr = NOz::Call("qdb_dict_view", {mat->Value});
                } else if (ac.ValueKind == EAggValueKind::BinInt ||
                    ac.ValueKind == EAggValueKind::String) {
                    valExpr = mat->Value;
                } else if (ac.ValueKind == EAggValueKind::Float64) {
                    valExpr = floatBits(mat->Value);
                } else if (ac.ValueKind == EAggValueKind::Bool) {
                    // Not a cast: an integer cast sign-extends TRUE to -1.
                    valExpr = NOz::If(mat->Value, NOz::TypedInt(Types_, 1, I64()), NOz::TypedInt(Types_, 0, I64()));
                } else {
                    valExpr = NOz::Cast(mat->Value, I64());
                }
            } else {
                auto cell = NOz::Index("values_" + std::to_string(idx), NOz::Ident(row));
                if (ac.ValueKind == EAggValueKind::BinInt) {
                    valExpr = std::move(cell);
                } else if (ac.ValueKind == EAggValueKind::Float64) {
                    valExpr = floatBits(std::move(cell));
                } else {
                    valExpr = NOz::Cast(std::move(cell), I64());
                }
            }
            auto argType = ac.ValueKind == EAggValueKind::BinInt
                ? BinIntStorageType(Types_)
                : (ac.ValueKind == EAggValueKind::String
                    ? AsNamed(Types_, "StringView", StringViewType_)
                    : I64());
            const std::string vname = "arg_val_" + std::to_string(idx);
            stmts.push_back(NOz::Var(vname, argType));
            stmts.push_back(NOz::Assign(vname, std::move(valExpr)));
            if (ac.Nullable) {
                stmts.push_back(NOz::Var(validName, boolType));
                stmts.push_back(NOz::Assign(validName, mat->IsValid));
            }
        }
        return stmts;
    }

    // Applies the arguments to the states at state_slot of the state buffers,
    // `buffer(i)` being AggBuffers slot i; is_new is non-zero for a new group.
    // A failing string reducer returns -1 from the enclosing function.
    std::vector<NQumir::NAst::TExprPtr> Reducers(
        const std::function<NQumir::NAst::TExprPtr(int)>& buffer) const
    {
        using namespace NQumir::NAst;
        auto ptrI64Type = Types_.MakePointer(I64());
        auto numI64 = [&](int64_t value) { return NOz::TypedInt(Types_, value, I64()); };
        auto binary = [&](const char* op, TExprPtr left, TExprPtr right) {
            return NOz::Bin(TOperator(op), std::move(left), std::move(right));
        };
        auto slotIndex = [&](const std::string& buf) {
            return NOz::Index(buf, NOz::Ident("state_slot"));
        };
        auto isNew = [&]() {
            return binary("!=", NOz::Ident("is_new"), numI64(0));
        };
        auto failure = [&]() {
            return NOz::Block({NOz::Return(numI64(-1))});
        };
        std::vector<TExprPtr> stmts;
        auto bindBuffer = [&](const std::string& name, int index) {
            stmts.push_back(NOz::Var(name, ptrI64Type));
            stmts.push_back(NOz::Assign(name, buffer(index)));
        };
        for (size_t ri = 0; ri < Layout_.Reducers.size(); ++ri) {
            const auto& info = Layout_.Reducers[ri];
            const std::string bufName = "buf_" + std::to_string(ri);
            const std::string reduceName = "reduce_" + std::to_string(ri);
            const std::string validBufName = "validbuf_" + std::to_string(ri);
            bindBuffer(bufName, info.ValueBufIdx);
            std::string hiBufName;
            if (info.IsBinInt() || info.IsString()) {
                hiBufName = "hibuf_" + std::to_string(ri);
                bindBuffer(hiBufName, info.ExtraBufIdx);
            }
            auto valueI = [&]() -> TExprPtr {
                if (info.Func == "count") {
                    return numI64(0);
                }
                if (!info.HasArg) {
                    return numI64(0);
                }
                auto value = NOz::Ident("arg_val_" + std::to_string(info.ArgColumnIndex));
                // A sum over a decimal stored in i64 accumulates in i128.
                if (info.IsBinInt() &&
                    ArgColumns_.at(info.ArgColumnIndex).ValueKind != EAggValueKind::BinInt)
                {
                    return NOz::Call("qdb_decimal_from_unscaled", {std::move(value)});
                }
                return value;
            };
            auto validI = [&]() -> TExprPtr {
                return info.NeedsValidity && ArgColumns_.at(info.ArgColumnIndex).Nullable
                    ? NOz::Ident("arg_valid_" + std::to_string(info.ArgColumnIndex))
                    : NOz::Bool(Types_, true);
            };
            if (info.IsString()) {
                auto invoke = [&](TExprPtr seed) -> TExprPtr {
                    return NOz::Call("agg_string_reduce", {
                        NOz::Ident(bufName), NOz::Ident(hiBufName), NOz::Ident("state_slot"),
                        valueI(), NOz::Bool(Types_, info.Func == "min"), std::move(seed)});
                };
                if (!info.NeedsValidity) {
                    stmts.push_back(NOz::If(
                        NOz::Unary(TOperator("!"), invoke(isNew())), failure()));
                    continue;
                }
                bindBuffer(validBufName, info.ValidBufIdx);
                stmts.push_back(NOz::If(validI(), NOz::Block({
                    NOz::If(NOz::Unary(TOperator("!"),
                            invoke(binary("==", slotIndex(validBufName), numI64(0)))),
                        failure()),
                    NOz::ArrayAssign(validBufName, NOz::Ident("state_slot"),
                        binary("+", slotIndex(validBufName), numI64(1))),
                })));
                continue;
            }
            if (info.IsBinInt()) {
                if (!info.NeedsValidity) {
                    stmts.push_back(NOz::Call(reduceName, {
                        NOz::Ident(bufName), NOz::Ident(hiBufName), NOz::Ident("state_slot"),
                        valueI(), isNew()}));
                    continue;
                }
                bindBuffer(validBufName, info.ValidBufIdx);
                stmts.push_back(NOz::Call(reduceName, {
                    NOz::Ident(bufName), NOz::Ident(hiBufName), NOz::Ident("state_slot"),
                    NOz::Ident(validBufName), valueI(), validI()}));
                continue;
            }
            if (!info.NeedsValidity) {
                stmts.push_back(NOz::ArrayAssign(bufName, NOz::Ident("state_slot"),
                    NOz::Call(reduceName, {slotIndex(bufName), valueI(), isNew()})));
            } else if (info.Func == "count") {
                stmts.push_back(NOz::Call(reduceName,
                    {NOz::Ident(bufName), NOz::Ident("state_slot"), validI()}));
            } else {
                bindBuffer(validBufName, info.ValidBufIdx);
                stmts.push_back(NOz::Call(reduceName, {NOz::Ident(bufName),
                    NOz::Ident(validBufName), NOz::Ident("state_slot"), valueI(), validI()}));
            }
        }
        return stmts;
    }

private:
    struct TArgColumn {
        NQumir::NAst::TTypePtr Type = nullptr;
        EAggValueKind ValueKind = EAggValueKind::Int64;
        bool Nullable = false;
        bool NeedValue = false;
        // Read through BuildColumnValueAst: a nullable or packed column.
        bool Materialized = false;
    };

    NQumir::NAst::TTypePtr I64() const {
        return Types_.MakeInteger();
    }

    NQumir::NAst::TExprPtr ColumnAt(int32_t index) const {
        return NOz::Index("cols", NOz::TypedInt(Types_, index, I64()));
    }

    NQumir::NAst::TTypeFactory& Types_;
    const TAggregateKeyDescriptor& Key_;
    const TAggReducerLayout& Layout_;
    NQumir::NAst::TTypePtr PtrColumnType_ = nullptr;
    NQumir::NAst::TTypePtr ColumnValueType_ = nullptr;
    NQumir::NAst::TTypePtr StringViewType_ = nullptr;
    bool HasPrecomputedHash_ = false;
    std::map<int32_t, TArgColumn> ArgColumns_;
};

// A pointer to state word `word` of the group row `rowVar` (tagged as in
// agr_find_or_insert: the caller masks bit 0 off first).
NQumir::NAst::TExprPtr RowStateWord(
    NQumir::NAst::TTypeFactory& types,
    const std::string& rowVar, const TAggRowLayout& rows, int word)
{
    using namespace NQumir::NAst;
    auto i64Type = types.MakeInteger();
    return NOz::Cast(
        NOz::Add(NOz::Cast(NOz::Ident(rowVar), i64Type),
            NOz::TypedInt(types, rows.StateOffset + 8 * static_cast<int64_t>(word), i64Type)),
        types.MakePointer(i64Type));
}

} // namespace

NQumir::NAst::TExprPtr GenGenericAggregateDispatchAst(
    NQumir::NAst::TTypeFactory& types,
    const NQumir::NAst::TStructType& inputType,
    const TAggregateKeyDescriptor& key,
    const TAggReducerLayout& layout,
    NQumir::NAst::TTypePtr columnType,
    NQumir::NAst::TTypePtr rowSetType,
    NQumir::NAst::TTypePtr hashTableType,
    bool hasPrecomputedHash,
    const std::vector<int64_t>& emptyInputGroups,
    const std::optional<TAggRowLayout>& rows)
{
    using namespace NQumir::NAst;
    NQumir::TLocation loc{};

    auto i64Type = types.MakeInteger();
    auto u64Type = types.MakeInteger(TIntegerType::U64);
    auto ptrI64Type = types.MakePointer(i64Type);
    auto ptrStoredKeyType = types.MakePointer(key.StoredType);

    auto ident = [&](const std::string& name) -> TExprPtr {
        return NQumir::MakeIntrusive<TIdentExpr>(loc, name);
    };
    auto number = [&](int64_t value, TTypePtr type) -> TExprPtr {
        auto result = NQumir::MakeIntrusive<TNumberExpr>(loc, value, types);
        result->Type = std::move(type);
        return result;
    };
    auto numI64 = [&](int64_t value) { return number(value, i64Type); };
    auto binary = [&](const char* op, TExprPtr left, TExprPtr right) -> TExprPtr {
        return NQumir::MakeIntrusive<TBinaryExpr>(
            loc, TOperator(op), std::move(left), std::move(right));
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

    auto hashTableRefType = types.MakeReference(
        AsNamed(types, "HashTable", hashTableType));
    auto rowSetRefType = types.MakeReference(
        AsNamed(types, "TRowSet", rowSetType));
    std::vector<TParam> params = {
        NQumir::MakeIntrusive<TVarStmt>(loc, "ht", hashTableRefType),
        NQumir::MakeIntrusive<TVarStmt>(loc, "batch", rowSetRefType),
        NQumir::MakeIntrusive<TVarStmt>(loc, "arg", i64Type),
        NQumir::MakeIntrusive<TVarStmt>(loc, "op", i64Type),
    };

    const TAggregateUpdateAst row(
        types, inputType, key, layout, columnType, rowSetType, hasPrecomputedHash);
    // An aggregate without keys has one group, which init seeds.
    const bool keyless = key.Fields.empty();
    std::vector<TExprPtr> update;
    if (rows) {
        update.push_back(NOz::If(call("agr_active", {ident("ht")}), block({
            NOz::Return(call("agg_rows_update", {ident("ht"), ident("batch"), numI64(0)})),
        })));
    }
    for (auto& stmt : row.Prologue()) {
        update.push_back(std::move(stmt));
    }
    update.push_back(var("state_slot", i64Type));
    update.push_back(assign("state_slot", numI64(-1)));
    update.push_back(var("is_new", i64Type));
    update.push_back(assign("is_new", numI64(0)));
    update.push_back(var("stored_witness", key.StoredType));
    update.push_back(assign("stored_witness", ZeroValueExpr(types, key.StoredType)));
    update.push_back(var("i", i64Type));
    update.push_back(assign("i", numI64(0)));

    // Scalar states live at the probe slot; string reducers retain their dense
    // ownership buffers. This policy must match aggregate finalization.
    const std::string upsertName = HasStringReducer(layout)
        ? "aht_upsert_dual"
        : "aht_upsert_aggregate";
    std::vector<TExprPtr> process;
    std::vector<TExprPtr> validBody;
    auto checkSlot = [&]() {
        return NQumir::MakeIntrusive<TIfExpr>(loc,
            binary("<", ident("state_slot"), numI64(0)),
            block({NQumir::MakeIntrusive<TReturnExpr>(loc, numI64(-1))}), nullptr);
    };
    if (keyless) {
        // The batch finds the slot of the one group once; no row is hashed.
        update.push_back(var("keyless_key", key.LookupType));
        update.push_back(assign("keyless_key", NQumir::MakeIntrusive<TStructConstructExpr>(
            loc, key.LookupType, std::vector<TExprPtr>{})));
        update.push_back(assign("state_slot", call(upsertName, {
            ident("ht"),
            ident("keyless_key"),
            ident("stored_witness"),
            ident("is_new"),
            cast(call("rh_hash", {ident("keyless_key")}), u64Type),
        })));
        update.push_back(checkSlot());
    } else {
        process = row.Key("i");
        validBody.push_back(assign("state_slot", call(upsertName, {
            ident("ht"),
            ident("key_value"),
            ident("stored_witness"),
            ident("is_new"),
            ident("hash_value"),
        })));
        if (rows) {
            // The table moves to the row layout instead of growing; the rest of
            // the batch, this row included, goes there.
            validBody.push_back(NOz::If(binary("==", ident("state_slot"), numI64(-2)), block({
                NOz::If(NOz::Unary(TOperator("!"), call("agr_from_swiss", {
                        ident("ht"),
                        numI64(rows->KeyOffset),
                        numI64(rows->StateOffset),
                        numI64(rows->RowBytes),
                        numI64(AggRowBlockRows),
                        cast(numI64(0), ptrStoredKeyType),
                    })),
                    block({NOz::Return(numI64(-1))})),
                NOz::Return(call("agg_rows_update", {ident("ht"), ident("batch"), ident("i")})),
            })));
        }
        validBody.push_back(checkSlot());
    }
    for (auto& stmt : row.Arguments("i")) {
        process.push_back(std::move(stmt));
    }
    auto ptrPtrI64Type = types.MakePointer(ptrI64Type);
    validBody.push_back(var("agg_buffers", ptrPtrI64Type));
    validBody.push_back(assign("agg_buffers", field("ht", "AggBuffers")));
    for (auto& stmt : row.Reducers([&](int index) {
             return NQumir::MakeIntrusive<TIndexExpr>(loc, ident("agg_buffers"), numI64(index));
         }))
    {
        validBody.push_back(std::move(stmt));
    }
    process.push_back(block(std::move(validBody)));
    auto loop = block({
        NQumir::MakeIntrusive<TIfExpr>(loc, row.Selected("i"), block(std::move(process)), nullptr),
        assign("i", binary("+", ident("i"), numI64(1))),
    });
    update.push_back(NQumir::MakeIntrusive<TWhileStmtExpr>(
        loc, binary("<", ident("i"), ident("n")), std::move(loop)));
    update.push_back(numI64(0));

    // The inits return 1 on success (kernel/state/aggregate.oz).
    auto plainInit = [&]() {
        return call("qdb_bool_to_i64", {call("aht_init", {
            ident("ht"), ident("arg"),
            numI64(static_cast<int64_t>(layout.NumAggBuffers)),
            numI64(static_cast<int64_t>(key.Size)),
        })});
    };
    TExprPtr init = plainInit();
    TExprPtr seedGroup = nullptr;
    if (keyless || !emptyInputGroups.empty()) {
        // Seed the groups that exist over an empty input, without pretending an input
        // row arrived: the one group of an aggregate without keys, or groups whose
        // leading key column holds the group's id and every other key column is NULL,
        // which is how the update loop encodes a NULL key. Reducer buffers remain at
        // their identity (COUNT 0, validity 0).
        if (!keyless && (key.Fields[0].IsNullable ||
            !MaybeIntegerType(UnwrapNamedValueType(key.Fields[0].Type))))
        {
            throw std::logic_error(
                "an aggregate with empty-input groups requires a leading integer key");
        }
        auto namedSeedKey = TMaybeType<TNamedType>(key.LookupType);
        auto seedKeyStruct = namedSeedKey
            ? TMaybeType<TStructType>(namedSeedKey.Cast()->UnderlyingType())
            : TMaybeType<TStructType>(key.LookupType);
        if (!seedKeyStruct) {
            throw std::logic_error("GenGenericAggregateDispatchAst: key must be a struct");
        }
        auto seedDeclarations = [&]() {
            return std::vector<TExprPtr>{
                var("seed_key", key.LookupType),
                var("stored_witness", key.StoredType),
                assign("stored_witness", ZeroValueExpr(types, key.StoredType)),
                var("is_new", i64Type),
                assign("is_new", numI64(0)),
                var("state_slot", i64Type),
            };
        };
        // Upserts the group `id`; a failure destroys the table and returns 0.
        auto seed = [&](std::vector<TExprPtr>& out, TExprPtr id) {
            std::vector<TExprPtr> fields;
            for (const auto& [fieldName, fieldType] : seedKeyStruct.Cast()->Fields) {
                fields.push_back(fieldName == "key_0" ? id : ZeroValueExpr(types, fieldType));
            }
            out.push_back(assign("seed_key", NQumir::MakeIntrusive<TStructConstructExpr>(
                loc, key.LookupType, std::move(fields))));
            out.push_back(assign("state_slot", call(upsertName, {
                ident("ht"), ident("seed_key"), ident("stored_witness"),
                ident("is_new"), cast(call("rh_hash", {ident("seed_key")}), u64Type),
            })));
            out.push_back(NQumir::MakeIntrusive<TIfExpr>(loc,
                binary("<", ident("state_slot"), numI64(0)),
                block({call("aht_destroy", {ident("ht")}),
                    NQumir::MakeIntrusive<TReturnExpr>(loc, numI64(0))}), nullptr));
        };
        std::vector<TExprPtr> seeded = {
            var("initialized", i64Type),
            assign("initialized", plainInit()),
            NQumir::MakeIntrusive<TIfExpr>(loc,
                binary("==", ident("initialized"), numI64(0)),
                block({NQumir::MakeIntrusive<TReturnExpr>(loc, numI64(0))}), nullptr),
        };
        for (auto& declaration : seedDeclarations()) {
            seeded.push_back(std::move(declaration));
        }
        if (keyless) {
            seed(seeded, nullptr);
        } else {
            for (const int64_t id : emptyInputGroups) {
                seed(seeded, number(id, key.Fields[0].Type));
            }
        }
        seeded.push_back(numI64(1));
        init = block(std::move(seeded));

        if (!keyless) {
            auto one = seedDeclarations();
            seed(one, cast(ident("arg"), key.Fields[0].Type));
            one.push_back(numI64(1));
            seedGroup = block(std::move(one));
        }
    }
    // The operations kernel/state/aggregate.oz lists; any other returns 0.
    auto opIs = [&](int64_t op) {
        return binary("==", ident("op"), numI64(op));
    };
    TExprPtr dispatch = numI64(0);
    if (rows) {
        dispatch = NOz::If(opIs(3),
            call("qdb_bool_to_i64", {call("agr_init", {
                ident("ht"), ident("arg"),
                numI64(static_cast<int64_t>(layout.NumAggBuffers)),
                numI64(static_cast<int64_t>(key.Size)),
                numI64(rows->RowBytes),
                numI64(AggRowBlockRows),
            })}),
            std::move(dispatch));
    }
    if (seedGroup) {
        dispatch = NOz::If(opIs(7), std::move(seedGroup), std::move(dispatch));
    }
    dispatch = NOz::If(opIs(6), plainInit(), std::move(dispatch));
    dispatch = NOz::If(opIs(1), block(std::move(update)), std::move(dispatch));
    dispatch = NOz::If(opIs(0), std::move(init), std::move(dispatch));
    auto body = NQumir::MakeIntrusive<TBlockExpr>(loc,
        std::vector<TExprPtr>{NQumir::MakeIntrusive<TReturnExpr>(loc, dispatch)});
    auto function = NQumir::MakeIntrusive<TFunDecl>(
        loc, "aggregate_dispatch", std::vector<TGenericParam>{}, std::move(params), std::move(body), i64Type);
    return NQumir::MakeIntrusive<TBlockExpr>(loc, std::vector<TExprPtr>{function});
}

NQumir::NAst::TExprPtr GenGenericAggregateRowsUpdateAst(
    NQumir::NAst::TTypeFactory& types,
    const NQumir::NAst::TStructType& inputType,
    const TAggregateKeyDescriptor& key,
    const TAggReducerLayout& layout,
    const TAggRowLayout& rows,
    NQumir::NAst::TTypePtr columnType,
    NQumir::NAst::TTypePtr rowSetType,
    NQumir::NAst::TTypePtr hashTableType,
    bool hasPrecomputedHash)
{
    using namespace NQumir::NAst;
    auto i64Type = types.MakeInteger();
    auto u64Type = types.MakeInteger(TIntegerType::U64);
    auto u8Type = types.MakeInteger(TIntegerType::U8);
    auto ptrKeyType = types.MakePointer(key.LookupType);
    auto ptrStoredKeyType = types.MakePointer(key.StoredType);
    auto numI64 = [&](int64_t value) { return NOz::TypedInt(types, value, i64Type); };
    auto binary = [&](const char* op, TExprPtr left, TExprPtr right) {
        return NOz::Bin(TOperator(op), std::move(left), std::move(right));
    };
    auto scratch = [&](const std::string& name) {
        return NOz::Field(NOz::Field("ht", "RowScratch"), name);
    };
    auto failure = [&]() {
        return NOz::Block({NOz::Return(numI64(-1))});
    };

    const TAggregateUpdateAst row(
        types, inputType, key, layout, columnType, rowSetType, hasPrecomputedHash);
    NOz::TFunBuilder builder("agg_rows_update");
    builder.Param("ht", types.MakeReference(AsNamed(types, "HashTable", hashTableType)))
        .Param("batch", types.MakeReference(AsNamed(types, "TRowSet", rowSetType)))
        .Param("start", i64Type)
        .Return(i64Type);
    for (auto& stmt : row.Prologue()) {
        builder.Stmt(std::move(stmt));
    }
    builder
        .Stmt(NOz::If(NOz::Unary(TOperator("!"), NOz::Call("rt_scratch_reserve", {
                NOz::Field("ht", "RowScratch"),
                numI64(AggRowChunkRows),
                numI64(rows.KeyStride),
            })),
            failure()))
        .Var("hashes", types.MakePointer(u64Type))
        .Assign("hashes", scratch("Hashes"))
        .Var("rows", types.MakePointer(i64Type))
        .Assign("rows", scratch("Rows"))
        .Var("keys", types.MakePointer(u8Type))
        .Assign("keys", scratch("Keys"))
        .Var("groups", types.MakePointer(u64Type))
        .Assign("groups", scratch("Entries"))
        .Var("i", i64Type)
        .Assign("i", NOz::Ident("start"));

    // Pass 1, the only one that reads the keys: the key and hash of every
    // selected row of the chunk.
    std::vector<TExprPtr> collect = row.Key("i");
    collect.push_back(NOz::ArrayAssign("rows", NOz::Ident("cnt"), NOz::Ident("i")));
    collect.push_back(NOz::ArrayAssign("hashes", NOz::Ident("cnt"), NOz::Ident("hash_value")));
    // The scratch keys keep the row layout's key alignment (KeyStride).
    collect.push_back(NOz::Var("key_slot", ptrKeyType));
    collect.push_back(NOz::Assign("key_slot", NOz::Cast(
        NOz::Add(NOz::Cast(NOz::Ident("keys"), i64Type),
            NOz::Mul(NOz::Ident("cnt"), numI64(rows.KeyStride))),
        ptrKeyType)));
    collect.push_back(NOz::ArrayAssign("key_slot", numI64(0), NOz::Ident("key_value")));
    collect.push_back(NOz::Assign("cnt", NOz::Add(NOz::Ident("cnt"), numI64(1))));

    // The last pass applies every row to its group: the row's states are the
    // buffers, at slot 0.
    std::vector<TExprPtr> apply = {
        NOz::Var("r", i64Type),
        NOz::Assign("r", NOz::Index("rows", NOz::Ident("j"))),
        NOz::Var("group", u64Type),
        NOz::Assign("group", NOz::Index("groups", NOz::Ident("j"))),
        NOz::Var("is_new", i64Type),
        NOz::Assign("is_new", NOz::Cast(
            binary("&", NOz::Ident("group"), NOz::TypedInt(types, 1, u64Type)), i64Type)),
        NOz::Var("group_row", types.MakePointer(u8Type)),
        NOz::Assign("group_row", NOz::Cast(NOz::Cast(
            binary("&", NOz::Ident("group"), NOz::TypedInt(types, -2, u64Type)), i64Type),
            types.MakePointer(u8Type))),
        NOz::Var("state_slot", i64Type),
        NOz::Assign("state_slot", numI64(0)),
    };
    for (auto& stmt : row.Arguments("r")) {
        apply.push_back(std::move(stmt));
    }
    for (auto& stmt : row.Reducers([&](int word) {
             return RowStateWord(types, "group_row", rows, word);
         }))
    {
        apply.push_back(std::move(stmt));
    }
    apply.push_back(NOz::Assign("j", NOz::Add(NOz::Ident("j"), numI64(1))));

    auto chunk = NOz::Block({
        NOz::Var("cnt", i64Type),
        NOz::Assign("cnt", numI64(0)),
        NOz::While(
            binary("&&", binary("<", NOz::Ident("i"), NOz::Ident("n")),
                binary("<", NOz::Ident("cnt"), numI64(AggRowChunkRows))),
            NOz::Block({
                NOz::If(row.Selected("i"), NOz::Block(std::move(collect))),
                NOz::Assign("i", NOz::Add(NOz::Ident("i"), numI64(1))),
            })),
        // Passes 2 and 3: agr_find_or_insert in aggregation_rows.oz.
        NOz::If(NOz::Unary(TOperator("!"), NOz::Call("agr_find_or_insert", {
                NOz::Ident("ht"),
                NOz::Ident("cnt"),
                numI64(rows.KeyOffset),
                numI64(rows.KeyStride),
                numI64(rows.StateOffset),
                NOz::Cast(numI64(0), ptrKeyType),
                NOz::Cast(numI64(0), ptrStoredKeyType),
            })),
            failure()),
        NOz::Var("j", i64Type),
        NOz::Assign("j", numI64(0)),
        NOz::While(binary("<", NOz::Ident("j"), NOz::Ident("cnt")), NOz::Block(std::move(apply))),
    });
    builder
        .Stmt(NOz::While(binary("<", NOz::Ident("i"), NOz::Ident("n")), std::move(chunk)))
        .Stmt(NOz::Return(numI64(0)));
    return NOz::Block({std::move(builder).Build()});
}

NQumir::NAst::TExprPtr GenGenericAggregateFinalizeAst(
    NQumir::NAst::TTypeFactory& types,
    const TAggregateKeyDescriptor& key,
    const TAggReducerLayout& layout,
    NQumir::NAst::TTypePtr hashTableType,
    NQumir::NAst::TTypePtr columnType,
    const std::optional<TAggRowLayout>& rows)
{
    using namespace NQumir::NAst;
    NQumir::TLocation loc{};

    auto i64Type = types.MakeInteger();
    auto u8Type = types.MakeInteger(TIntegerType::U8);
    auto ptrKeyType = types.MakePointer(key.KeyType);
    auto ptrU8Type = types.MakePointer(u8Type);
    auto ptrPtrU8Type = types.MakePointer(ptrU8Type);

    auto numI64 = [&](int64_t value) -> TExprPtr {
        auto expr = NQumir::MakeIntrusive<TNumberExpr>(loc, value, types);
        expr->Type = i64Type;
        return expr;
    };
    auto ptrI64Type = types.MakePointer(i64Type);
    auto ptrPtrI64Type = types.MakePointer(ptrI64Type);
    auto ptrColumnType = columnType
        ? types.MakePointer(
            AsNamed(types, "TColumn", columnType))
        : nullptr;
    auto hashTableRefType = types.MakeReference(
        AsNamed(types, "HashTable", std::move(hashTableType)));
    auto ident = [&](const std::string& name) -> TExprPtr {
        return NQumir::MakeIntrusive<TIdentExpr>(loc, name);
    };
    auto binary = [&](const char* op, TExprPtr left, TExprPtr right) -> TExprPtr {
        return NQumir::MakeIntrusive<TBinaryExpr>(
            loc, TOperator(op), std::move(left), std::move(right));
    };
    auto index = [&](TExprPtr object, TExprPtr slot) -> TExprPtr {
        return NQumir::MakeIntrusive<TIndexExpr>(loc, std::move(object), std::move(slot));
    };

    std::vector<TParam> params = {
        NQumir::MakeIntrusive<TVarStmt>(loc, "ht", hashTableRefType),
        NQumir::MakeIntrusive<TVarStmt>(loc, "columns", ptrColumnType),
        NQumir::MakeIntrusive<TVarStmt>(loc, "output_buffers", ptrPtrI64Type),
        NQumir::MakeIntrusive<TVarStmt>(loc, "output_agg_masks", ptrPtrU8Type),
        NQumir::MakeIntrusive<TVarStmt>(loc, "output_capacity", i64Type),
    };

    std::vector<TExprPtr> bodyStmts;
    bodyStmts.push_back(NQumir::MakeIntrusive<TVarStmt>(loc, "result", i64Type));
    bodyStmts.push_back(NQumir::MakeIntrusive<TAssignExpr>(loc, "result",
        NQumir::MakeIntrusive<TFieldAccessExpr>(loc, ident("ht"), "Size")));
    bodyStmts.push_back(NQumir::MakeIntrusive<TIfExpr>(loc,
        binary("<", ident("output_capacity"), ident("result")),
        NQumir::MakeIntrusive<TBlockExpr>(loc, std::vector<TExprPtr>{
            NQumir::MakeIntrusive<TAssignExpr>(loc, "result", numI64(-1)),
        }),
        nullptr));

    // Fixed-width keys with physical states are read in slot order: a Ctrl
    // scan replaces the per-group state gather through SlotId.
    const bool slotOrder = !HasStringReducer(layout) &&
        std::ranges::none_of(key.Fields, [](const auto& field) {
            return static_cast<bool>(
                TMaybeType<TStringType>(UnwrapNamedValueType(field.Type)));
        });
    const char* keyIndex = slotOrder ? "phys" : "slot";
    // The output columns, which both layouts fill.
    std::vector<TExprPtr> project;
    // The swiss table's keys and states; with a row layout, they are read
    // only while the table is swiss.
    std::vector<TExprPtr> swissOnly;
    auto& swiss = rows ? swissOnly : project;
    swiss.push_back(NQumir::MakeIntrusive<TVarStmt>(loc, "group_keys", ptrKeyType));
    swiss.push_back(NQumir::MakeIntrusive<TAssignExpr>(loc, "group_keys",
        NQumir::MakeIntrusive<TCastExpr>(loc,
            NQumir::MakeIntrusive<TFieldAccessExpr>(
                loc, ident("ht"), slotOrder ? "Keys" : "GroupKeys"),
            ptrKeyType)));
    if (slotOrder) {
        swiss.push_back(NQumir::MakeIntrusive<TVarStmt>(loc, "ctrl", ptrU8Type));
        swiss.push_back(NQumir::MakeIntrusive<TAssignExpr>(loc, "ctrl",
            NQumir::MakeIntrusive<TFieldAccessExpr>(loc, ident("ht"), "Ctrl")));
        swiss.push_back(NQumir::MakeIntrusive<TVarStmt>(loc, "phys", i64Type));
        swiss.push_back(NQumir::MakeIntrusive<TAssignExpr>(loc, "phys", numI64(0)));
    }
    if (!ptrColumnType) {
        throw std::logic_error(
            "GenGenericAggregateFinalizeAst: missing TColumn type");
    }
    for (size_t fieldIndex = 0; fieldIndex < key.Fields.size(); ++fieldIndex) {
        const bool isString = TMaybeType<TStringType>(
            UnwrapNamedValueType(key.Fields[fieldIndex].Type));
        const std::string maskName =
            "output_mask_" + std::to_string(fieldIndex);
        // Index() on `columns` gives this field's address directly, scaled
        // by qumir's real TColumn size. No pointer-array/cast step needed
        // here (see column() in aggregate_finalize, which fills this same
        // `columns` array).
        auto fieldIndexLit = [&]() {
            return NQumir::MakeIntrusive<TNumberExpr>(loc, static_cast<int64_t>(fieldIndex), types);
        };
        auto column = NQumir::MakeIntrusive<TIndexExpr>(loc, ident("columns"), fieldIndexLit());
        if (key.Fields[fieldIndex].IsNullable) {
            project.push_back(NQumir::MakeIntrusive<TVarStmt>(loc, maskName, ptrU8Type));
            project.push_back(NQumir::MakeIntrusive<TAssignExpr>(loc, maskName,
                NQumir::MakeIntrusive<TFieldAccessExpr>(loc, column, "Mask")));
        }
        if (isString) {
            const std::string dataName =
                "output_data_" + std::to_string(fieldIndex);
            const std::string offsetsName =
                "output_offsets_" + std::to_string(fieldIndex);
            const std::string copyResultName =
                "output_copy_result_" + std::to_string(fieldIndex);
            column = NQumir::MakeIntrusive<TIndexExpr>(loc, ident("columns"), fieldIndexLit());
            project.push_back(NQumir::MakeIntrusive<TVarStmt>(loc, dataName, ptrU8Type));
            project.push_back(NQumir::MakeIntrusive<TAssignExpr>(loc, dataName,
                NQumir::MakeIntrusive<TCastExpr>(loc,
                    NQumir::MakeIntrusive<TCastExpr>(loc,
                        NQumir::MakeIntrusive<TFieldAccessExpr>(
                            loc, column, "Data"), i64Type),
                    ptrU8Type)));
            column = NQumir::MakeIntrusive<TIndexExpr>(loc, ident("columns"), fieldIndexLit());
            project.push_back(NQumir::MakeIntrusive<TVarStmt>(
                loc, offsetsName, ptrI64Type));
            project.push_back(NQumir::MakeIntrusive<TAssignExpr>(loc, offsetsName,
                NQumir::MakeIntrusive<TCastExpr>(loc,
                    NQumir::MakeIntrusive<TCastExpr>(loc,
                        NQumir::MakeIntrusive<TFieldAccessExpr>(
                            loc, column, "Offsets"), i64Type),
                    ptrI64Type)));
            project.push_back(NQumir::MakeIntrusive<TArrayAssignExpr>(loc,
                offsetsName,
                std::vector<TExprPtr>{
                    NQumir::MakeIntrusive<TNumberExpr>(loc, int64_t{0}, types)},
                NQumir::MakeIntrusive<TNumberExpr>(loc, int64_t{0}, types)));
            project.push_back(NQumir::MakeIntrusive<TVarStmt>(
                loc, copyResultName, i64Type));
            project.push_back(NQumir::MakeIntrusive<TAssignExpr>(
                loc, copyResultName,
                NQumir::MakeIntrusive<TNumberExpr>(loc, int64_t{0}, types)));
            continue;
        }
        const std::string name = "output_key_" + std::to_string(fieldIndex);
        auto ptrFieldType = types.MakePointer(
            ColumnBufferElementType(types, key.Fields[fieldIndex].Type));
        project.push_back(NQumir::MakeIntrusive<TVarStmt>(loc, name, ptrFieldType));
        column = NQumir::MakeIntrusive<TIndexExpr>(loc, ident("columns"), fieldIndexLit());
        project.push_back(NQumir::MakeIntrusive<TAssignExpr>(loc, name,
            NQumir::MakeIntrusive<TCastExpr>(loc,
                NQumir::MakeIntrusive<TCastExpr>(loc,
                    NQumir::MakeIntrusive<TFieldAccessExpr>(
                        loc, column, "Data"), i64Type),
                ptrFieldType)));
    }
    if (!layout.Reducers.empty()) {
        swiss.push_back(NQumir::MakeIntrusive<TVarStmt>(loc, "agg_buffers", ptrPtrI64Type));
        swiss.push_back(NQumir::MakeIntrusive<TAssignExpr>(loc, "agg_buffers",
            NQumir::MakeIntrusive<TFieldAccessExpr>(loc, ident("ht"), "AggBuffers")));
        for (size_t i = 0; i < layout.Reducers.size(); ++i) {
            const auto& r = layout.Reducers[i];
            const std::string srcName = "agg_src_" + std::to_string(i);
            const std::string dstName = "output_agg_" + std::to_string(i);
            if (r.IsString()) {
                project.push_back(NQumir::MakeIntrusive<TCallExpr>(loc,
                    ident("agg_string_finalize_at"), std::vector<TExprPtr>{
                        ident("ht"), numI64(r.ValueBufIdx),
                        numI64(r.ExtraBufIdx),
                        NQumir::MakeIntrusive<TCastExpr>(loc,
                            index(ident("output_buffers"), numI64(i)), i64Type),
                        ident("result")}));
            } else {
                swiss.push_back(NQumir::MakeIntrusive<TVarStmt>(loc, srcName, ptrI64Type));
                swiss.push_back(NQumir::MakeIntrusive<TAssignExpr>(loc, srcName,
                    index(ident("agg_buffers"),
                        numI64(static_cast<int64_t>(r.ValueBufIdx)))));
                auto output = index(ident("output_buffers"), numI64(static_cast<int64_t>(i)));
                if (r.IsBool()) {
                    // A boolean output column is a bitmap, not one word per row.
                    project.push_back(NQumir::MakeIntrusive<TVarStmt>(loc, dstName, ptrU8Type));
                    project.push_back(NQumir::MakeIntrusive<TAssignExpr>(loc, dstName,
                        NQumir::MakeIntrusive<TCastExpr>(loc,
                            NQumir::MakeIntrusive<TCastExpr>(loc, std::move(output), i64Type),
                            ptrU8Type)));
                } else {
                    project.push_back(NQumir::MakeIntrusive<TVarStmt>(loc, dstName, ptrI64Type));
                    project.push_back(NQumir::MakeIntrusive<TAssignExpr>(
                        loc, dstName, std::move(output)));
                }
                if (r.IsBinInt()) {
                    const std::string hiName = "agg_hi_" + std::to_string(i);
                    swiss.push_back(NQumir::MakeIntrusive<TVarStmt>(loc, hiName, ptrI64Type));
                    swiss.push_back(NQumir::MakeIntrusive<TAssignExpr>(loc, hiName,
                        index(ident("agg_buffers"),
                            numI64(static_cast<int64_t>(r.ExtraBufIdx)))));
                }
            }
            if (!r.IsNullableOutput) {
                continue;
            }
            // Bind the internal valid-count buffer so the slot loop can derive a
            // nullable aggregate's output mask (zero valid args => NULL result).
            const std::string validName = "validbuf_" + std::to_string(i);
            swiss.push_back(NQumir::MakeIntrusive<TVarStmt>(loc, validName, ptrI64Type));
            swiss.push_back(NQumir::MakeIntrusive<TAssignExpr>(loc, validName,
                index(ident("agg_buffers"), numI64(static_cast<int64_t>(r.ValidBufIdx)))));
        }
    }
    project.push_back(NQumir::MakeIntrusive<TVarStmt>(loc, "slot", i64Type));
    project.push_back(NQumir::MakeIntrusive<TAssignExpr>(
        loc, "slot", NQumir::MakeIntrusive<TNumberExpr>(loc, int64_t{0}, types)));

    // Dense output order is independent of the physical aggregate-state slot.
    if (!HasStringReducer(layout) && !slotOrder) {
        swiss.push_back(NQumir::MakeIntrusive<TVarStmt>(loc, "state_slots", ptrI64Type));
        swiss.push_back(NQumir::MakeIntrusive<TAssignExpr>(loc, "state_slots",
            NQumir::MakeIntrusive<TFieldAccessExpr>(loc, ident("ht"), "SlotId")));
    }
    auto stateSlot = [&]() -> TExprPtr {
        if (slotOrder) {
            return ident("phys");
        }
        if (HasStringReducer(layout)) {
            return ident("slot");
        }
        return index(ident("state_slots"), ident("slot"));
    };
    // The statements that project one group into output row `slot`: keyAt()
    // reads its key, stateAt(buffer, i) the state word of AggBuffers slot i,
    // `buffer` naming the swiss array bound for it.
    auto groupStatements = [&](const std::function<TExprPtr()>& keyAt,
                               const std::function<TExprPtr(const std::string&, int)>& stateAt)
    {
        std::vector<TExprPtr> loopStmts;
        for (size_t fieldIndex = 0; fieldIndex < key.Fields.size(); ++fieldIndex) {
            TExprPtr value = NQumir::MakeIntrusive<TFieldAccessExpr>(
                loc, keyAt(), "key_" + std::to_string(fieldIndex));
            if (key.Fields[fieldIndex].IsNullable) {
                auto valid = NQumir::MakeIntrusive<TFieldAccessExpr>(
                    loc, keyAt(), "valid_" + std::to_string(fieldIndex));
                loopStmts.push_back(NQumir::MakeIntrusive<TCallExpr>(loc,
                    ident("qdb_bitmap_set_valid"),
                    std::vector<TExprPtr>{
                        ident("output_mask_" + std::to_string(fieldIndex)),
                        ident("slot"), std::move(valid)}));
            }
            const bool isString = TMaybeType<TStringType>(
                UnwrapNamedValueType(key.Fields[fieldIndex].Type));
            if (TMaybeType<TBoolType>(UnwrapNamedValueType(key.Fields[fieldIndex].Type))) {
                loopStmts.push_back(NQumir::MakeIntrusive<TCallExpr>(loc,
                    ident("qdb_bitmap_set_valid"),
                    std::vector<TExprPtr>{
                        ident("output_key_" + std::to_string(fieldIndex)),
                        ident("slot"), std::move(value)}));
                continue;
            }
            if (!isString) {
                loopStmts.push_back(NQumir::MakeIntrusive<TArrayAssignExpr>(
                    loc, "output_key_" + std::to_string(fieldIndex),
                    std::vector<TExprPtr>{ident("slot")}, std::move(value)));
                continue;
            }
            const std::string dataName =
                "output_data_" + std::to_string(fieldIndex);
            const std::string offsetsName =
                "output_offsets_" + std::to_string(fieldIndex);
            const std::string copyResultName =
                "output_copy_result_" + std::to_string(fieldIndex);
            auto offset = NQumir::MakeIntrusive<TIndexExpr>(
                loc, ident(offsetsName), ident("slot"));
            auto destination = NQumir::MakeIntrusive<TCastExpr>(loc,
                NQumir::MakeIntrusive<TBinaryExpr>(loc, TOperator("+"),
                    NQumir::MakeIntrusive<TCastExpr>(loc, ident(dataName), i64Type),
                    offset), ptrU8Type);
            auto source = NQumir::MakeIntrusive<TFieldAccessExpr>(
                loc, value, "Data");
            auto byteSize = NQumir::MakeIntrusive<TFieldAccessExpr>(
                loc, value, "Size");
            loopStmts.push_back(NQumir::MakeIntrusive<TAssignExpr>(loc, copyResultName,
                NQumir::MakeIntrusive<TCallExpr>(loc,
                    ident("qdb_string_copy_bytes"),
                    std::vector<TExprPtr>{
                        std::move(destination), std::move(source), byteSize})));
            loopStmts.push_back(NQumir::MakeIntrusive<TArrayAssignExpr>(loc,
                offsetsName,
                std::vector<TExprPtr>{NQumir::MakeIntrusive<TBinaryExpr>(loc,
                    TOperator("+"), ident("slot"),
                    NQumir::MakeIntrusive<TNumberExpr>(loc, int64_t{1}, types))},
                NQumir::MakeIntrusive<TBinaryExpr>(loc, TOperator("+"),
                    NQumir::MakeIntrusive<TIndexExpr>(
                        loc, ident(offsetsName), ident("slot")),
                    NQumir::MakeIntrusive<TFieldAccessExpr>(loc, value, "Size"))));
        }
        for (size_t i = 0; i < layout.Reducers.size(); ++i) {
            const auto& r = layout.Reducers[i];
            const std::string srcName = "agg_src_" + std::to_string(i);
            const std::string dstName = "output_agg_" + std::to_string(i);
            if (!r.IsString()) {
                if (r.IsBinInt()) {
                    const std::string hiName = "agg_hi_" + std::to_string(i);
                    auto outLoSlot = binary("*", ident("slot"), numI64(2));
                    auto outHiSlot = binary("+",
                        binary("*", ident("slot"), numI64(2)), numI64(1));
                    loopStmts.push_back(NQumir::MakeIntrusive<TArrayAssignExpr>(loc, dstName,
                        std::vector<TExprPtr>{std::move(outLoSlot)},
                        stateAt(srcName, r.ValueBufIdx)));
                    loopStmts.push_back(NQumir::MakeIntrusive<TArrayAssignExpr>(loc, dstName,
                        std::vector<TExprPtr>{std::move(outHiSlot)},
                        stateAt(hiName, r.ExtraBufIdx)));
                } else if (r.IsBool()) {
                    loopStmts.push_back(NQumir::MakeIntrusive<TCallExpr>(loc,
                        ident("qdb_bitmap_set_valid"),
                        std::vector<TExprPtr>{
                            ident(dstName), ident("slot"),
                            binary("!=", stateAt(srcName, r.ValueBufIdx), numI64(0))}));
                } else {
                    loopStmts.push_back(NQumir::MakeIntrusive<TArrayAssignExpr>(loc, dstName,
                        std::vector<TExprPtr>{ident("slot")},
                        stateAt(srcName, r.ValueBufIdx)));
                }
            }
            if (!r.IsNullableOutput) {
                continue;
            }
            const std::string validName = "validbuf_" + std::to_string(i);
            loopStmts.push_back(NQumir::MakeIntrusive<TCallExpr>(loc,
                ident("qdb_bitmap_set_valid"),
                std::vector<TExprPtr>{
                    NQumir::MakeIntrusive<TIndexExpr>(loc, ident("output_agg_masks"),
                        numI64(static_cast<int64_t>(i))),
                    ident("slot"),
                    NQumir::MakeIntrusive<TBinaryExpr>(loc, TOperator(">"),
                        stateAt(validName, r.ValidBufIdx), numI64(0))}));
        }
        loopStmts.push_back(NQumir::MakeIntrusive<TAssignExpr>(loc, "slot",
            NQumir::MakeIntrusive<TBinaryExpr>(loc, TOperator("+"), ident("slot"),
                NQumir::MakeIntrusive<TNumberExpr>(loc, int64_t{1}, types))));
        return loopStmts;
    };

    auto loopStmts = groupStatements(
        [&] {
            return NQumir::MakeIntrusive<TIndexExpr>(loc, ident("group_keys"), ident(keyIndex));
        },
        [&](const std::string& buffer, int) {
            return index(ident(buffer), stateSlot());
        });
    if (slotOrder) {
        // Empty Ctrl bytes are 0x80; the scan stops at the last group.
        auto empty = NQumir::MakeIntrusive<TNumberExpr>(loc, int64_t{128}, types);
        empty->Type = u8Type;
        auto occupied = binary("<", index(ident("ctrl"), ident("phys")), empty);
        auto emit = NQumir::MakeIntrusive<TIfExpr>(loc, std::move(occupied),
            NQumir::MakeIntrusive<TBlockExpr>(loc, std::move(loopStmts)), nullptr);
        loopStmts = {
            std::move(emit),
            NQumir::MakeIntrusive<TAssignExpr>(loc, "phys",
                binary("+", ident("phys"), numI64(1))),
        };
    }
    swiss.push_back(NQumir::MakeIntrusive<TWhileStmtExpr>(loc,
        NQumir::MakeIntrusive<TBinaryExpr>(loc, TOperator("<"),
            ident("slot"), ident("result")),
        NQumir::MakeIntrusive<TBlockExpr>(loc, std::move(loopStmts))));

    if (rows) {
        // A table in the row layout: a scan of the arena, in insertion order.
        auto rowStmts = groupStatements(
            [&] { return NOz::Index("row_key", numI64(0)); },
            [&](const std::string&, int word) {
                return NOz::Index("row_states", numI64(word));
            });
        rowStmts.insert(rowStmts.begin(), {
            NOz::Var("row_key", ptrKeyType),
            NOz::Assign("row_key", NOz::Cast(NOz::Add(
                NOz::Cast(NOz::Ident("row"), i64Type), numI64(rows->KeyOffset)), ptrKeyType)),
            NOz::Var("row_states", ptrI64Type),
            NOz::Assign("row_states", NOz::Cast(NOz::Add(
                NOz::Cast(NOz::Ident("row"), i64Type), numI64(rows->StateOffset)), ptrI64Type)),
        });
        rowStmts.push_back(NOz::Assign("row", NOz::Call("ra_next_row",
            {NOz::Field("ht", "RowArena"), NOz::Ident("b"), NOz::Ident("end"), NOz::Ident("row")})));
        project.push_back(NOz::If(NOz::Call("agr_active", {NOz::Ident("ht")}), NOz::Block({
            NOz::Var("b", i64Type),
            NOz::Var("end", i64Type),
            NOz::Var("row", ptrU8Type),
            NOz::Assign("row", NOz::Call("ra_first_row",
                {NOz::Field("ht", "RowArena"), NOz::Ident("b"), NOz::Ident("end")})),
            NOz::While(binary("!=", NOz::Cast(NOz::Ident("row"), i64Type), numI64(0)),
                NOz::Block(std::move(rowStmts))),
        }), NOz::Block(std::move(swissOnly))));
    }

    bodyStmts.push_back(NQumir::MakeIntrusive<TIfExpr>(loc,
        NQumir::MakeIntrusive<TBinaryExpr>(loc, TOperator(">="), ident("result"),
            NQumir::MakeIntrusive<TNumberExpr>(loc, int64_t{0}, types)),
        NQumir::MakeIntrusive<TBlockExpr>(loc, std::move(project)), nullptr));
    bodyStmts.push_back(NQumir::MakeIntrusive<TReturnExpr>(loc, ident("result")));
    auto body = NQumir::MakeIntrusive<TBlockExpr>(loc, std::move(bodyStmts));
    auto function = NQumir::MakeIntrusive<TFunDecl>(
        loc, "agg_finalize", std::vector<TGenericParam>{}, std::move(params), std::move(body), i64Type);
    return NQumir::MakeIntrusive<TBlockExpr>(loc, std::vector<TExprPtr>{function});
}

NQumir::NAst::TExprPtr GenGenericAggregateFinishRowSetAst(
    NQumir::NAst::TTypeFactory& types,
    const TAggregateKeyDescriptor& key,
    const TAggReducerLayout& layout,
    NQumir::NAst::TTypePtr hashTableType,
    NQumir::NAst::TTypePtr columnType,
    NQumir::NAst::TTypePtr rowSetType,
    bool rowLayout)
{
    using namespace NQumir::NAst;
    namespace Oz = NKernel::NOz;
    // agr_destroy frees a table in either layout.
    const char* destroy = rowLayout ? "agr_destroy" : "aht_destroy";

    auto i64Type = types.MakeInteger(TIntegerType::I64);
    auto i32Type = types.MakeInteger(TIntegerType::I32);
    auto i8Type = types.MakeInteger(TIntegerType::I8);
    auto u8Type = types.MakeInteger(TIntegerType::U8);
    auto ptrI8Type = types.MakePointer(i8Type);
    auto ptrU8Type = types.MakePointer(u8Type);
    auto ptrI64Type = types.MakePointer(i64Type);
    auto ptrPtrU8Type = types.MakePointer(ptrU8Type);
    auto ptrPtrI64Type = types.MakePointer(ptrI64Type);
    auto ptrColumnType = types.MakePointer(
        AsNamed(types, "TColumn", columnType));
    auto rowSetRefType = types.MakeReference(
        AsNamed(types, "TRowSet", rowSetType));
    auto hashTableRefType = types.MakeReference(
        AsNamed(types, "HashTable", hashTableType));

    auto number = [&](int64_t value) -> TExprPtr {
        return Oz::TypedInt(types, value, i64Type);
    };
    auto numI32 = [&](int64_t value) -> TExprPtr {
        return Oz::TypedInt(types, value, i32Type);
    };
    auto numU8 = [&](int64_t value) -> TExprPtr {
        return Oz::TypedInt(types, value, u8Type);
    };
    // Target size of the pointee of ptrType, folded by qumir at transform time.
    auto sizeOf = [&](TTypePtr ptrType) -> TExprPtr {
        return Oz::Call("builtin::sizeof", {Oz::Cast(number(0), std::move(ptrType))});
    };
    auto allocAs = [&](TTypePtr type, TExprPtr byteSize) -> TExprPtr {
        return Oz::Cast(
            Oz::Call("qdb_alloc", {std::move(byteSize)}),
            std::move(type));
    };
    // Index() on a ptr TColumn array gives the element's address, scaled by
    // the real TColumn size. Use this for FieldAssign/FieldAccess only: its
    // result cannot be cast to a raw pointer, since qumir has no address-of
    // operator and a struct value cannot become a Ptr.
    auto column = [&](size_t idx) -> TExprPtr {
        return Oz::Index("columns", number(static_cast<int64_t>(idx)));
    };
    // Raw address of columns[idx] for agg_string_finalize_at; column() cannot
    // give one. The stride is the target's TColumn size.
    auto columnPtr = [&](size_t idx) -> TExprPtr {
        return Oz::Cast(Oz::Add(
            Oz::Cast(Oz::Ident("columns"), i64Type),
            Oz::Mul(number(static_cast<int64_t>(idx)), sizeOf(ptrColumnType))),
            ptrColumnType);
    };

    const int64_t keyCount = static_cast<int64_t>(key.Fields.size());
    const int64_t aggCount = static_cast<int64_t>(layout.Reducers.size());
    const int64_t columnCount = keyCount + aggCount;
    int64_t ownedPtrCount = 4; // After the columns: byte sizes and pointer tables.
    for (const auto& field : key.Fields) {
        ++ownedPtrCount; // Data
        if (field.IsNullable) {
            ++ownedPtrCount; // Mask
        }
        if (TMaybeType<TStringType>(UnwrapNamedValueType(field.Type))) {
            ++ownedPtrCount; // Offsets
        }
    }
    for (const auto& reducer : layout.Reducers) {
        ++ownedPtrCount; // Data
        if (reducer.IsString()) {
            ++ownedPtrCount; // Offsets
        }
        if (reducer.IsNullableOutput) {
            ++ownedPtrCount; // Mask
        }
    }

    Oz::TFunBuilder builder("aggregate_finalize");
    builder
        .Param("ht", hashTableRefType)
        .Param("out_rowset", rowSetRefType)
        .Return(i64Type)
        .Var("size", i64Type)
        .Assign("size", Oz::Field("ht", "Size"))
        .Var("mask_bytes", i64Type)
        .Assign("mask_bytes", Oz::Call("qdb_mask_bytes", {Oz::Ident("size")}))
        .Var("columns", ptrColumnType)
        .Assign("columns", Oz::Call("qdb_rowset_begin", {
            Oz::Ident("out_rowset"), number(columnCount), Oz::Ident("size"),
            number(ownedPtrCount), number(0)}));

    int64_t ownerIndex = 1; // The columns are buffer 0.
    auto remember = [&](const std::string& ptrName) {
        builder.Stmt(Oz::Call("qdb_rowset_own", {
            Oz::Ident("out_rowset"), number(ownerIndex++),
            Oz::Cast(Oz::Ident(ptrName), ptrI8Type)}));
    };

    builder
        .Var("key_bytes", ptrI64Type)
        .Assign("key_bytes", allocAs(ptrI64Type,
            Oz::Mul(number(std::max<int64_t>(keyCount, 1)), sizeOf(ptrI64Type))));
    remember("key_bytes");

    builder
        .Var("agg_bytes", ptrI64Type)
        .Assign("agg_bytes", allocAs(ptrI64Type,
            Oz::Mul(number(std::max<int64_t>(aggCount, 1)), sizeOf(ptrI64Type))));
    remember("agg_bytes");

    builder
        .Var("agg_buffers", ptrPtrI64Type)
        .Assign("agg_buffers", allocAs(ptrPtrI64Type,
            Oz::Mul(number(std::max<int64_t>(aggCount, 1)), sizeOf(ptrPtrI64Type))));
    remember("agg_buffers");

    builder
        .Var("agg_masks", ptrPtrU8Type)
        .Assign("agg_masks", allocAs(ptrPtrU8Type,
            Oz::Mul(number(std::max<int64_t>(aggCount, 1)), sizeOf(ptrPtrU8Type))));
    remember("agg_masks");

    builder
        .Var("measured", i64Type)
        .Assign("measured", Oz::Call("agg_measure_outputs", {
            Oz::Ident("ht"), Oz::Ident("key_bytes"), Oz::Ident("agg_bytes"),
            Oz::Ident("size")}));
    auto measureFailure = StringCleanupCalls(types, layout);
    measureFailure.push_back(Oz::Call(destroy, {Oz::Ident("ht")}));
    measureFailure.push_back(Oz::Return(number(-1)));
    builder.Stmt(Oz::If(
        Oz::Bin(TOperator("!="), Oz::Ident("measured"), Oz::Ident("size")),
        Oz::Block(std::move(measureFailure))));

    for (size_t i = 0; i < key.Fields.size(); ++i) {
        const auto& fieldInfo = key.Fields[i];
        const bool isString = TMaybeType<TStringType>(
            UnwrapNamedValueType(fieldInfo.Type));
        const auto idx = number(static_cast<int64_t>(i));
        const std::string dataName = "key_data_" + std::to_string(i);
        const std::string maskName = "key_mask_" + std::to_string(i);
        const std::string offsetsName = "key_offsets_" + std::to_string(i);

        builder
            .Var(dataName, ptrU8Type)
            .Assign(dataName, allocAs(ptrU8Type, Oz::Index("key_bytes", idx)));
        remember(dataName);
        builder
            .Stmt(Oz::FieldAssign(
                column(i), "Data", Oz::Cast(Oz::Ident(dataName), ptrI8Type)))
            .Stmt(Oz::FieldAssign(column(i), "DataBitOffset", numI32(0)));

        if (fieldInfo.IsNullable) {
            builder
                .Var(maskName, ptrU8Type)
                .Assign(maskName, allocAs(ptrU8Type, Oz::Ident("mask_bytes")));
            remember(maskName);
            builder.Stmt(Oz::FieldAssign(column(i), "Mask", Oz::Ident(maskName)));
        } else {
            builder.Stmt(Oz::FieldAssign(column(i), "Mask", Oz::NullPtr(types, ptrU8Type)));
        }
        builder.Stmt(Oz::FieldAssign(column(i), "MaskBitOffset", numI32(0)));

        if (isString) {
            builder
                .Var(offsetsName, ptrI64Type)
                .Assign(offsetsName, allocAs(ptrI64Type,
                    Oz::Mul(Oz::Add(Oz::Ident("size"), number(1)), number(8))));
            remember(offsetsName);
            builder
                .Stmt(Oz::FieldAssign(column(i), "Offsets", Oz::Ident(offsetsName)))
                .Stmt(Oz::FieldAssign(column(i), "OffsetWidth", numU8(8)));
        } else {
            builder
                .Stmt(Oz::FieldAssign(column(i), "Offsets", Oz::NullPtr(types, ptrI64Type)))
                .Stmt(Oz::FieldAssign(column(i), "OffsetWidth", numU8(0)));
        }
    }

    for (size_t i = 0; i < layout.Reducers.size(); ++i) {
        const auto& reducer = layout.Reducers[i];
        const size_t columnIdx = key.Fields.size() + i;
        const auto idx = number(static_cast<int64_t>(i));
        const std::string dataName = "agg_data_" + std::to_string(i);
        const std::string maskName = "agg_mask_" + std::to_string(i);
        const std::string offsetsName = "agg_offsets_" + std::to_string(i);

        if (reducer.IsString()) {
            builder
                .Var(dataName, ptrU8Type)
                .Assign(dataName, allocAs(ptrU8Type, Oz::Index("agg_bytes", idx)));
            remember(dataName);
            builder
                .Var(offsetsName, ptrI64Type)
                .Assign(offsetsName, allocAs(ptrI64Type,
                    Oz::Mul(Oz::Add(Oz::Ident("size"), number(1)), number(8))));
            remember(offsetsName);
            builder
                .Stmt(Oz::ArrayAssign("agg_buffers", idx,
                    Oz::Cast(columnPtr(columnIdx), ptrI64Type)))
                .Stmt(Oz::FieldAssign(column(columnIdx), "Data",
                    Oz::Cast(Oz::Ident(dataName), ptrI8Type)))
                .Stmt(Oz::FieldAssign(column(columnIdx), "DataBitOffset", numI32(0)))
                .Stmt(Oz::FieldAssign(column(columnIdx), "Offsets",
                    Oz::Ident(offsetsName)))
                .Stmt(Oz::FieldAssign(column(columnIdx), "OffsetWidth", numU8(8)));
        } else {
            builder
                .Var(dataName, ptrI64Type)
                .Assign(dataName, allocAs(ptrI64Type, Oz::Index("agg_bytes", idx)));
            remember(dataName);
            builder
                .Stmt(Oz::ArrayAssign("agg_buffers", idx, Oz::Ident(dataName)))
                .Stmt(Oz::FieldAssign(column(columnIdx), "Data",
                    Oz::Cast(Oz::Ident(dataName), ptrI8Type)))
                .Stmt(Oz::FieldAssign(column(columnIdx), "DataBitOffset", numI32(0)))
                .Stmt(Oz::FieldAssign(column(columnIdx), "Offsets",
                    Oz::NullPtr(types, ptrI64Type)))
                .Stmt(Oz::FieldAssign(column(columnIdx), "OffsetWidth", numU8(0)));
        }

        if (reducer.IsNullableOutput) {
            builder
                .Var(maskName, ptrU8Type)
                .Assign(maskName, allocAs(ptrU8Type, Oz::Ident("mask_bytes")));
            remember(maskName);
            builder
                .Stmt(Oz::ArrayAssign("agg_masks", idx, Oz::Ident(maskName)))
                .Stmt(Oz::FieldAssign(column(columnIdx), "Mask", Oz::Ident(maskName)));
        } else {
            builder
                .Stmt(Oz::ArrayAssign("agg_masks", idx, Oz::NullPtr(types, ptrU8Type)))
                .Stmt(Oz::FieldAssign(column(columnIdx), "Mask", Oz::NullPtr(types, ptrU8Type)));
        }
        builder.Stmt(Oz::FieldAssign(
            column(columnIdx), "MaskBitOffset", numI32(0)));
    }

    builder
        .Var("finalized", i64Type)
        .Assign("finalized", Oz::Call("agg_finalize", {
            Oz::Ident("ht"),
            Oz::Ident("columns"),
            Oz::Ident("agg_buffers"),
            Oz::Ident("agg_masks"),
            Oz::Ident("size"),
        }));
    for (auto& cleanup : StringCleanupCalls(types, layout)) {
        builder.Stmt(std::move(cleanup));
    }
    builder
        .Stmt(Oz::Call(destroy, {Oz::Ident("ht")}))
        .Stmt(Oz::If(
            Oz::Bin(TOperator("!="), Oz::Ident("finalized"), Oz::Ident("size")),
            Oz::Block({Oz::Return(number(-1))})))
        .Stmt(Oz::Return(Oz::Ident("size")));

    return Oz::Block({std::move(builder).Build()});
}

NQumir::NAst::TExprPtr GenGenericAggregateMeasureAst(
    NQumir::NAst::TTypeFactory& types,
    const TAggregateKeyDescriptor& key,
    const TAggReducerLayout& layout,
    NQumir::NAst::TTypePtr hashTableType,
    const std::optional<TAggRowLayout>& rows)
{
    using namespace NQumir::NAst;
    NQumir::TLocation loc{};
    auto i64Type = types.MakeInteger(TIntegerType::I64);
    auto ptrI64Type = types.MakePointer(i64Type);
    auto ptrPtrI64Type = types.MakePointer(ptrI64Type);
    auto ptrKeyType = types.MakePointer(key.StoredType);
    auto ptrU8Type = types.MakePointer(
        types.MakeInteger(TIntegerType::U8));
    auto hashTableRefType = types.MakeReference(
        AsNamed(types, "HashTable", std::move(hashTableType)));
    auto ident = [&](const std::string& name) -> TExprPtr {
        return NQumir::MakeIntrusive<TIdentExpr>(loc, name);
    };
    auto number = [&](int64_t value) -> TExprPtr {
        auto result = NQumir::MakeIntrusive<TNumberExpr>(loc, value, types);
        result->Type = i64Type;
        return result;
    };
    auto binary = [&](const char* op, TExprPtr left, TExprPtr right) -> TExprPtr {
        return NQumir::MakeIntrusive<TBinaryExpr>(
            loc, TOperator(op), std::move(left), std::move(right));
    };
    auto outputAt = [&](size_t fieldIndex) -> TExprPtr {
        return NQumir::MakeIntrusive<TIndexExpr>(loc, ident("output_key_bytes"),
            number(static_cast<int64_t>(fieldIndex)));
    };

    std::vector<TParam> params = {
        NQumir::MakeIntrusive<TVarStmt>(loc, "ht", hashTableRefType),
        NQumir::MakeIntrusive<TVarStmt>(loc, "output_key_bytes", ptrI64Type),
        NQumir::MakeIntrusive<TVarStmt>(loc, "output_agg_bytes", ptrI64Type),
        NQumir::MakeIntrusive<TVarStmt>(loc, "output_capacity", i64Type),
    };
    std::vector<TExprPtr> body;
    body.push_back(NQumir::MakeIntrusive<TVarStmt>(loc, "size", i64Type));
    body.push_back(NQumir::MakeIntrusive<TAssignExpr>(loc, "size",
        NQumir::MakeIntrusive<TFieldAccessExpr>(loc, ident("ht"), "Size")));
    body.push_back(NQumir::MakeIntrusive<TIfExpr>(loc,
        binary("<", ident("output_capacity"), ident("size")),
        NQumir::MakeIntrusive<TBlockExpr>(loc, std::vector<TExprPtr>{
            NQumir::MakeIntrusive<TReturnExpr>(loc, number(-1))}), nullptr));
    body.push_back(NQumir::MakeIntrusive<TVarStmt>(loc, "group_keys", ptrKeyType));
    body.push_back(NQumir::MakeIntrusive<TAssignExpr>(loc, "group_keys",
        NQumir::MakeIntrusive<TCastExpr>(loc,
            NQumir::MakeIntrusive<TFieldAccessExpr>(loc, ident("ht"), "GroupKeys"),
            ptrKeyType)));

    for (size_t fieldIndex = 0; fieldIndex < key.Fields.size(); ++fieldIndex) {
        const auto logical = UnwrapNamedValueType(key.Fields[fieldIndex].Type);
        if (ContainsLogicalString(key.Fields[fieldIndex].Type) &&
            !TMaybeType<TStringType>(logical)) {
            throw std::logic_error(
                "GenGenericAggregateMeasureAst: nested variable-width output "
                "is not supported");
        }
        if (TMaybeType<TStringType>(logical)) {
            body.push_back(NQumir::MakeIntrusive<TArrayAssignExpr>(loc,
                "output_key_bytes", std::vector<TExprPtr>{
                    number(static_cast<int64_t>(fieldIndex))}, number(0)));
        } else if (TMaybeType<TBoolType>(logical)) {
            body.push_back(NQumir::MakeIntrusive<TArrayAssignExpr>(loc,
                "output_key_bytes",
                std::vector<TExprPtr>{number(static_cast<int64_t>(fieldIndex))},
                NQumir::MakeIntrusive<TCallExpr>(loc, ident("qdb_mask_bytes"),
                    std::vector<TExprPtr>{ident("size")})));
        } else {
            body.push_back(NQumir::MakeIntrusive<TArrayAssignExpr>(loc,
                "output_key_bytes",
                std::vector<TExprPtr>{number(static_cast<int64_t>(fieldIndex))},
                binary("*", ident("size"),
                    number(static_cast<int64_t>(key.Fields[fieldIndex].Size)))));
        }
    }

    if (HasStringReducer(layout)) {
        body.push_back(NQumir::MakeIntrusive<TVarStmt>(loc, "agg_buffers", ptrPtrI64Type));
        body.push_back(NQumir::MakeIntrusive<TAssignExpr>(loc, "agg_buffers",
            NQumir::MakeIntrusive<TFieldAccessExpr>(loc, ident("ht"), "AggBuffers")));
    }
    for (size_t i = 0; i < layout.Reducers.size(); ++i) {
        const auto& reducer = layout.Reducers[i];
        TExprPtr bytes;
        if (reducer.IsString()) {
            bytes = NQumir::MakeIntrusive<TCallExpr>(loc, ident("agg_string_measure"),
                std::vector<TExprPtr>{
                    NQumir::MakeIntrusive<TIndexExpr>(loc, ident("agg_buffers"),
                        number(static_cast<int64_t>(reducer.ExtraBufIdx))),
                    ident("size")});
        } else if (reducer.IsBool()) {
            bytes = NQumir::MakeIntrusive<TCallExpr>(loc, ident("qdb_mask_bytes"),
                std::vector<TExprPtr>{ident("size")});
        } else {
            bytes = binary("*", ident("size"), number(AggStateByteWidth(reducer)));
        }
        body.push_back(NQumir::MakeIntrusive<TArrayAssignExpr>(loc,
            "output_agg_bytes", std::vector<TExprPtr>{number(static_cast<int64_t>(i))},
            std::move(bytes)));
    }

    // The bytes of the string keys, summed over the groups: the swiss table's
    // dense keys, or the rows of a table in the row layout.
    const bool stringKey = std::ranges::any_of(key.Fields, [](const auto& field) {
        return static_cast<bool>(TMaybeType<TStringType>(UnwrapNamedValueType(field.Type)));
    });
    auto addKeyBytes = [&](const std::function<TExprPtr()>& keyAt) {
        std::vector<TExprPtr> stmts;
        for (size_t fieldIndex = 0; fieldIndex < key.Fields.size(); ++fieldIndex) {
            if (!TMaybeType<TStringType>(UnwrapNamedValueType(key.Fields[fieldIndex].Type))) {
                continue;
            }
            TExprPtr stored = NQumir::MakeIntrusive<TFieldAccessExpr>(
                loc, keyAt(), "key_" + std::to_string(fieldIndex));
            auto size = NQumir::MakeIntrusive<TFieldAccessExpr>(
                loc, std::move(stored), "Size");
            stmts.push_back(NQumir::MakeIntrusive<TArrayAssignExpr>(loc,
                "output_key_bytes",
                std::vector<TExprPtr>{number(static_cast<int64_t>(fieldIndex))},
                binary("+", outputAt(fieldIndex), std::move(size))));
        }
        return stmts;
    };
    std::vector<TExprPtr> swiss;
    swiss.push_back(NQumir::MakeIntrusive<TVarStmt>(loc, "slot", i64Type));
    swiss.push_back(NQumir::MakeIntrusive<TAssignExpr>(loc, "slot", number(0)));
    auto loop = addKeyBytes([&] {
        return NQumir::MakeIntrusive<TIndexExpr>(loc, ident("group_keys"), ident("slot"));
    });
    loop.push_back(NQumir::MakeIntrusive<TAssignExpr>(loc, "slot",
        binary("+", ident("slot"), number(1))));
    swiss.push_back(NQumir::MakeIntrusive<TWhileStmtExpr>(loc,
        binary("<", ident("slot"), ident("size")),
        NQumir::MakeIntrusive<TBlockExpr>(loc, std::move(loop))));
    if (rows && stringKey) {
        auto rowStmts = addKeyBytes([&] { return NOz::Index("row_key", number(0)); });
        rowStmts.insert(rowStmts.begin(), {
            NOz::Var("row_key", ptrKeyType),
            NOz::Assign("row_key", NOz::Cast(NOz::Add(
                NOz::Cast(NOz::Ident("row"), i64Type), number(rows->KeyOffset)), ptrKeyType)),
        });
        rowStmts.push_back(NOz::Assign("row", NOz::Call("ra_next_row",
            {NOz::Field("ht", "RowArena"), NOz::Ident("b"), NOz::Ident("end"), NOz::Ident("row")})));
        body.push_back(NOz::If(NOz::Call("agr_active", {NOz::Ident("ht")}), NOz::Block({
            NOz::Var("b", i64Type),
            NOz::Var("end", i64Type),
            NOz::Var("row", ptrU8Type),
            NOz::Assign("row", NOz::Call("ra_first_row",
                {NOz::Field("ht", "RowArena"), NOz::Ident("b"), NOz::Ident("end")})),
            NOz::While(binary("!=", NOz::Cast(NOz::Ident("row"), i64Type), number(0)),
                NOz::Block(std::move(rowStmts))),
        }), NOz::Block(std::move(swiss))));
    } else {
        body.insert(body.end(), swiss.begin(), swiss.end());
    }
    body.push_back(NQumir::MakeIntrusive<TReturnExpr>(loc, ident("size")));

    auto function = NQumir::MakeIntrusive<TFunDecl>(loc, "agg_measure_outputs",
        std::vector<TGenericParam>{},
        std::move(params), NQumir::MakeIntrusive<TBlockExpr>(loc, std::move(body)),
        i64Type);
    return NQumir::MakeIntrusive<TBlockExpr>(
        loc, std::vector<TExprPtr>{std::move(function)});
}

std::vector<NQumir::NAst::TExprPtr> GenReducerFunDecls(
    NQumir::NAst::TTypeFactory& types,
    const TAggReducerLayout& layout)
{
    using namespace NQumir::NAst;
    NQumir::TLocation loc{};

    auto i64Type = types.MakeInteger();
    auto u64Type = types.MakeInteger(TIntegerType::U64);
    auto f64Type = types.MakeFloat();
    auto boolType = types.Make<TBoolType>();
    auto voidType = types.Make<TVoidType>();
    auto ptrI64Type = types.MakePointer(i64Type);
    auto binIntType = BinIntStorageType(types);

    auto ident = [&](const std::string& name) {
        return NQumir::MakeIntrusive<TIdentExpr>(loc, name);
    };
    auto numI64 = [&](int64_t value) -> TExprPtr {
        auto expr = NQumir::MakeIntrusive<TNumberExpr>(loc, value, types);
        expr->Type = i64Type;
        return expr;
    };
    auto binary = [&](const char* op, TExprPtr l, TExprPtr r) -> TExprPtr {
        return NQumir::MakeIntrusive<TBinaryExpr>(loc, TOperator(op), std::move(l), std::move(r));
    };
    auto block = [&](std::vector<TExprPtr> stmts) -> NQumir::TIntrusivePtr<TBlockExpr> {
        return NQumir::MakeIntrusive<TBlockExpr>(loc, std::move(stmts));
    };
    // buf[dense_slot]
    auto slotOf = [&](const std::string& buf) -> TExprPtr {
        return NQumir::MakeIntrusive<TIndexExpr>(loc, ident(buf), ident("dense_slot"));
    };
    // buf[dense_slot] = value
    auto storeSlot = [&](const std::string& buf, TExprPtr value) -> TExprPtr {
        return NQumir::MakeIntrusive<TArrayAssignExpr>(loc, buf,
            std::vector<TExprPtr>{ident("dense_slot")}, std::move(value));
    };
    auto bitcast = [&](TExprPtr e, TTypePtr type) -> TExprPtr {
        return NQumir::MakeIntrusive<TBitcastExpr>(loc,
            std::move(e),
            type);
    };
    auto cast = [&](TExprPtr e, TTypePtr type) -> TExprPtr {
        return NQumir::MakeIntrusive<TCastExpr>(loc, std::move(e), std::move(type));
    };
    auto field = [&](TExprPtr object, const std::string& name) -> TExprPtr {
        return NQumir::MakeIntrusive<TFieldAccessExpr>(loc, std::move(object), name);
    };
    // A BinInt is an i128; aggregate state still lives in two i64 slot words,
    // so it is split and reassembled here rather than read as struct fields.
    auto i128Type = types.MakeInteger(TIntegerType::I128);
    auto shift64 = [&]() -> TExprPtr {
        auto value = NQumir::MakeIntrusive<TNumberExpr>(loc, int64_t{64}, types);
        value->Type = i128Type;
        return value;
    };
    auto binInt = [&](TExprPtr lo, TExprPtr hi) -> TExprPtr {
        // The low half must not sign-extend, so it goes through u64 first.
        auto loWide = cast(cast(std::move(lo), u64Type), i128Type);
        auto hiWide = binary("<<", cast(std::move(hi), i128Type), shift64());
        return NQumir::MakeIntrusive<TStructConstructExpr>(loc, binIntType,
            std::vector<TExprPtr>{binary("|", std::move(hiWide), std::move(loWide))},
            std::vector<std::string>{"V"});
    };
    auto storeBinInt = [&](const std::string& loBuf,
                           const std::string& hiBuf) -> std::vector<TExprPtr> {
        auto raw = [&]() -> TExprPtr { return field(ident("next"), "V"); };
        return {
            storeSlot(loBuf, cast(raw(), i64Type)),
            storeSlot(hiBuf, cast(binary(">>", raw(), shift64()), i64Type)),
        };
    };
    auto binIntAccumulate = [&](const std::string& func,
                                TExprPtr seed) -> TExprPtr {
        if (func == "sum") {
            return binary("+", ident("prev"), ident("value"));
        }
        if (func == "min") {
            return NQumir::MakeIntrusive<TIfExpr>(loc, std::move(seed),
                ident("value"),
                NQumir::MakeIntrusive<TIfExpr>(loc,
                    binary("<", ident("value"), ident("prev")),
                    ident("value"), ident("prev")));
        }
        if (func == "max") {
            return NQumir::MakeIntrusive<TIfExpr>(loc, std::move(seed),
                ident("value"),
                NQumir::MakeIntrusive<TIfExpr>(loc,
                    binary(">", ident("value"), ident("prev")),
                    ident("value"), ident("prev")));
        }
        throw std::logic_error(
            "GenReducerFunDecls: unsupported BinInt aggregate: " + func);
    };

    std::vector<TExprPtr> result;
    result.reserve(layout.Reducers.size());
    for (size_t i = 0; i < layout.Reducers.size(); ++i) {
        const auto& r = layout.Reducers[i];
        const std::string& func = r.Func;
        const std::string name = "reduce_" + std::to_string(i);

        if (r.IsString()) {
            continue;
        }

        if (r.IsBinInt()) {
            const std::string loBuf = "lo_buf";
            const std::string hiBuf = "hi_buf";
            std::vector<TParam> params = {
                NQumir::MakeIntrusive<TVarStmt>(loc, loBuf, ptrI64Type),
                NQumir::MakeIntrusive<TVarStmt>(loc, hiBuf, ptrI64Type),
                NQumir::MakeIntrusive<TVarStmt>(loc, "dense_slot", i64Type),
            };
            if (r.NeedsValidity) {
                params.push_back(NQumir::MakeIntrusive<TVarStmt>(loc, "valid_buf", ptrI64Type));
            }
            params.push_back(NQumir::MakeIntrusive<TVarStmt>(loc, "value", binIntType));
            if (r.NeedsValidity) {
                params.push_back(NQumir::MakeIntrusive<TVarStmt>(loc, "value_is_valid", boolType));
            } else {
                params.push_back(NQumir::MakeIntrusive<TVarStmt>(loc, "is_new", boolType));
            }

            std::vector<TExprPtr> stmts = {
                NQumir::MakeIntrusive<TVarStmt>(loc, "prev", binIntType),
                NQumir::MakeIntrusive<TAssignExpr>(loc, "prev",
                    binInt(slotOf(loBuf), slotOf(hiBuf))),
                NQumir::MakeIntrusive<TVarStmt>(loc, "next", binIntType),
            };
            if (r.NeedsValidity) {
                auto stores = storeBinInt(loBuf, hiBuf);
                std::vector<TExprPtr> inner = {
                    NQumir::MakeIntrusive<TAssignExpr>(loc, "next",
                        binIntAccumulate(func,
                            binary("==", slotOf("valid_buf"), numI64(0)))),
                };
                inner.insert(inner.end(),
                    std::make_move_iterator(stores.begin()),
                    std::make_move_iterator(stores.end()));
                inner.push_back(storeSlot("valid_buf",
                    binary("+", slotOf("valid_buf"), numI64(1))));
                stmts.push_back(NQumir::MakeIntrusive<TIfExpr>(loc, ident("value_is_valid"),
                    block(std::move(inner)), nullptr));
            } else {
                stmts.push_back(NQumir::MakeIntrusive<TAssignExpr>(loc, "next",
                    binIntAccumulate(func, ident("is_new"))));
                auto stores = storeBinInt(loBuf, hiBuf);
                stmts.insert(stmts.end(),
                    std::make_move_iterator(stores.begin()),
                    std::make_move_iterator(stores.end()));
            }
            result.push_back(NQumir::MakeIntrusive<TFunDecl>(loc, name,
                std::vector<TGenericParam>{},
                std::move(params), block(std::move(stmts)), voidType));
            continue;
        }

        // Shape A: scalar accumulator over a single i64 buffer slot. Used for
        // the whole non-nullable-argument path and for count(*). Byte-identical
        // to the historical reducer contract.
        if (!r.NeedsValidity) {
            std::vector<TParam> params = {
                NQumir::MakeIntrusive<TVarStmt>(loc, "prev", i64Type),
                NQumir::MakeIntrusive<TVarStmt>(loc, "value", i64Type),
                NQumir::MakeIntrusive<TVarStmt>(loc, "is_new", boolType),
            };
            TExprPtr resultExpr;
            if (r.IsFloat()) {
                // f64 reducer: states/values are carried as i64 bits, so we
                // bitcast to f64, run f64 arithmetic, and bitcast back to i64.
                auto prevF = bitcast(ident("prev"), f64Type);
                auto valueF = bitcast(ident("value"), f64Type);
                if (func == "sum") {
                    resultExpr = bitcast(binary("+", prevF, valueF), i64Type);
                } else if (func == "min") {
                    resultExpr = bitcast(NQumir::MakeIntrusive<TIfExpr>(loc, ident("is_new"),
                        valueF,
                        NQumir::MakeIntrusive<TIfExpr>(loc, binary("<", valueF, prevF),
                            valueF, prevF)), i64Type);
                } else if (func == "max") {
                    resultExpr = bitcast(NQumir::MakeIntrusive<TIfExpr>(loc, ident("is_new"),
                        valueF,
                        NQumir::MakeIntrusive<TIfExpr>(loc, binary(">", valueF, prevF),
                            valueF, prevF)), i64Type);
                } else {
                    throw std::logic_error(
                        "GenReducerFunDecls: unsupported float aggregate: " + func);
                }
            } else if (func == "count") {
                resultExpr = binary("+", ident("prev"), numI64(1));
            } else if (func == "sum") {
                resultExpr = binary("+", ident("prev"), ident("value"));
            } else if (func == "min") {
                resultExpr = NQumir::MakeIntrusive<TIfExpr>(loc, ident("is_new"), ident("value"),
                    NQumir::MakeIntrusive<TIfExpr>(loc, binary("<", ident("value"), ident("prev")),
                        ident("value"), ident("prev")));
            } else if (func == "max") {
                resultExpr = NQumir::MakeIntrusive<TIfExpr>(loc, ident("is_new"), ident("value"),
                    NQumir::MakeIntrusive<TIfExpr>(loc, binary(">", ident("value"), ident("prev")),
                        ident("value"), ident("prev")));
            } else {
                throw std::logic_error(
                    "GenReducerFunDecls: unknown aggregate function: " + func);
            }
            auto body = block({NQumir::MakeIntrusive<TReturnExpr>(loc, std::move(resultExpr))});
            result.push_back(NQumir::MakeIntrusive<TFunDecl>(loc, name,
                std::vector<TGenericParam>{},
                std::move(params), std::move(body), i64Type));
            continue;
        }

        // Shape B-count: count(arg) with a nullable argument. Only counts rows
        // whose argument is non-null; count(*) never reaches here (HasArg false).
        if (func == "count") {
            std::vector<TParam> params = {
                NQumir::MakeIntrusive<TVarStmt>(loc, "buf", ptrI64Type),
                NQumir::MakeIntrusive<TVarStmt>(loc, "dense_slot", i64Type),
                NQumir::MakeIntrusive<TVarStmt>(loc, "value_is_valid", boolType),
            };
            auto body = block({
                NQumir::MakeIntrusive<TIfExpr>(loc, ident("value_is_valid"),
                    block({storeSlot("buf", binary("+", slotOf("buf"), numI64(1)))}),
                    nullptr),
            });
            result.push_back(NQumir::MakeIntrusive<TFunDecl>(loc, name,
                std::vector<TGenericParam>{},
                std::move(params), std::move(body), voidType));
            continue;
        }

        // Shape B-agg: sum/min/max with a nullable argument. valid_buf tracks the
        // number of non-null contributions seen so far; the first valid value
        // seeds buf, and only later values accumulate/compare (so min/max never
        // fold against the zero-initialized buffer).
        std::vector<TParam> params = {
            NQumir::MakeIntrusive<TVarStmt>(loc, "buf", ptrI64Type),
            NQumir::MakeIntrusive<TVarStmt>(loc, "valid_buf", ptrI64Type),
            NQumir::MakeIntrusive<TVarStmt>(loc, "dense_slot", i64Type),
            NQumir::MakeIntrusive<TVarStmt>(loc, "value", i64Type),
            NQumir::MakeIntrusive<TVarStmt>(loc, "value_is_valid", boolType),
        };
        TExprPtr accumulate;
        if (r.IsFloat()) {
            // States/values carried as i64 bits: bitcast to f64, op, bitcast back.
            auto prevF = bitcast(slotOf("buf"), f64Type);
            auto valueF = bitcast(ident("value"), f64Type);
            if (func == "sum") {
                accumulate = storeSlot("buf", bitcast(binary("+", prevF, valueF), i64Type));
            } else if (func == "min") {
                accumulate = NQumir::MakeIntrusive<TIfExpr>(loc, binary("<", valueF, prevF),
                    block({storeSlot("buf", ident("value"))}), nullptr);
            } else if (func == "max") {
                accumulate = NQumir::MakeIntrusive<TIfExpr>(loc, binary(">", valueF, prevF),
                    block({storeSlot("buf", ident("value"))}), nullptr);
            } else {
                throw std::logic_error(
                    "GenReducerFunDecls: unsupported float aggregate: " + func);
            }
        } else if (func == "sum") {
            accumulate = storeSlot("buf", binary("+", slotOf("buf"), ident("value")));
        } else if (func == "min") {
            accumulate = NQumir::MakeIntrusive<TIfExpr>(loc,
                binary("<", ident("value"), slotOf("buf")),
                block({storeSlot("buf", ident("value"))}), nullptr);
        } else if (func == "max") {
            accumulate = NQumir::MakeIntrusive<TIfExpr>(loc,
                binary(">", ident("value"), slotOf("buf")),
                block({storeSlot("buf", ident("value"))}), nullptr);
        } else {
            throw std::logic_error(
                "GenReducerFunDecls: unknown aggregate function: " + func);
        }
        auto seedOrAccumulate = NQumir::MakeIntrusive<TIfExpr>(loc,
            binary("==", slotOf("valid_buf"), numI64(0)),
            block({storeSlot("buf", ident("value"))}),
            block({std::move(accumulate)}));
        auto inner = block({
            std::move(seedOrAccumulate),
            storeSlot("valid_buf", binary("+", slotOf("valid_buf"), numI64(1))),
        });
        auto body = block({
            NQumir::MakeIntrusive<TIfExpr>(loc, ident("value_is_valid"),
                std::move(inner), nullptr),
        });
        result.push_back(NQumir::MakeIntrusive<TFunDecl>(loc, name,
            std::vector<TGenericParam>{},
            std::move(params), std::move(body), voidType));
    }
    return result;
}

NQumir::NAst::TExprPtr GenApplyReducersFunDecl(NQumir::NAst::TTypeFactory& types, const TAggReducerLayout& layout)
{
    using namespace NQumir::NAst;
    NQumir::TLocation loc{};

    auto i64Type = types.MakeInteger();
    auto boolType = types.Make<TBoolType>();
    auto ptrI64Type = types.MakePointer(i64Type);
    auto ptrPtrI64Type = types.MakePointer(ptrI64Type);

    auto ident = [&](const std::string& name) {
        return NQumir::MakeIntrusive<TIdentExpr>(loc, name);
    };
    auto numI64 = [&](int64_t value) -> TExprPtr {
        auto expr = NQumir::MakeIntrusive<TNumberExpr>(loc, value, types);
        expr->Type = i64Type;
        return expr;
    };
    auto bindBuffer = [&](const std::string& name, int index, std::vector<TExprPtr>& out) {
        out.push_back(NQumir::MakeIntrusive<TVarStmt>(loc, name, ptrI64Type));
        out.push_back(NQumir::MakeIntrusive<TAssignExpr>(loc, name,
            NQumir::MakeIntrusive<TIndexExpr>(loc, ident("agg_buffers"),
                numI64(static_cast<int64_t>(index)))));
    };

    std::vector<TParam> params = {
        NQumir::MakeIntrusive<TVarStmt>(loc, "agg_buffers", ptrPtrI64Type),
        NQumir::MakeIntrusive<TVarStmt>(loc, "dense_slot", i64Type),
        NQumir::MakeIntrusive<TVarStmt>(loc, "value", i64Type),
        NQumir::MakeIntrusive<TVarStmt>(loc, "value_is_valid", boolType),
        NQumir::MakeIntrusive<TVarStmt>(loc, "is_new", boolType),
    };

    std::vector<TExprPtr> stmts;
    for (size_t i = 0; i < layout.Reducers.size(); ++i) {
        const auto& r = layout.Reducers[i];
        const std::string bufName = "buf_" + std::to_string(i);
        const std::string reduceName = "reduce_" + std::to_string(i);
        bindBuffer(bufName, r.ValueBufIdx, stmts);
        if (r.IsBinInt() || r.IsString()) {
            // Legacy aht_update/agg_apply_reducers carries a single i64 value.
            // Wide/string aggregation is handled by the fused dispatch path, which
            // materializes typed per-column values before calling reducers.
            continue;
        }

        if (!r.NeedsValidity) {
            // Shape A: out-of-line scalar reducer; capture and store the result.
            auto prev = NQumir::MakeIntrusive<TIndexExpr>(loc, ident(bufName), ident("dense_slot"));
            auto call = NQumir::MakeIntrusive<TCallExpr>(loc, ident(reduceName),
                std::vector<TExprPtr>{prev, ident("value"), ident("is_new")});
            stmts.push_back(NQumir::MakeIntrusive<TArrayAssignExpr>(loc, bufName,
                std::vector<TExprPtr>{ident("dense_slot")}, call));
            continue;
        }

        if (r.Func == "count") {
            // Shape B-count: in-place reducer, no return value.
            stmts.push_back(NQumir::MakeIntrusive<TCallExpr>(loc, ident(reduceName),
                std::vector<TExprPtr>{
                    ident(bufName), ident("dense_slot"), ident("value_is_valid")}));
            continue;
        }

        // Shape B-agg: in-place reducer over value buffer + valid-count buffer.
        const std::string validName = "validbuf_" + std::to_string(i);
        bindBuffer(validName, r.ValidBufIdx, stmts);
        stmts.push_back(NQumir::MakeIntrusive<TCallExpr>(loc, ident(reduceName),
            std::vector<TExprPtr>{
                ident(bufName), ident(validName), ident("dense_slot"),
                ident("value"), ident("value_is_valid")}));
    }

    auto body = NQumir::MakeIntrusive<TBlockExpr>(loc, std::move(stmts));
    return NQumir::MakeIntrusive<TFunDecl>(loc, "agg_apply_reducers",
        std::vector<TGenericParam>{},
        std::move(params), std::move(body), types.Make<TVoidType>());
}

} // namespace NKernel
} // namespace NQdb
