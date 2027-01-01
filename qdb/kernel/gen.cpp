#include <qdb/kernel/gen.h>
#include <qdb/kernel/builder.h>
#include <qdb/kernel/column_value.h>
#include <qdb/io/rowset.h>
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

using namespace NQumir::NAst::NLiterals;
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
        // A kernel parameter is a raw pointer and an SQL value never is: see KernelParamIdent.
        if (auto it = values.find(ident.Cast()->Name);
            it != values.end() && !TMaybeType<TPointerType>(ident.Cast()->Type))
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
    TExprPtr result = NOz::Ident(root);
    for (const auto& field : path) {
        result = NOz::Field(std::move(result), field);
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
    auto number = [&](int64_t value) {
        return NOz::TypedInt(types, value, bitsType);
    };
    auto bitcast = [&](TExprPtr e, TTypePtr type) -> TExprPtr {
        return NQumir::MakeIntrusive<TBitcastExpr>(loc,
            std::move(e),
            std::move(type));
    };
    auto masked = [&](int64_t mask) -> TExprPtr {
        return NOz::Bin("&"_op, bitcast(KeyValueExpr(root, path), bitsType), number(mask));
    };
    auto isZero = NOz::Bin("=="_op, masked(absMask), number(0));
    auto isNaN = NOz::Bin("&&"_op, 
        NOz::Bin("=="_op, masked(expMask), number(expMask)),
        NOz::Bin("!="_op, masked(fracMask), number(0)));
    return NOz::If(std::move(isZero), number(0),
        NOz::If(std::move(isNaN), number(quietNaN), bitcast(KeyValueExpr(root, path), bitsType)));
}

// The `valid_<i>` companion of the key field `key_<i>`; empty when the struct has none.
std::string ValidityFieldName(
    const NQumir::NAst::TStructType& structure, const std::string& fieldName)
{
    if (!fieldName.starts_with("key_")) {
        return {};
    }
    auto name = "valid_" + fieldName.substr(std::string("key_").size());
    const bool found = std::ranges::any_of(
        structure.Fields, [&](const auto& field) { return field.first == name; });
    return found ? name : std::string{};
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
    auto named = TMaybeType<TNamedType>(originalType);
    if (named && (named.Cast()->Name == "StringView" ||
                  named.Cast()->Name == "OwnedString" ||
                  named.Cast()->Name == "DictKey" ||
                  named.Cast()->Name == "DictString")) {
        // qdb_dict_hash equals qdb_string_hash of the entry: a code meets its stored string.
        const char* hash = named.Cast()->Name == "DictString" ? "qdb_dict_hash" : "qdb_string_hash";
        return NOz::Cast(NOz::Call(hash, {KeyValueExpr(root, path)}), types.MakeInteger(TIntegerType::U64));
    }
    auto u64Type = types.MakeInteger(TIntegerType::U64);
    auto number = [&](int64_t value) {
        return NOz::TypedInt(types, value, u64Type);
    };
    auto assign = [&](const std::string& name, TExprPtr value) {
        body.push_back(NOz::Assign(name, std::move(value)));
    };
    auto mixU64 = [&](const std::string& name) {
        assign(name, NOz::Bin("^"_op, NOz::Ident(name),
            NOz::Bin(">>"_op, NOz::Ident(name), number(12))));
        assign(name, NOz::Bin("^"_op, NOz::Ident(name),
            NOz::Bin("<<"_op, NOz::Ident(name), number(25))));
        assign(name, NOz::Bin("^"_op, NOz::Ident(name),
            NOz::Bin(">>"_op, NOz::Ident(name), number(27))));
        assign(name, NOz::Bin("*"_op, NOz::Ident(name), number(2685821657736338717LL)));
    };

    if (IsBinIntStorageType(originalType)) {
        const std::string loName = "key_hash_" + std::to_string(nextTemporary++);
        const std::string hiName = "key_hash_" + std::to_string(nextTemporary++);
        const std::string name = "key_hash_" + std::to_string(nextTemporary++);
        body.push_back(NOz::Var(loName, u64Type));
        body.push_back(NOz::Var(hiName, u64Type));
        body.push_back(NOz::Var(name, u64Type));
        auto i128Type = types.MakeInteger(TIntegerType::I128);
        auto raw = [&]() -> TExprPtr {
            return NOz::Field(KeyValueExpr(root, path), "V");
        };
        assign(loName, NOz::Cast(raw(), u64Type));
        assign(hiName, NOz::Cast(NOz::Bin(">>"_op, raw(), NOz::TypedInt(types, 64, i128Type)), u64Type));
        mixU64(loName);
        mixU64(hiName);
        auto combined = NOz::Bin("+"_op, NOz::Ident(hiName), number(-7046029254386353131LL));
        combined = NOz::Bin("+"_op, std::move(combined),
            NOz::Bin("<<"_op, NOz::Ident(loName), number(6)));
        combined = NOz::Bin("+"_op, std::move(combined),
            NOz::Bin(">>"_op, NOz::Ident(loName), number(2)));
        assign(name, NOz::Bin("^"_op, NOz::Ident(loName), std::move(combined)));
        return NOz::Ident(name);
    }

    const auto type = UnwrapNamedValueType(originalType);

    if (auto integer = MaybeIntegerType(type)) {
        const std::string name = "key_hash_" + std::to_string(nextTemporary++);
        body.push_back(NOz::Var(name, u64Type));
        auto unsignedType = types.MakeInteger(
            UnsignedIntegerKind(integer.Cast()->Width));
        auto bits = NOz::Cast(KeyValueExpr(root, path), std::move(unsignedType));
        assign(name, NOz::Cast(std::move(bits), u64Type));
        mixU64(name);
        return NOz::Ident(name);
    }

    if (TMaybeType<TBoolType>(type)) {
        const std::string name = "key_hash_" + std::to_string(nextTemporary++);
        body.push_back(NOz::Var(name, u64Type));
        assign(name, NOz::Cast(KeyValueExpr(root, path), u64Type));
        assign(name, NOz::Bin("*"_op, NOz::Ident(name), number(2685821657736338717LL)));
        return NOz::Ident(name);
    }

    if (TMaybeType<TFloatType>(type)) {
        const std::string name = "key_hash_" + std::to_string(nextTemporary++);
        body.push_back(NOz::Var(name, u64Type));
        TExprPtr bits = CanonicalFloatBits(types, type, root, path);
        if (FixedValueWidth(type) == 4) {
            bits = NOz::Cast(std::move(bits), u64Type);
        }
        assign(name, std::move(bits));
        mixU64(name);
        return NOz::Ident(name);
    }

    if (auto structure = TMaybeType<TStructType>(type)) {
        const std::string name = "key_hash_" + std::to_string(nextTemporary++);
        body.push_back(NOz::Var(name, u64Type));
        assign(name, number(0));
        for (const auto& [fieldName, fieldType] : structure.Cast()->Fields) {
            path.push_back(fieldName);
            auto fieldHash = HashKeyValue(
                types, fieldType, root, path, body, nextTemporary);
            path.pop_back();
            const auto validityName = ValidityFieldName(*structure.Cast(), fieldName);
            if (!validityName.empty()) {
                auto validPath = path;
                validPath.push_back(validityName);
                fieldHash = NOz::If(KeyValueExpr(root, validPath), std::move(fieldHash), number(0));
            }
            // boost-style ordered combine over already mixed field hashes.
            auto combined = NOz::Bin("+"_op, std::move(fieldHash), number(-7046029254386353131LL));
            combined = NOz::Bin("+"_op, std::move(combined),
                NOz::Bin("<<"_op, NOz::Ident(name), number(6)));
            combined = NOz::Bin("+"_op, std::move(combined),
                NOz::Bin(">>"_op, NOz::Ident(name), number(2)));
            assign(name, NOz::Bin("^"_op, NOz::Ident(name), std::move(combined)));
        }
        return NOz::Ident(name);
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
    auto leftNamed = TMaybeType<TNamedType>(leftType);
    auto rightNamed = TMaybeType<TNamedType>(rightType);
    const bool leftString = leftNamed &&
        (leftNamed.Cast()->Name == "StringView" ||
         leftNamed.Cast()->Name == "OwnedString");
    const bool rightString = rightNamed &&
        (rightNamed.Cast()->Name == "StringView" ||
         rightNamed.Cast()->Name == "OwnedString");
    auto equalLeaves = [&]() {
        return NOz::Bin("=="_op, KeyValueExpr("left", path), KeyValueExpr("right", path));
    };
    const bool leftCode = IsDictStringValueType(leftType);
    const bool rightCode = IsDictStringValueType(rightType);
    // A stored key of an interned column compares by its code (qdb_dict_eq overloads).
    if ((leftCode || IsDictKeyType(leftType)) && (rightCode || IsDictKeyType(rightType))) {
        const bool swap = leftCode && !rightCode;
        return NOz::Call("qdb_dict_eq", {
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
            return code ? NOz::Call("qdb_dict_view", {std::move(value)}) : value;
        };
        return NOz::Call("qdb_string_equal", {side("left", leftCode), side("right", rightCode)});
    }
    if (IsBinIntStorageType(leftType) || IsBinIntStorageType(rightType)) {
        if (!IsBinIntStorageType(leftType) || !IsBinIntStorageType(rightType)) {
            throw std::logic_error(
                "GenKeyOperationFunDecls: mismatched BinInt key leaves");
        }
        return equalLeaves();
    }
    const auto left = UnwrapNamedValueType(leftType);
    const auto right = UnwrapNamedValueType(rightType);
    if ((MaybeIntegerType(left) && MaybeIntegerType(right)) ||
        (TMaybeType<TBoolType>(left) && TMaybeType<TBoolType>(right)))
    {
        return equalLeaves();
    }
    if (TMaybeType<TFloatType>(left) && TMaybeType<TFloatType>(right)) {
        if (FixedValueWidth(left) != FixedValueWidth(right)) {
            throw std::logic_error(
                "GenKeyOperationFunDecls: mismatched float key widths");
        }
        return NOz::Bin("=="_op, 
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
            const auto validityName = ValidityFieldName(*leftStruct.Cast(), fieldName);
            if (!validityName.empty()) {
                auto validPath = path;
                validPath.push_back(validityName);
                fieldEqual = NOz::Bin("||"_op, 
                    NOz::Unary("!"_op, KeyValueExpr("left", validPath)),
                    std::move(fieldEqual));
            }
            result = result
                ? NOz::Bin("&&"_op, std::move(result), std::move(fieldEqual))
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
    auto zero = [&]() {
        return NOz::Int(types, 0);
    };
    if (IsStringHandleType(originalType)) {
        return NOz::Field(KeyValueExpr(root, path), "Size");
    }
    if (IsDictStringValueType(originalType)) {
        return NOz::Field(NOz::Call("qdb_dict_view", {KeyValueExpr(root, path)}), "Size");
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
            const auto validityName = ValidityFieldName(*structure.Cast(), fieldName);
            if (!validityName.empty()) {
                auto validPath = path;
                validPath.push_back(validityName);
                fieldBytes = NOz::If(KeyValueExpr(root, validPath), std::move(fieldBytes), zero());
            }
            result = NOz::Bin("+"_op, std::move(result), std::move(fieldBytes));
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
    // A code is copied as the string of its entry. A NULL row has code 0, whose entry
    // may be any string: it copies nothing, as KeyOwnedBytesExpr counts nothing for it.
    const bool code = IsDictStringValueType(lookupType);
    std::string viewName;
    // A DictKey keeps the code of its string in the query's TStringCodes, -1 for NULL.
    std::string codeName;
    if (IsDictKeyType(storedType)) {
        codeName = "owned_code_" + std::to_string(nextTemporary++);
        body.push_back(NOz::Var(codeName, i64Type));
        body.push_back(NOz::Assign(codeName, IsDictKeyType(lookupType)
            ? NOz::Field(KeyValueExpr(root, path), "Code")
            : NOz::Int(types, -1)));
    }
    if (code && IsStringHandleType(storedType)) {
        viewName = "owned_view_" + std::to_string(nextTemporary++);
        auto view = NOz::Call("qdb_dict_view", {KeyValueExpr(root, path)});
        body.push_back(NOz::Var(viewName, NQumir::NRegistry::QumirDbNamedType(types, "StringView")));
        std::vector<TExprPtr> taken{NOz::Assign(viewName, std::move(view))};
        if (!codeName.empty()) {
            taken.push_back(NOz::Assign(codeName, NOz::Call("qdb_dict_code", {KeyValueExpr(root, path)})));
        }
        if (validPath.empty()) {
            for (auto& stmt : taken) {
                body.push_back(std::move(stmt));
            }
        } else {
            auto zero = NOz::Int(types, 0);
            body.push_back(NOz::Assign(viewName,
                NOz::Call("qdb_sv_from_ptr", {NOz::Cast(zero, ptrU8Type), zero})));
            body.push_back(NOz::If(KeyValueExpr(root, validPath), NOz::Block(std::move(taken))));
        }
    }
    auto field = [&](const std::string& name) -> TExprPtr {
        return NOz::Field(viewName.empty() ? KeyValueExpr(root, path) : NOz::Ident(viewName), name);
    };

    if ((IsStringHandleType(lookupType) || code) && IsStringHandleType(storedType)) {
        const std::string dataName =
            "owned_data_" + std::to_string(nextTemporary++);
        const std::string valueName =
            "owned_value_" + std::to_string(nextTemporary++);
        const std::string copyName =
            "owned_copy_" + std::to_string(nextTemporary++);
        body.push_back(NOz::Var(dataName, ptrU8Type));
        auto address = NOz::Bin("+"_op, NOz::Cast(NOz::Ident("owned_buffer"), i64Type),
            NOz::Ident("owned_offset"));
        body.push_back(NOz::Assign(dataName, NOz::Cast(std::move(address), ptrU8Type)));
        body.push_back(NOz::Var(copyName, i64Type));
        body.push_back(NOz::Assign(copyName,
            NOz::Call("qdb_string_copy_bytes", {NOz::Ident(dataName), field("Data"), field("Size")})));
        body.push_back(NOz::Var(valueName, storedType));
        std::vector<TExprPtr> fields{NOz::Ident(dataName), field("Size")};
        if (!codeName.empty()) {
            fields.push_back(NOz::Ident(codeName));
        }
        body.push_back(NOz::Assign(valueName,
            NQumir::MakeIntrusive<TStructConstructExpr>(loc, storedType, std::move(fields))));
        body.push_back(NOz::Assign("owned_offset", NOz::Bin("+"_op, NOz::Ident("owned_offset"), field("Size"))));
        return NOz::Ident(valueName);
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
            const auto validityName = ValidityFieldName(*lookupStruct.Cast(), fieldName);
            auto validPath = path;
            if (!validityName.empty()) {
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

NQumir::NAst::TExprPtr ZeroValueExpr(
    NQumir::NAst::TTypeFactory& types,
    const NQumir::NAst::TTypePtr& originalType)
{
    using namespace NQumir::NAst;
    NQumir::TLocation loc{};
    auto i64Type = types.MakeInteger(TIntegerType::I64);
    auto zero = NOz::TypedInt(types, 0, i64Type);
    if (IsBinIntStorageType(originalType)) {
        auto zeroI128 = NOz::TypedInt(types, 0, types.MakeInteger(TIntegerType::I128));
        return NQumir::MakeIntrusive<TStructConstructExpr>(loc, originalType,
            std::vector<TExprPtr>{std::move(zeroI128)},
            std::vector<std::string>{"V"});
    }
    auto type = UnwrapNamedValueType(originalType);
    if (MaybeIntegerType(type)) {
        return NOz::TypedInt(types, 0, originalType);
    }
    if (TMaybeType<TFloatType>(type) || TMaybeType<TBoolType>(type) ||
        TMaybeType<TPointerType>(type)) {
        return NOz::Cast(std::move(zero), originalType);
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
        body.push_back(NOz::Return(NOz::Cast(std::move(value), i64Type)));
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
            NOz::Return(EqualKeyValue(types, leftType, rightType, path)),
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
            std::vector<TExprPtr>{NOz::Return(std::move(bytesExpr))}),
        i64Type);
    bytes->Type = types.MakeFunction(
        std::vector<TTypePtr>{key.LookupType}, i64Type);
    bytes->Cacheable = true;

    std::vector<TExprPtr> cloneBody;
    TExprPtr cloneValue;
    if (key.HasDistinctLookupType()) {
        auto offset = NQumir::MakeIntrusive<TVarStmt>(loc, "owned_offset", i64Type);
        offset->Init() = NOz::Int(types, 0);
        cloneBody.push_back(std::move(offset));
        size_t nextTemporary = 0;
        path.clear();
        cloneValue = CloneKeyValue(types, key.LookupType, key.StoredType,
            "key", path, cloneBody, nextTemporary);
    } else {
        cloneValue = NOz::Ident("key");
    }
    cloneBody.push_back(
        NOz::Return(std::move(cloneValue)));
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

// An operand can be NULL without a nullable column: `CASE WHEN k = 1 THEN 'a' END LIKE 'a%'`.
bool HasNullableCast(const NQumir::NAst::TExprPtr& expr) {
    using namespace NQumir::NAst;
    if (!expr) {
        return false;
    }
    if (TMaybeNode<TCastExpr>(expr) && IsNullableType(expr->Type)) {
        return true;
    }
    return std::ranges::any_of(expr->Children(), [](const auto& child) {
        return HasNullableCast(child);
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
    return NOz::Cast(structLit, MakeNullableType(types, valueType));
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
    "qdb_sql_null", "qdb_is_null", "qdb_is_true", "qdb_bool_to_i64",
    "qdb_decimal64_scale_up", "qdb_decimal64_narrow", "qdb_decimal_scale_up",
    "qdb_decimal_from_unscaled", "qdb_decimal_wide", "qdb_decimal_neg", "qdb_decimal_mul",
    "qdb_decimal_mul_i64", "qdb_decimal_eq", "qdb_decimal_ne", "qdb_decimal_lt",
    "qdb_decimal_le", "qdb_decimal_gt", "qdb_decimal_ge",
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

bool IsTotal(const NQumir::NAst::TExprPtr& expr)
{
    using namespace NQumir::NAst;
    if (auto call = TMaybeNode<TCallExpr>(expr)) {
        auto callee = TMaybeNode<TIdentExpr>(call.Cast()->Callee());
        if (!callee || !TotalFunctions.contains(callee.Cast()->Name)) {
            return false;
        }
        return std::ranges::all_of(call.Cast()->Args(), [](const TExprPtr& arg) {
            return IsTotal(arg);
        });
    }
    bool total = TMaybeNode<TIdentExpr>(expr) || TMaybeNode<TNumberExpr>(expr) ||
        TMaybeNode<TBlockExpr>(expr) || TMaybeNode<TVarStmt>(expr) || TMaybeNode<TIfExpr>(expr) ||
        TMaybeNode<TFieldAccessExpr>(expr) || TMaybeNode<TStructConstructExpr>(expr) ||
        TMaybeNode<TAssignExpr>(expr);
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
    return total && std::ranges::all_of(expr->Children(), [](const TExprPtr& child) {
        return !child || IsTotal(child);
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

NQumir::NAst::TExprPtr GenStageFlushAst(
    NQumir::NAst::TTypeFactory& types,
    const std::string& op,
    bool watermarks)
{
    using namespace NQumir::NAst;
    auto i64Type = types.MakeInteger();
    const auto stage = StageTypes(types);
    NOz::TFunBuilder flush(op + "_flush");
    flush
        .Param("state", stage.PtrU8)
        .Param("port", i64Type)
        .Param("bound", types.MakeInteger(TIntegerType::U64))
        .Param("output", stage.RowSetRef)
        .Return(i64Type);
    if (watermarks) {
        flush.Stmt(NOz::Return(NOz::Call("qdb_" + op + "_flush", {
            NOz::Ident("state"), NOz::Ident("port"), NOz::Ident("bound"), NOz::Ident("output")})));
    } else {
        flush
            .Stmt(NOz::Call("qdb_kernel_fail", {
                NOz::String(types, op + ": a watermark reached a stage that takes none")}))
            .Stmt(NOz::Return(NOz::Call("qdb_kernel_flush_held")));
    }
    return std::move(flush).Build();
}

std::vector<NQumir::NAst::TExprPtr> GenStageEntriesAst(
    NQumir::NAst::TTypeFactory& types,
    const std::string& op,
    std::vector<NQumir::NAst::TExprPtr> slots,
    bool watermarks)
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
    return {std::move(create).Build(), std::move(execute).Build(), GenStageFlushAst(types, op, watermarks)};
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
        return NOz::While(NOz::Bin("<"_op, NOz::Ident(row), NOz::Ident(rows)), NOz::Block({
            std::move(step),
            NOz::Assign(row, NOz::Bin("+"_op, NOz::Ident(row), NOz::TypedInt(types, 1, i64Type))),
        }));
    };
    auto everyRow = loop(DeepCloneExpr(body));
    auto selected = NOz::Bin("!="_op, NOz::Index(selection, NOz::Ident(row)),
        NOz::TypedInt(types, 0, types.MakeInteger(TIntegerType::U8)));
    auto selectedRows = loop(NOz::If(std::move(selected), std::move(body), std::move(rejected)));
    return NOz::Block({
        NOz::Var(row, i64Type),
        NOz::Assign(row, NOz::Int(types, 0)),
        NOz::If(
            NOz::Bin("=="_op, NOz::Cast(NOz::Ident(selection), i64Type), NOz::TypedInt(types, 0, i64Type)),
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
        stmts.push_back(NOz::Assign(tables[j].Name,
            NOz::Index("__tables__", NOz::Int(types, static_cast<int64_t>(j)))));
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
        .Var("cols", ColumnPointerType(types, columnType, rowSetType), NOz::Field("rowSet", "Columns"));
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
        builder
            .Var(size, i64Type, NOz::Call("qdb_dict_size", {dictionary()}))
            .Stmt(NOz::If(NOz::Bin("!="_op, NOz::Cast(previous(), i64Type), NOz::Int(types, 0)),
                NOz::Block({NOz::Call("qdb_free", {NOz::Cast(previous(), ptrI8Type)})})))
            .Var(table.Name, stage.PtrU8, NOz::Cast(NOz::Call("qdb_alloc", {NOz::Ident(size)}), stage.PtrU8))
            .Var(entry, i64Type, NOz::Int(types, 0))
            .Stmt(NOz::While(NOz::Bin("<"_op, NOz::Ident(entry), NOz::Ident(size)), NOz::Block({
                NOz::Var(table.Entry, QumirDbNamedType(types, "StringView")),
                NOz::Assign(table.Entry, NOz::Call("qdb_dict_entry", {dictionary(), NOz::Ident(entry)})),
                NOz::ArrayAssign(table.Name, NOz::Ident(entry), NOz::Cast(CloneExpr(table.Predicate), u8Type)),
                NOz::Assign(entry, NOz::Add(NOz::Ident(entry), NOz::Int(types, 1))),
            })))
            .Stmt(NOz::ArrayAssign("__tables__", NOz::Int(types, static_cast<int64_t>(j)),
                NOz::Ident(table.Name)));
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
    const auto u8Type = types.MakeInteger(TIntegerType::U8);
    auto ptrI8Type = types.MakePointer(types.MakeInteger(TIntegerType::I8));
    auto ptrColumnType = ColumnPointerType(types, columnType, rowSetType);
    auto columnValueType = PointerPointeeOr(types, ptrColumnType, columnType);

    // Extract n, selection, cols from rowSet
    NOz::TFunBuilder builder("filter_entry");
    builder
        .Param("rowSet", stage.RowSetRef)
        .Param("selection", stage.PtrU8)
        .Param("__arena__", ptrI8Type)
        .Param("__regexes__", types.MakePointer(ptrI8Type))
        .Param("__tables__", types.MakePointer(stage.PtrU8))
        .Return(types.MakeInteger())
        .Var("n", types.MakeInteger(), NOz::Field("rowSet", "RowCount"))
        .Var("__input_selection__", stage.PtrU8, NOz::Field("rowSet", "Selection"))
        .Var("cols", ptrColumnType, NOz::Field("rowSet", "Columns"));

    // Bind every input field through the common nullable column materializer.
    std::vector<TExprPtr> loopSetup;
    std::unordered_map<std::string, std::string> validityNames;
    for (const auto& [name, type] : inputType.Fields) {
        if (!referenced.contains(name)) {
            continue;
        }
        int32_t idx = fieldIndices.at(name);
        const auto binding = ColumnBindingName(idx);
        builder.Var(binding, columnValueType, NOz::Index("cols", NOz::Int(types, idx)));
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
    TExprPtr mask;
    std::vector<TExprPtr> lazy;
    for (size_t k = 0; k < conjuncts.size(); ++k) {
        auto& conjunct = conjuncts[k];
        if (eager[k]) {
            EvaluateLogicEagerly(types, conjunct);
        }
        if (HasNullableCast(conjunct) ||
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
    for (auto& stmt : DictTablesRead(types, tables)) {
        builder.Stmt(std::move(stmt));
    }
    loopSetup.push_back(NOz::ArrayAssign("selection", NOz::Ident("i"), std::move(mask)));
    // The kept rows choose the loop of the project steps after the filter.
    builder.Var("kept", types.MakeInteger(), NOz::Int(types, 0));
    loopSetup.push_back(NOz::If(
        NOz::Bin("!="_op, NOz::Index("selection", NOz::Ident("i")), NOz::TypedInt(types, 0, u8Type)),
        NOz::Block({NOz::Assign("kept", NOz::Add(NOz::Ident("kept"), NOz::Int(types, 1)))})));

    // A row an earlier operator rejected is not evaluated: the predicate may
    // be expensive, and may fail on a value that was filtered out on purpose.
    auto writeRejected = NOz::ArrayAssign("selection", NOz::Ident("i"), NOz::TypedInt(types, 0, u8Type));
    builder.Stmt(SelectedRowsLoopAst(types, "i", "n", "__input_selection__",
        NOz::Block(std::move(loopSetup)),
        NOz::Block({std::move(writeRejected)})));

    if (referenced.contains("__arena__")) {
        builder.Stmt(NOz::Call("qdb_string_arena_reset", {NOz::Ident("__arena__")}));
    }
    builder.Stmt(NOz::Return(NOz::Ident("kept")));

    std::vector<TExprPtr> program{std::move(builder).Build()};
    if (!tables.empty()) {
        program.push_back(GenDictTablesAst(types, "filter_tables", tables, fieldIndices, columnType, rowSetType));
    }
    return NOz::Block(std::move(program));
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
    predicate = CloneExpr(predicate);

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
            body.push_back(NOz::Var(valueName, nt));
            body.push_back(NOz::Assign(valueName, BuildNullableStruct(
                types, std::move(materialized.Value), std::move(materialized.IsValid),
                materialized.ValueType)));
        } else {
            body.push_back(NOz::Var(valueName, materialized.ValueType));
            body.push_back(NOz::Assign(valueName, std::move(materialized.Value)));
        }
    }

    // Evaluate the predicate (with three-valued-logic truth when nullable).
    TExprPtr result;
    if (!HasNullableCast(predicate) &&
        (validityNames.empty() || !UsesNullableValue(predicate, validityNames)))
    {
        result = std::move(predicate);
    } else {
        result = NOz::Call("qdb_is_true", {std::move(predicate)});
    }
    TExprPtr castedResult = NOz::Cast(std::move(result), boolType);
    if (referenced.contains("__arena__")) {
        // The strings of one pair are dead once its truth is known. Releasing
        // them keeps the scratch of a kernel call at one pair, however many
        // pairs the call evaluates.
        body.push_back(NOz::Var("pair_matched", boolType));
        body.push_back(NOz::Assign("pair_matched", std::move(castedResult)));
        body.push_back(NOz::Call("qdb_string_arena_reset", {NOz::Ident("__arena__")}));
        castedResult = NOz::Ident("pair_matched");
    }
    body.push_back(NOz::Return(std::move(castedResult)));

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


    auto ptrColumnType = ColumnPointerType(types, columnType, rowSetType);
    auto columnValueType = PointerPointeeOr(types, ptrColumnType, columnType);

    std::vector<TExprPtr> prologue;
    // Decode packed row IDs: batch = id >> 32, row = id & 0xffffffff.
    for (const std::string side : {"left", "right"}) {
        const auto id = side + "_row_id";
        prologue.insert(prologue.end(), {
            NOz::Var(side + "_batch", i64Type),
            NOz::Assign(side + "_batch", NOz::Bin(">>"_op, NOz::Ident(id), NOz::Int(types, 32))),
            NOz::Var(side + "_row", i64Type),
            NOz::Assign(side + "_row", NOz::Bin("&"_op, NOz::Ident(id), NOz::Int(types, 0xffffffff))),
        });
    }

    // Per-side Columns pointers. Batch index -1 means the side is the current
    // stream batch and is not present in the row store.
    for (const std::string side : {"left", "right"}) {
        const auto batch = side + "_batch";
        const auto cols = side + "_cols";
        prologue.push_back(NOz::Var(cols, ptrColumnType));
        prologue.push_back(NOz::If(NOz::Bin("=="_op, NOz::Ident(batch), NOz::Int(types, -1)),
            NOz::Block({NOz::Assign(cols, NOz::Field("stream_" + batch, "Columns"))}),
            NOz::Block({NOz::Assign(cols,
                NOz::Field(NOz::Index(side + "_store", NOz::Ident(batch)), "Columns"))})));
    }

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
    auto column = NOz::Index(columnsName, NOz::Int(types, columnIndex));
    auto materialized = BuildColumnValueAst(
        types, binding, rowName, binding + "_residual", logicalType, stringViewType);
    materialized.Setup.insert(materialized.Setup.begin(), {
        NOz::Var(binding, columnValueType),
        NOz::Assign(binding, std::move(column)),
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
    // Collect column names referenced in computed expressions before substitution.
    std::unordered_set<std::string> referencedCols;
    for (const auto& expr : computedExprs) {
        CollectIdentNames(expr, referencedCols);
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
    const std::vector<std::pair<std::string, TTypePtr>> params = {
        {"rowSet", rowSetRefType},
        {"out", ptrPtrU8Type},
        {"__arena__", ptrI8Type},
        {"__regexes__", ptrPtrI8Type},
        {"__input_selection__", ptrU8Type},
        {"__tables__", ptrPtrU8Type},
    };
    // project_entry passes these on to project_rows, which runs the loops and
    // takes the output buffers as parameters of their own.
    NOz::TFunBuilder entry("project_entry");
    NOz::TFunBuilder rows("project_rows");
    entry.Return(types.Make<TVoidType>());
    rows.Return(types.Make<TVoidType>());
    std::vector<TExprPtr> rowsArgs;
    for (const auto& [name, type] : params) {
        entry.Param(name, type);
        if (name != "out") {
            rows.Param(name, type);
            rowsArgs.push_back(NOz::Ident(name));
        }
    }

    auto ptrColumnType = ColumnPointerType(types, columnType, rowSetType);
    auto columnValueType = PointerPointeeOr(types, ptrColumnType, columnType);
    rows.Var("n", i64Type, NOz::Field("rowSet", "RowCount"))
        .Var("cols", ptrColumnType, NOz::Field("rowSet", "Columns"));

    // Bind + materialize only columns referenced in computed expressions.
    std::vector<TExprPtr> loopSetup;
    for (const auto& [name, type] : inputType.Fields) {
        if (!referencedCols.contains(name)) {
            continue;
        }
        const int32_t idx = fieldIndices.at(name);
        const auto binding = ColumnBindingName(idx);
        rows.Var(binding, columnValueType, NOz::Index("cols", NOz::Int(types, idx)));
        auto materialized = BuildColumnValueAst(types, binding, "i", binding + "_proj", type, stringViewType);
        loopSetup.insert(loopSetup.end(),
            std::make_move_iterator(materialized.Setup.begin()),
            std::make_move_iterator(materialized.Setup.end()));
        const std::string valueName = values.at(name);
        if (IsNullableType(type)) {
            // Bind the column as a Nullable[T] struct so nullable operators apply.
            loopSetup.push_back(NOz::Var(valueName, nullableType(materialized.ValueType)));
            loopSetup.push_back(NOz::Assign(valueName, BuildNullableStruct(
                types, std::move(materialized.Value), std::move(materialized.IsValid),
                materialized.ValueType)));
        } else {
            loopSetup.push_back(NOz::Var(valueName, materialized.ValueType));
            loopSetup.push_back(NOz::Assign(valueName, std::move(materialized.Value)));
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
        rows.Param(param, ptrU8Type);
        rowsArgs.push_back(NOz::Index("out", NOz::Int(types, int64_t(slot))));
        rows.Var(name, type, NOz::Cast(NOz::Ident(param), type));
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
        rows.Stmt(std::move(stmt));
    }
    auto setValid = [&](const std::string& buffer, TExprPtr value) {
        loopSetup.push_back(NOz::Call("qdb_bitmap_set_valid",
            {NOz::Ident(buffer), NOz::Ident("i"), std::move(value)}));
    };
    size_t outputIndex = 0;
    auto emitOutput = [&](TExprPtr value, const TTypePtr& type) {
        const size_t k = outputIndex++;
        auto emitValue = [&](TExprPtr result) {
            const auto valueType = UnwrapNullableType(type);
            if (TMaybeType<TBoolType>(UnwrapNamedValueType(valueType))) {
                setValid("out_" + std::to_string(k), NOz::Cast(std::move(result), valueType));
            } else {
                loopSetup.push_back(NOz::ArrayAssign("out_" + std::to_string(k), NOz::Ident("i"),
                    NOz::Cast(std::move(result), valueType)));
            }
        };
        if (IsNullableType(type)) {
            // Split the Nullable[T] result: Value -> data buffer, Valid -> mask.
            auto nt = nullableType(UnwrapNullableType(type));
            const std::string rName = "r_" + std::to_string(k);
            loopSetup.push_back(NOz::Var(rName, nt));
            loopSetup.push_back(NOz::Assign(rName, std::move(value)));
            emitValue(NOz::Field(rName, "Value"));
            setValid("out_mask_" + std::to_string(k), NOz::Field(rName, "Valid"));
        } else {
            emitValue(std::move(value));
        }
    };
    for (size_t k = 0; k < computedExprs.size(); ++k) {
        const auto* structType = RecordFields(computedTypes[k]);
        if (!structType) {
            emitOutput(std::move(computedExprs[k]), computedTypes[k]);
            continue;
        }

        const std::string resultName = "project_result_" + std::to_string(k);
        loopSetup.push_back(NOz::Var(resultName, computedTypes[k]));
        loopSetup.push_back(NOz::Assign(resultName, std::move(computedExprs[k])));
        for (const auto& [fieldName, fieldType] : structType->Fields) {
            emitOutput(NOz::Field(resultName, fieldName), fieldType);
        }
    }
    // Null evaluates every row; otherwise only the rows the mask selects, so that
    // the errors of a deferred first pass are raised for the output rows alone.
    rows.Stmt(SelectedRowsLoopAst(types, "i", "n", "__input_selection__",
        NOz::Block(std::move(loopSetup))));
    entry.Stmt(NOz::Call("project_rows", std::move(rowsArgs)));

    std::vector<TExprPtr> program{std::move(rows).Build(), std::move(entry).Build()};
    if (!tables.empty()) {
        program.push_back(GenDictTablesAst(types, "project_tables", tables, fieldIndices, columnType, rowSetType));
    }
    return NOz::Block(std::move(program));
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
            NOz::Bin("=="_op, NOz::Cast(NOz::Ident("selection"), I64()),
                NOz::TypedInt(Types_, 0, I64())));
        return stmts;
    }

    NQumir::NAst::TExprPtr Selected(const std::string& row) const {
        using namespace NQumir::NAst;
        auto u8Type = Types_.MakeInteger(TIntegerType::U8);
        return NOz::Bin("||"_op, NOz::Ident("selection_is_null"),
            NOz::Bin("!="_op, NOz::Index("selection", NOz::Ident(row)),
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
                NOz::Bin("!="_op, NOz::Cast(NOz::Ident("hash_ptr"), I64()),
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
                    valExpr = NOz::If(mat->Value, NOz::TypedInt(Types_, 1, I64()),
                        NOz::TypedInt(Types_, 0, I64()));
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
        auto slotIndex = [&](const std::string& buf) {
            return NOz::Index(buf, NOz::Ident("state_slot"));
        };
        auto isNew = [&]() {
            return NOz::Bin("!="_op, NOz::Ident("is_new"), NOz::Int(Types_, 0));
        };
        auto failure = [&]() {
            return NOz::Block({NOz::Return(NOz::Int(Types_, -1))});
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
                    return NOz::Int(Types_, 0);
                }
                if (!info.HasArg) {
                    return NOz::Int(Types_, 0);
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
                        NOz::Unary("!"_op, invoke(isNew())), failure()));
                    continue;
                }
                bindBuffer(validBufName, info.ValidBufIdx);
                stmts.push_back(NOz::If(validI(), NOz::Block({
                    NOz::If(NOz::Unary("!"_op,
                            invoke(NOz::Bin("=="_op, slotIndex(validBufName), NOz::Int(Types_, 0)))),
                        failure()),
                    NOz::ArrayAssign(validBufName, NOz::Ident("state_slot"),
                        NOz::Bin("+"_op, slotIndex(validBufName), NOz::Int(Types_, 1))),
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

// The part of the group row `rowVar` at byte `offset` (the tag bit already masked off).
NQumir::NAst::TExprPtr RowPointer(
    NQumir::NAst::TTypeFactory& types,
    const std::string& rowVar, int64_t offset, const NQumir::NAst::TTypePtr& pointerType)
{
    auto i64Type = types.MakeInteger();
    return NOz::Cast(
        NOz::Add(NOz::Cast(NOz::Ident(rowVar), i64Type), NOz::Int(types, offset)), pointerType);
}

// Runs `perRow` for every row of the table's arena, `row` holding its address.
NQumir::NAst::TExprPtr ArenaRowsLoopAst(
    NQumir::NAst::TTypeFactory& types, std::vector<NQumir::NAst::TExprPtr> perRow)
{
    using namespace NQumir::NAst;
    auto i64Type = types.MakeInteger();
    perRow.push_back(NOz::Assign("row", NOz::Call("ra_next_row",
        {NOz::Field("ht", "RowArena"), NOz::Ident("b"), NOz::Ident("end"), NOz::Ident("row")})));
    return NOz::Block({
        NOz::Var("b", i64Type),
        NOz::Var("end", i64Type),
        NOz::Var("row", types.MakePointer(types.MakeInteger(TIntegerType::U8))),
        NOz::Assign("row", NOz::Call("ra_first_row",
            {NOz::Field("ht", "RowArena"), NOz::Ident("b"), NOz::Ident("end")})),
        NOz::While(NOz::Bin("!="_op, NOz::Cast(NOz::Ident("row"), i64Type), NOz::Int(types, 0)),
            NOz::Block(std::move(perRow))),
    });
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

    auto hashTableRefType = types.MakeReference(
        AsNamed(types, "HashTable", hashTableType));
    auto rowSetRefType = types.MakeReference(
        AsNamed(types, "TRowSet", rowSetType));

    const TAggregateUpdateAst row(
        types, inputType, key, layout, columnType, rowSetType, hasPrecomputedHash);
    // An aggregate without keys has one group, which init seeds.
    const bool keyless = key.Fields.empty();
    std::vector<TExprPtr> update;
    if (rows) {
        update.push_back(NOz::If(NOz::Call("agr_active", {NOz::Ident("ht")}), NOz::Block({
            NOz::Return(NOz::Call("agg_rows_update", {NOz::Ident("ht"), NOz::Ident("batch"), NOz::Ident("arg")})),
        })));
    }
    for (auto& stmt : row.Prologue()) {
        update.push_back(std::move(stmt));
    }
    update.push_back(NOz::Var("state_slot", i64Type));
    update.push_back(NOz::Assign("state_slot", NOz::Int(types, -1)));
    update.push_back(NOz::Var("is_new", i64Type));
    update.push_back(NOz::Assign("is_new", NOz::Int(types, 0)));
    update.push_back(NOz::Var("stored_witness", key.StoredType));
    update.push_back(NOz::Assign("stored_witness", ZeroValueExpr(types, key.StoredType)));
    // Op 1 folds the rows from arg on: the windowed aggregate folds a run of a batch at a time.
    update.push_back(NOz::Var("i", i64Type));
    update.push_back(NOz::Assign("i", NOz::Ident("arg")));

    // Scalar states live at the probe slot; string reducers retain their dense
    // ownership buffers. This policy must match aggregate finalization.
    const std::string upsertName = HasStringReducer(layout)
        ? "aht_upsert_dual"
        : "aht_upsert_aggregate";
    // A table out of cache takes the batch in chunks of up to aht_ahead_rows selected rows and
    // looks each up ahead. The row loop hashes its rows again: it has no register left, and a
    // variable for the hashes of the chunk would cost the rows of every cached table.
    const bool chunked = !keyless && !HasStringReducer(layout);
    std::vector<TExprPtr> chunk;
    std::vector<TExprPtr> process;
    std::vector<TExprPtr> validBody;
    auto checkSlot = [&]() {
        return NOz::If(NOz::Bin("<"_op, NOz::Ident("state_slot"), NOz::Int(types, 0)),
            NOz::Block({NOz::Return(NOz::Int(types, -1))}));
    };
    // state_slot of the group `keyName`, which hashes to `hash`.
    auto upsert = [&](const std::string& keyName, TExprPtr hash) {
        return NOz::Assign("state_slot", NOz::Call(upsertName, {
            NOz::Ident("ht"), NOz::Ident(keyName), NOz::Ident("stored_witness"),
            NOz::Ident("is_new"), std::move(hash)}));
    };
    auto hashOf = [&](const std::string& keyName) {
        return NOz::Cast(NOz::Call("rh_hash", {NOz::Ident(keyName)}), u64Type);
    };
    if (keyless) {
        // The batch finds the slot of the one group once; no row is hashed.
        update.push_back(NOz::Var("keyless_key", key.LookupType));
        update.push_back(NOz::Assign("keyless_key", NQumir::MakeIntrusive<TStructConstructExpr>(
            loc, key.LookupType, std::vector<TExprPtr>{})));
        update.push_back(upsert("keyless_key", hashOf("keyless_key")));
        update.push_back(checkSlot());
    } else {
        process = row.Key("i");
        if (chunked) {
            std::vector<TExprPtr> collect = row.Key("chunk_end");
            collect.push_back(NOz::ArrayAssign("ahead", NOz::Ident("next"), NOz::Ident("hash_value")));
            collect.push_back(NOz::Assign("next", NOz::Bin("+"_op, NOz::Ident("next"), NOz::Int(types, 1))));
            chunk = {
                NOz::Var("chunk_end", i64Type),
                NOz::Assign("chunk_end", NOz::Ident("n")),
                NOz::If(NOz::Call("aht_looks_ahead", {NOz::Ident("ht")}), NOz::Block({
                    NOz::Assign("chunk_end", NOz::Ident("i")),
                    NOz::Var("ahead", types.MakePointer(u64Type)),
                    NOz::Assign("ahead", NOz::Field("ht", "Ahead")),
                    NOz::Var("next", i64Type),
                    NOz::Assign("next", NOz::Int(types, 0)),
                    NOz::While(
                        NOz::Bin("&&"_op, NOz::Bin("<"_op, NOz::Ident("chunk_end"), NOz::Ident("n")),
                            NOz::Bin("<"_op, NOz::Ident("next"), NOz::Call("aht_ahead_rows", {}))),
                        NOz::Block({
                            NOz::If(row.Selected("chunk_end"), NOz::Block(std::move(collect))),
                            NOz::Assign("chunk_end",
                                NOz::Bin("+"_op, NOz::Ident("chunk_end"), NOz::Int(types, 1))),
                        })),
                    NOz::Call("aht_look_ahead", {NOz::Ident("ht"), NOz::Ident("next")}),
                })),
            };
        }
        validBody.push_back(upsert("key_value", NOz::Ident("hash_value")));
        if (rows) {
            // The table moves to the row layout instead of growing; the rest of
            // the batch, this row included, goes there.
            validBody.push_back(NOz::If(NOz::Bin("=="_op, NOz::Ident("state_slot"), NOz::Int(types, -2)),
                NOz::Block({
                NOz::If(NOz::Unary("!"_op, NOz::Call("agr_from_swiss", {
                        NOz::Ident("ht"),
                        NOz::Int(types, rows->KeyOffset),
                        NOz::Int(types, rows->StateOffset),
                        NOz::Int(types, rows->RowBytes),
                        NOz::Int(types, AggRowBlockRows),
                        NOz::Cast(NOz::Int(types, 0), ptrStoredKeyType),
                    })),
                    NOz::Block({NOz::Return(NOz::Int(types, -1))})),
                NOz::Return(NOz::Call("agg_rows_update",
                    {NOz::Ident("ht"), NOz::Ident("batch"), NOz::Ident("i")})),
            })));
        }
        validBody.push_back(checkSlot());
    }
    for (auto& stmt : row.Arguments("i")) {
        process.push_back(std::move(stmt));
    }
    auto ptrPtrI64Type = types.MakePointer(ptrI64Type);
    validBody.push_back(NOz::Var("agg_buffers", ptrPtrI64Type));
    validBody.push_back(NOz::Assign("agg_buffers", NOz::Field("ht", "AggBuffers")));
    for (auto& stmt : row.Reducers([&](int index) {
             return NOz::Index(NOz::Ident("agg_buffers"), NOz::Int(types, index));
         }))
    {
        validBody.push_back(std::move(stmt));
    }
    process.push_back(NOz::Block(std::move(validBody)));
    auto loop = NOz::Block({
        NOz::If(row.Selected("i"), NOz::Block(std::move(process))),
        NOz::Assign("i", NOz::Bin("+"_op, NOz::Ident("i"), NOz::Int(types, 1))),
    });
    auto foldRows = NOz::While(NOz::Bin("<"_op, NOz::Ident("i"), NOz::Ident(chunked ? "chunk_end" : "n")),
        std::move(loop));
    if (chunked) {
        chunk.push_back(std::move(foldRows));
        update.push_back(NOz::While(NOz::Bin("<"_op, NOz::Ident("i"), NOz::Ident("n")),
            NOz::Block(std::move(chunk))));
    } else {
        update.push_back(std::move(foldRows));
    }
    update.push_back(NOz::Int(types, 0));

    // The inits return 1 on success (kernel/state/aggregate.oz).
    auto plainInit = [&]() {
        return NOz::Call("qdb_bool_to_i64", {NOz::Call("aht_init", {
            NOz::Ident("ht"), NOz::Ident("arg"),
            NOz::Int(types, static_cast<int64_t>(layout.NumAggBuffers)),
            NOz::Int(types, static_cast<int64_t>(key.Size)),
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
                NOz::Var("seed_key", key.LookupType),
                NOz::Var("stored_witness", key.StoredType),
                NOz::Assign("stored_witness", ZeroValueExpr(types, key.StoredType)),
                NOz::Var("is_new", i64Type),
                NOz::Assign("is_new", NOz::Int(types, 0)),
                NOz::Var("state_slot", i64Type),
            };
        };
        // Upserts the group `id`; a failure destroys the table and returns 0.
        auto seed = [&](std::vector<TExprPtr>& out, TExprPtr id) {
            std::vector<TExprPtr> fields;
            for (const auto& [fieldName, fieldType] : seedKeyStruct.Cast()->Fields) {
                fields.push_back(fieldName == "key_0" ? id : ZeroValueExpr(types, fieldType));
            }
            out.push_back(NOz::Assign("seed_key", NQumir::MakeIntrusive<TStructConstructExpr>(
                loc, key.LookupType, std::move(fields))));
            out.push_back(upsert("seed_key", hashOf("seed_key")));
            out.push_back(NOz::If(NOz::Bin("<"_op, NOz::Ident("state_slot"), NOz::Int(types, 0)),
                NOz::Block({NOz::Call("aht_destroy", {NOz::Ident("ht")}), NOz::Return(NOz::Int(types, 0))})));
        };
        std::vector<TExprPtr> seeded = {
            NOz::Var("initialized", i64Type),
            NOz::Assign("initialized", plainInit()),
            NOz::If(NOz::Bin("=="_op, NOz::Ident("initialized"), NOz::Int(types, 0)),
                NOz::Block({NOz::Return(NOz::Int(types, 0))})),
        };
        for (auto& declaration : seedDeclarations()) {
            seeded.push_back(std::move(declaration));
        }
        if (keyless) {
            seed(seeded, nullptr);
        } else {
            for (const int64_t id : emptyInputGroups) {
                seed(seeded, NOz::TypedInt(types, id, key.Fields[0].Type));
            }
        }
        seeded.push_back(NOz::Int(types, 1));
        init = NOz::Block(std::move(seeded));

        if (!keyless) {
            auto one = seedDeclarations();
            seed(one, NOz::Cast(NOz::Ident("arg"), key.Fields[0].Type));
            one.push_back(NOz::Int(types, 1));
            seedGroup = NOz::Block(std::move(one));
        }
    }
    // The operations kernel/state/aggregate.oz lists; any other returns 0.
    auto opIs = [&](int64_t op) {
        return NOz::Bin("=="_op, NOz::Ident("op"), NOz::Int(types, op));
    };
    TExprPtr dispatch = NOz::Int(types, 0);
    if (rows) {
        dispatch = NOz::If(opIs(3),
            NOz::Call("qdb_bool_to_i64", {NOz::Call("agr_init", {
                NOz::Ident("ht"), NOz::Ident("arg"),
                NOz::Int(types, static_cast<int64_t>(layout.NumAggBuffers)),
                NOz::Int(types, static_cast<int64_t>(key.Size)),
                NOz::Int(types, rows->RowBytes),
                NOz::Int(types, AggRowBlockRows),
            })}),
            std::move(dispatch));
    }
    if (seedGroup) {
        dispatch = NOz::If(opIs(7), std::move(seedGroup), std::move(dispatch));
    }
    dispatch = NOz::If(opIs(6), plainInit(), std::move(dispatch));
    dispatch = NOz::If(opIs(1), NOz::Block(std::move(update)), std::move(dispatch));
    dispatch = NOz::If(opIs(0), std::move(init), std::move(dispatch));
    NOz::TFunBuilder builder("aggregate_dispatch");
    builder
        .Param("ht", hashTableRefType)
        .Param("batch", rowSetRefType)
        .Param("arg", i64Type)
        .Param("op", i64Type)
        .Return(i64Type)
        .Stmt(NOz::Return(dispatch));
    return NOz::Block({std::move(builder).Build()});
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
    auto scratch = [&](const std::string& name) {
        return NOz::Field(NOz::Field("ht", "RowScratch"), name);
    };
    auto failure = [&]() {
        return NOz::Block({NOz::Return(NOz::Int(types, -1))});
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
        .Stmt(NOz::If(NOz::Unary("!"_op, NOz::Call("rt_scratch_reserve", {
                NOz::Field("ht", "RowScratch"),
                NOz::Int(types, AggRowChunkRows),
                NOz::Int(types, rows.KeyStride),
            })),
            failure()))
        .Var("hashes", types.MakePointer(u64Type), scratch("Hashes"))
        .Var("rows", types.MakePointer(i64Type), scratch("Rows"))
        .Var("keys", types.MakePointer(u8Type), scratch("Keys"))
        .Var("groups", types.MakePointer(u64Type), scratch("Entries"))
        .Var("i", i64Type, NOz::Ident("start"));

    // Pass 1, the only one that reads the keys: the key and hash of every
    // selected row of the chunk.
    std::vector<TExprPtr> collect = row.Key("i");
    collect.push_back(NOz::ArrayAssign("rows", NOz::Ident("cnt"), NOz::Ident("i")));
    collect.push_back(NOz::ArrayAssign("hashes", NOz::Ident("cnt"), NOz::Ident("hash_value")));
    // The scratch keys keep the row layout's key alignment (KeyStride).
    collect.push_back(NOz::Var("key_slot", ptrKeyType));
    collect.push_back(NOz::Assign("key_slot", NOz::Cast(
        NOz::Add(NOz::Cast(NOz::Ident("keys"), i64Type),
            NOz::Mul(NOz::Ident("cnt"), NOz::Int(types, rows.KeyStride))),
        ptrKeyType)));
    collect.push_back(NOz::ArrayAssign("key_slot", NOz::Int(types, 0), NOz::Ident("key_value")));
    collect.push_back(NOz::Assign("cnt", NOz::Add(NOz::Ident("cnt"), NOz::Int(types, 1))));

    // The last pass applies every row to its group: the row's states are the
    // buffers, at slot 0.
    std::vector<TExprPtr> apply = {
        NOz::Var("r", i64Type),
        NOz::Assign("r", NOz::Index("rows", NOz::Ident("j"))),
        NOz::Var("group", u64Type),
        NOz::Assign("group", NOz::Index("groups", NOz::Ident("j"))),
        NOz::Var("is_new", i64Type),
        NOz::Assign("is_new", NOz::Cast(
            NOz::Bin("&"_op, NOz::Ident("group"), NOz::TypedInt(types, 1, u64Type)), i64Type)),
        NOz::Var("group_row", types.MakePointer(u8Type)),
        NOz::Assign("group_row", NOz::Cast(NOz::Cast(
            NOz::Bin("&"_op, NOz::Ident("group"), NOz::TypedInt(types, -2, u64Type)), i64Type),
            types.MakePointer(u8Type))),
        NOz::Var("state_slot", i64Type),
        NOz::Assign("state_slot", NOz::Int(types, 0)),
    };
    for (auto& stmt : row.Arguments("r")) {
        apply.push_back(std::move(stmt));
    }
    for (auto& stmt : row.Reducers([&](int word) {
             return RowPointer(types, "group_row",
                 rows.StateOffset + 8 * static_cast<int64_t>(word), types.MakePointer(i64Type));
         }))
    {
        apply.push_back(std::move(stmt));
    }
    apply.push_back(NOz::Assign("j", NOz::Add(NOz::Ident("j"), NOz::Int(types, 1))));

    auto chunk = NOz::Block({
        NOz::Var("cnt", i64Type),
        NOz::Assign("cnt", NOz::Int(types, 0)),
        NOz::While(
            NOz::Bin("&&"_op, NOz::Bin("<"_op, NOz::Ident("i"), NOz::Ident("n")),
                NOz::Bin("<"_op, NOz::Ident("cnt"), NOz::Int(types, AggRowChunkRows))),
            NOz::Block({
                NOz::If(row.Selected("i"), NOz::Block(std::move(collect))),
                NOz::Assign("i", NOz::Add(NOz::Ident("i"), NOz::Int(types, 1))),
            })),
        // Passes 2 and 3: agr_find_or_insert in aggregation_rows.oz.
        NOz::If(NOz::Unary("!"_op, NOz::Call("agr_find_or_insert", {
                NOz::Ident("ht"),
                NOz::Ident("cnt"),
                NOz::Int(types, rows.KeyOffset),
                NOz::Int(types, rows.KeyStride),
                NOz::Int(types, rows.StateOffset),
                NOz::Cast(NOz::Int(types, 0), ptrKeyType),
                NOz::Cast(NOz::Int(types, 0), ptrStoredKeyType),
            })),
            failure()),
        NOz::Var("j", i64Type),
        NOz::Assign("j", NOz::Int(types, 0)),
        NOz::While(NOz::Bin("<"_op, NOz::Ident("j"), NOz::Ident("cnt")), NOz::Block(std::move(apply))),
    });
    builder
        .Stmt(NOz::While(NOz::Bin("<"_op, NOz::Ident("i"), NOz::Ident("n")), std::move(chunk)))
        .Stmt(NOz::Return(NOz::Int(types, 0)));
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

    auto i64Type = types.MakeInteger();
    auto u8Type = types.MakeInteger(TIntegerType::U8);
    auto ptrKeyType = types.MakePointer(key.KeyType);
    auto ptrU8Type = types.MakePointer(u8Type);
    auto ptrPtrU8Type = types.MakePointer(ptrU8Type);

    auto ptrI64Type = types.MakePointer(i64Type);
    auto ptrPtrI64Type = types.MakePointer(ptrI64Type);
    auto ptrColumnType = columnType
        ? types.MakePointer(
            AsNamed(types, "TColumn", columnType))
        : nullptr;
    auto hashTableRefType = types.MakeReference(
        AsNamed(types, "HashTable", std::move(hashTableType)));

    NOz::TFunBuilder builder("agg_finalize");
    builder
        .Param("ht", hashTableRefType)
        .Param("columns", ptrColumnType)
        .Param("output_buffers", ptrPtrI64Type)
        .Param("output_agg_masks", ptrPtrU8Type)
        .Param("output_capacity", i64Type)
        .Return(i64Type)
        .Var("result", i64Type, NOz::Field("ht", "Size"))
        .Stmt(NOz::If(NOz::Bin("<"_op, NOz::Ident("output_capacity"), NOz::Ident("result")),
            NOz::Block({NOz::Assign("result", NOz::Int(types, -1))})));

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
    auto bind = [](std::vector<TExprPtr>& out, const std::string& name, TTypePtr type, TExprPtr value) {
        out.push_back(NOz::Var(name, std::move(type)));
        out.push_back(NOz::Assign(name, std::move(value)));
    };
    auto aggBuffer = [&](int index) {
        return NOz::Index("agg_buffers", NOz::Int(types, index));
    };
    // An output buffer comes as an integer pointer of another element type.
    auto recast = [&](TExprPtr pointer, const TTypePtr& type) {
        return NOz::Cast(NOz::Cast(std::move(pointer), i64Type), type);
    };
    bind(swiss, "group_keys", ptrKeyType,
        NOz::Cast(NOz::Field("ht", slotOrder ? "Keys" : "GroupKeys"), ptrKeyType));
    if (slotOrder) {
        bind(swiss, "ctrl", ptrU8Type, NOz::Field("ht", "Ctrl"));
        bind(swiss, "phys", i64Type, NOz::Int(types, 0));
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
        auto columnField = [&](const char* name) {
            return NOz::Field(
                NOz::Index("columns", NOz::Int(types, static_cast<int64_t>(fieldIndex))), name);
        };
        if (key.Fields[fieldIndex].IsNullable) {
            bind(project, maskName, ptrU8Type, columnField("Mask"));
        }
        if (isString) {
            const std::string offsetsName =
                "output_offsets_" + std::to_string(fieldIndex);
            bind(project, "output_data_" + std::to_string(fieldIndex), ptrU8Type,
                recast(columnField("Data"), ptrU8Type));
            bind(project, offsetsName, ptrI64Type, recast(columnField("Offsets"), ptrI64Type));
            project.push_back(NOz::ArrayAssign(offsetsName, NOz::Int(types, 0), NOz::Int(types, 0)));
            bind(project, "output_copy_result_" + std::to_string(fieldIndex), i64Type, NOz::Int(types, 0));
            continue;
        }
        auto ptrFieldType = types.MakePointer(
            ColumnBufferElementType(types, key.Fields[fieldIndex].Type));
        bind(project, "output_key_" + std::to_string(fieldIndex), ptrFieldType,
            recast(columnField("Data"), ptrFieldType));
    }
    if (!layout.Reducers.empty()) {
        bind(swiss, "agg_buffers", ptrPtrI64Type, NOz::Field("ht", "AggBuffers"));
        for (size_t i = 0; i < layout.Reducers.size(); ++i) {
            const auto& r = layout.Reducers[i];
            const std::string srcName = "agg_src_" + std::to_string(i);
            const std::string dstName = "output_agg_" + std::to_string(i);
            if (r.IsString()) {
                project.push_back(NOz::Call("agg_string_finalize_at", {
                    NOz::Ident("ht"), NOz::Int(types, r.ValueBufIdx), NOz::Int(types, r.ExtraBufIdx),
                    NOz::Cast(NOz::Index("output_buffers", NOz::Int(types, i)), i64Type),
                    NOz::Ident("result")}));
            } else {
                bind(swiss, srcName, ptrI64Type, aggBuffer(r.ValueBufIdx));
                auto output = NOz::Index("output_buffers", NOz::Int(types, static_cast<int64_t>(i)));
                if (r.IsBool()) {
                    // A boolean output column is a bitmap, not one word per row.
                    bind(project, dstName, ptrU8Type, recast(std::move(output), ptrU8Type));
                } else {
                    bind(project, dstName, ptrI64Type, std::move(output));
                }
                if (r.IsBinInt()) {
                    bind(swiss, "agg_hi_" + std::to_string(i), ptrI64Type, aggBuffer(r.ExtraBufIdx));
                }
            }
            if (!r.IsNullableOutput) {
                continue;
            }
            // Bind the internal valid-count buffer so the slot loop can derive a
            // nullable aggregate's output mask (zero valid args => NULL result).
            bind(swiss, "validbuf_" + std::to_string(i), ptrI64Type, aggBuffer(r.ValidBufIdx));
        }
    }
    bind(project, "slot", i64Type, NOz::Int(types, 0));

    // Dense output order is independent of the physical aggregate-state slot.
    if (!HasStringReducer(layout) && !slotOrder) {
        bind(swiss, "state_slots", ptrI64Type, NOz::Field("ht", "SlotId"));
    }
    auto stateSlot = [&]() -> TExprPtr {
        if (slotOrder) {
            return NOz::Ident("phys");
        }
        if (HasStringReducer(layout)) {
            return NOz::Ident("slot");
        }
        return NOz::Index("state_slots", NOz::Ident("slot"));
    };
    // The statements that project one group into output row `slot`: keyAt()
    // reads its key, stateAt(buffer, i) the state word of AggBuffers slot i,
    // `buffer` naming the swiss array bound for it.
    auto groupStatements = [&](const std::function<TExprPtr()>& keyAt,
                               const std::function<TExprPtr(const std::string&, int)>& stateAt)
    {
        std::vector<TExprPtr> loopStmts;
        auto setValid = [&](TExprPtr bitmap, TExprPtr value) {
            loopStmts.push_back(NOz::Call("qdb_bitmap_set_valid",
                {std::move(bitmap), NOz::Ident("slot"), std::move(value)}));
        };
        for (size_t fieldIndex = 0; fieldIndex < key.Fields.size(); ++fieldIndex) {
            TExprPtr value = NOz::Field(keyAt(), "key_" + std::to_string(fieldIndex));
            if (key.Fields[fieldIndex].IsNullable) {
                auto valid = NOz::Field(keyAt(), "valid_" + std::to_string(fieldIndex));
                setValid(NOz::Ident("output_mask_" + std::to_string(fieldIndex)), std::move(valid));
            }
            const bool isString = TMaybeType<TStringType>(
                UnwrapNamedValueType(key.Fields[fieldIndex].Type));
            if (TMaybeType<TBoolType>(UnwrapNamedValueType(key.Fields[fieldIndex].Type))) {
                setValid(NOz::Ident("output_key_" + std::to_string(fieldIndex)), std::move(value));
                continue;
            }
            if (!isString) {
                loopStmts.push_back(NOz::ArrayAssign(
                    "output_key_" + std::to_string(fieldIndex), NOz::Ident("slot"), std::move(value)));
                continue;
            }
            const std::string dataName =
                "output_data_" + std::to_string(fieldIndex);
            const std::string offsetsName =
                "output_offsets_" + std::to_string(fieldIndex);
            const std::string copyResultName =
                "output_copy_result_" + std::to_string(fieldIndex);
            auto offset = NOz::Index(offsetsName, NOz::Ident("slot"));
            auto destination = NOz::Cast(
                NOz::Bin("+"_op, NOz::Cast(NOz::Ident(dataName), i64Type), offset), ptrU8Type);
            auto source = NOz::Field(value, "Data");
            auto byteSize = NOz::Field(value, "Size");
            loopStmts.push_back(NOz::Assign(copyResultName, NOz::Call("qdb_string_copy_bytes",
                {std::move(destination), std::move(source), byteSize})));
            loopStmts.push_back(NOz::ArrayAssign(offsetsName, NOz::Add(NOz::Ident("slot"), NOz::Int(types, 1)),
                NOz::Add(NOz::Index(offsetsName, NOz::Ident("slot")), NOz::Field(value, "Size"))));
        }
        for (size_t i = 0; i < layout.Reducers.size(); ++i) {
            const auto& r = layout.Reducers[i];
            const std::string srcName = "agg_src_" + std::to_string(i);
            const std::string dstName = "output_agg_" + std::to_string(i);
            if (!r.IsString()) {
                if (r.IsBinInt()) {
                    const std::string hiName = "agg_hi_" + std::to_string(i);
                    auto outLoSlot = NOz::Mul(NOz::Ident("slot"), NOz::Int(types, 2));
                    auto outHiSlot = NOz::Add(
                        NOz::Mul(NOz::Ident("slot"), NOz::Int(types, 2)), NOz::Int(types, 1));
                    loopStmts.push_back(NOz::ArrayAssign(dstName, std::move(outLoSlot),
                        stateAt(srcName, r.ValueBufIdx)));
                    loopStmts.push_back(NOz::ArrayAssign(dstName, std::move(outHiSlot),
                        stateAt(hiName, r.ExtraBufIdx)));
                } else if (r.IsBool()) {
                    setValid(NOz::Ident(dstName),
                        NOz::Bin("!="_op, stateAt(srcName, r.ValueBufIdx), NOz::Int(types, 0)));
                } else {
                    loopStmts.push_back(NOz::ArrayAssign(dstName, NOz::Ident("slot"),
                        stateAt(srcName, r.ValueBufIdx)));
                }
            }
            if (!r.IsNullableOutput) {
                continue;
            }
            const std::string validName = "validbuf_" + std::to_string(i);
            setValid(NOz::Index("output_agg_masks", NOz::Int(types, static_cast<int64_t>(i))),
                NOz::Bin(">"_op, stateAt(validName, r.ValidBufIdx), NOz::Int(types, 0)));
        }
        loopStmts.push_back(NOz::Assign("slot", NOz::Add(NOz::Ident("slot"), NOz::Int(types, 1))));
        return loopStmts;
    };

    auto loopStmts = groupStatements(
        [&] {
            return NOz::Index("group_keys", NOz::Ident(keyIndex));
        },
        [&](const std::string& buffer, int) {
            return NOz::Index(buffer, stateSlot());
        });
    if (slotOrder) {
        // Empty Ctrl bytes are 0x80; the scan stops at the last group.
        auto empty = NOz::TypedInt(types, 128, u8Type);
        auto occupied = NOz::Bin("<"_op, NOz::Index("ctrl", NOz::Ident("phys")), empty);
        auto emit = NOz::If(std::move(occupied), NOz::Block(std::move(loopStmts)));
        loopStmts = {
            std::move(emit),
            NOz::Assign("phys", NOz::Bin("+"_op, NOz::Ident("phys"), NOz::Int(types, 1))),
        };
    }
    swiss.push_back(NOz::While(NOz::Bin("<"_op, NOz::Ident("slot"), NOz::Ident("result")),
        NOz::Block(std::move(loopStmts))));

    if (rows) {
        // A table in the row layout: a scan of the arena, in insertion order.
        auto rowStmts = groupStatements(
            [&] { return NOz::Index("row_key", NOz::Int(types, 0)); },
            [&](const std::string&, int word) {
                return NOz::Index("row_states", NOz::Int(types, word));
            });
        rowStmts.insert(rowStmts.begin(), {
            NOz::Var("row_key", ptrKeyType),
            NOz::Assign("row_key", RowPointer(types, "row", rows->KeyOffset, ptrKeyType)),
            NOz::Var("row_states", ptrI64Type),
            NOz::Assign("row_states", RowPointer(types, "row", rows->StateOffset, ptrI64Type)),
        });
        project.push_back(NOz::If(NOz::Call("agr_active", {NOz::Ident("ht")}),
            ArenaRowsLoopAst(types, std::move(rowStmts)), NOz::Block(std::move(swissOnly))));
    }

    builder
        .Stmt(NOz::If(NOz::Bin(">="_op, NOz::Ident("result"), NOz::Int(types, 0)),
            NOz::Block(std::move(project))))
        .Stmt(NOz::Return(NOz::Ident("result")));
    return NOz::Block({std::move(builder).Build()});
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

    auto numI32 = [&](int64_t value) -> TExprPtr {
        return Oz::TypedInt(types, value, i32Type);
    };
    auto numU8 = [&](int64_t value) -> TExprPtr {
        return Oz::TypedInt(types, value, u8Type);
    };
    // Target size of the pointee of ptrType, folded by qumir at transform time.
    auto sizeOf = [&](TTypePtr ptrType) -> TExprPtr {
        return Oz::Call("builtin::sizeof", {Oz::Cast(Oz::Int(types, 0), std::move(ptrType))});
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
        return Oz::Index("columns", Oz::Int(types, static_cast<int64_t>(idx)));
    };
    // Raw address of columns[idx] for agg_string_finalize_at; column() cannot
    // give one. The stride is the target's TColumn size.
    auto columnPtr = [&](size_t idx) -> TExprPtr {
        return Oz::Cast(Oz::Add(
            Oz::Cast(Oz::Ident("columns"), i64Type),
            Oz::Mul(Oz::Int(types, static_cast<int64_t>(idx)), sizeOf(ptrColumnType))),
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
        .Var("size", i64Type, Oz::Field("ht", "Size"))
        .Var("mask_bytes", i64Type, Oz::Call("qdb_mask_bytes", {Oz::Ident("size")}))
        .Var("columns", ptrColumnType, Oz::Call("qdb_rowset_begin", {
            Oz::Ident("out_rowset"), Oz::Int(types, columnCount), Oz::Ident("size"),
            Oz::Int(types, ownedPtrCount), Oz::Int(types, 0)}));

    int64_t ownerIndex = 1; // The columns are buffer 0.
    // Declares `name` as a new buffer of `bytes` bytes, which the row set owns.
    auto ownBuffer = [&](const std::string& name, const TTypePtr& type, TExprPtr bytes) {
        builder
            .Var(name, type, allocAs(type, std::move(bytes)))
            .Stmt(Oz::Call("qdb_rowset_own", {
                Oz::Ident("out_rowset"), Oz::Int(types, ownerIndex++),
                Oz::Cast(Oz::Ident(name), ptrI8Type)}));
    };
    // One pointer per key or aggregate, at least one.
    auto pointers = [&](int64_t count, const TTypePtr& type) {
        return Oz::Mul(Oz::Int(types, std::max<int64_t>(count, 1)), sizeOf(type));
    };
    auto offsetsBytes = [&]() {
        return Oz::Mul(Oz::Add(Oz::Ident("size"), Oz::Int(types, 1)), Oz::Int(types, 8));
    };
    auto setData = [&](size_t idx, const std::string& dataName) {
        builder
            .Stmt(Oz::FieldAssign(column(idx), "Data", Oz::Cast(Oz::Ident(dataName), ptrI8Type)))
            .Stmt(Oz::FieldAssign(column(idx), "DataBitOffset", numI32(0)));
    };
    auto setOffsets = [&](size_t idx, TExprPtr offsets, int64_t width) {
        builder
            .Stmt(Oz::FieldAssign(column(idx), "Offsets", std::move(offsets)))
            .Stmt(Oz::FieldAssign(column(idx), "OffsetWidth", numU8(width)));
    };

    ownBuffer("key_bytes", ptrI64Type, pointers(keyCount, ptrI64Type));
    ownBuffer("agg_bytes", ptrI64Type, pointers(aggCount, ptrI64Type));
    ownBuffer("agg_buffers", ptrPtrI64Type, pointers(aggCount, ptrPtrI64Type));
    ownBuffer("agg_masks", ptrPtrU8Type, pointers(aggCount, ptrPtrU8Type));

    builder.Var("measured", i64Type, Oz::Call("agg_measure_outputs", {
            Oz::Ident("ht"), Oz::Ident("key_bytes"), Oz::Ident("agg_bytes"),
            Oz::Ident("size")}));
    auto measureFailure = StringCleanupCalls(types, layout);
    measureFailure.push_back(Oz::Call(destroy, {Oz::Ident("ht")}));
    measureFailure.push_back(Oz::Return(Oz::Int(types, -1)));
    builder.Stmt(Oz::If(
        Oz::Bin(TOperator("!="), Oz::Ident("measured"), Oz::Ident("size")),
        Oz::Block(std::move(measureFailure))));

    for (size_t i = 0; i < key.Fields.size(); ++i) {
        const auto& fieldInfo = key.Fields[i];
        const bool isString = TMaybeType<TStringType>(
            UnwrapNamedValueType(fieldInfo.Type));
        const auto idx = Oz::Int(types, static_cast<int64_t>(i));
        const std::string dataName = "key_data_" + std::to_string(i);
        const std::string maskName = "key_mask_" + std::to_string(i);
        const std::string offsetsName = "key_offsets_" + std::to_string(i);

        ownBuffer(dataName, ptrU8Type, Oz::Index("key_bytes", idx));
        setData(i, dataName);

        if (fieldInfo.IsNullable) {
            ownBuffer(maskName, ptrU8Type, Oz::Ident("mask_bytes"));
            builder.Stmt(Oz::FieldAssign(column(i), "Mask", Oz::Ident(maskName)));
        } else {
            builder.Stmt(Oz::FieldAssign(column(i), "Mask", Oz::NullPtr(types, ptrU8Type)));
        }
        builder.Stmt(Oz::FieldAssign(column(i), "MaskBitOffset", numI32(0)));

        if (isString) {
            ownBuffer(offsetsName, ptrI64Type, offsetsBytes());
            setOffsets(i, Oz::Ident(offsetsName), 8);
        } else {
            setOffsets(i, Oz::NullPtr(types, ptrI64Type), 0);
        }
    }

    for (size_t i = 0; i < layout.Reducers.size(); ++i) {
        const auto& reducer = layout.Reducers[i];
        const size_t columnIdx = key.Fields.size() + i;
        const auto idx = Oz::Int(types, static_cast<int64_t>(i));
        const std::string dataName = "agg_data_" + std::to_string(i);
        const std::string maskName = "agg_mask_" + std::to_string(i);
        const std::string offsetsName = "agg_offsets_" + std::to_string(i);

        if (reducer.IsString()) {
            ownBuffer(dataName, ptrU8Type, Oz::Index("agg_bytes", idx));
            ownBuffer(offsetsName, ptrI64Type, offsetsBytes());
            builder.Stmt(Oz::ArrayAssign("agg_buffers", idx, Oz::Cast(columnPtr(columnIdx), ptrI64Type)));
            setData(columnIdx, dataName);
            setOffsets(columnIdx, Oz::Ident(offsetsName), 8);
        } else {
            ownBuffer(dataName, ptrI64Type, Oz::Index("agg_bytes", idx));
            builder.Stmt(Oz::ArrayAssign("agg_buffers", idx, Oz::Ident(dataName)));
            setData(columnIdx, dataName);
            setOffsets(columnIdx, Oz::NullPtr(types, ptrI64Type), 0);
        }

        if (reducer.IsNullableOutput) {
            ownBuffer(maskName, ptrU8Type, Oz::Ident("mask_bytes"));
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

    builder.Var("finalized", i64Type, Oz::Call("agg_finalize", {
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
            Oz::Block({Oz::Return(Oz::Int(types, -1))})))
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
    auto i64Type = types.MakeInteger(TIntegerType::I64);
    auto ptrI64Type = types.MakePointer(i64Type);
    auto ptrPtrI64Type = types.MakePointer(ptrI64Type);
    auto ptrKeyType = types.MakePointer(key.StoredType);
    auto ptrU8Type = types.MakePointer(
        types.MakeInteger(TIntegerType::U8));
    auto hashTableRefType = types.MakeReference(
        AsNamed(types, "HashTable", std::move(hashTableType)));
    auto outputAt = [&](size_t fieldIndex) -> TExprPtr {
        return NOz::Index(NOz::Ident("output_key_bytes"), NOz::Int(types, static_cast<int64_t>(fieldIndex)));
    };

    NOz::TFunBuilder builder("agg_measure_outputs");
    builder
        .Param("ht", hashTableRefType)
        .Param("output_key_bytes", ptrI64Type)
        .Param("output_agg_bytes", ptrI64Type)
        .Param("output_capacity", i64Type)
        .Return(i64Type)
        .Var("size", i64Type, NOz::Field("ht", "Size"))
        .Stmt(NOz::If(NOz::Bin("<"_op, NOz::Ident("output_capacity"), NOz::Ident("size")),
            NOz::Block({NOz::Return(NOz::Int(types, -1))})))
        .Var("group_keys", ptrKeyType, NOz::Cast(NOz::Field("ht", "GroupKeys"), ptrKeyType));
    // The bytes that the output of key field `fieldIndex` needs.
    auto setKeyBytes = [&](size_t fieldIndex, TExprPtr bytes) {
        return NOz::ArrayAssign("output_key_bytes",
            NOz::Int(types, static_cast<int64_t>(fieldIndex)), std::move(bytes));
    };

    for (size_t fieldIndex = 0; fieldIndex < key.Fields.size(); ++fieldIndex) {
        const auto logical = UnwrapNamedValueType(key.Fields[fieldIndex].Type);
        if (ContainsLogicalString(key.Fields[fieldIndex].Type) &&
            !TMaybeType<TStringType>(logical)) {
            throw std::logic_error(
                "GenGenericAggregateMeasureAst: nested variable-width output "
                "is not supported");
        }
        if (TMaybeType<TStringType>(logical)) {
            builder.Stmt(setKeyBytes(fieldIndex, NOz::Int(types, 0)));
        } else if (TMaybeType<TBoolType>(logical)) {
            builder.Stmt(setKeyBytes(fieldIndex, NOz::Call("qdb_mask_bytes", {NOz::Ident("size")})));
        } else {
            builder.Stmt(setKeyBytes(fieldIndex, NOz::Mul(NOz::Ident("size"),
                NOz::Int(types, static_cast<int64_t>(key.Fields[fieldIndex].Size)))));
        }
    }

    if (HasStringReducer(layout)) {
        builder.Var("agg_buffers", ptrPtrI64Type, NOz::Field("ht", "AggBuffers"));
    }
    for (size_t i = 0; i < layout.Reducers.size(); ++i) {
        const auto& reducer = layout.Reducers[i];
        TExprPtr bytes;
        if (reducer.IsString()) {
            bytes = NOz::Call("agg_string_measure", {
                    NOz::Index("agg_buffers", NOz::Int(types, static_cast<int64_t>(reducer.ExtraBufIdx))),
                    NOz::Ident("size")});
        } else if (reducer.IsBool()) {
            bytes = NOz::Call("qdb_mask_bytes", {NOz::Ident("size")});
        } else {
            bytes = NOz::Mul(NOz::Ident("size"), NOz::Int(types, AggStateByteWidth(reducer)));
        }
        builder.Stmt(NOz::ArrayAssign(
            "output_agg_bytes", NOz::Int(types, static_cast<int64_t>(i)), std::move(bytes)));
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
            TExprPtr stored = NOz::Field(keyAt(), "key_" + std::to_string(fieldIndex));
            auto size = NOz::Field(std::move(stored), "Size");
            stmts.push_back(setKeyBytes(fieldIndex, NOz::Add(outputAt(fieldIndex), std::move(size))));
        }
        return stmts;
    };
    std::vector<TExprPtr> swiss{NOz::Var("slot", i64Type), NOz::Assign("slot", NOz::Int(types, 0))};
    auto loop = addKeyBytes([&] {
        return NOz::Index(NOz::Ident("group_keys"), NOz::Ident("slot"));
    });
    loop.push_back(NOz::Assign("slot", NOz::Add(NOz::Ident("slot"), NOz::Int(types, 1))));
    swiss.push_back(NOz::While(NOz::Bin("<"_op, NOz::Ident("slot"), NOz::Ident("size")),
        NOz::Block(std::move(loop))));
    if (rows && stringKey) {
        auto rowStmts = addKeyBytes([&] { return NOz::Index("row_key", NOz::Int(types, 0)); });
        rowStmts.insert(rowStmts.begin(), {
            NOz::Var("row_key", ptrKeyType),
            NOz::Assign("row_key", RowPointer(types, "row", rows->KeyOffset, ptrKeyType)),
        });
        builder.Stmt(NOz::If(NOz::Call("agr_active", {NOz::Ident("ht")}),
            ArenaRowsLoopAst(types, std::move(rowStmts)), NOz::Block(std::move(swiss))));
    } else {
        for (auto& stmt : swiss) {
            builder.Stmt(std::move(stmt));
        }
    }
    builder.Stmt(NOz::Return(NOz::Ident("size")));
    return NOz::Block({std::move(builder).Build()});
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

    // buf[dense_slot]
    auto slotOf = [&](const std::string& buf) {
        return NOz::Index(buf, NOz::Ident("dense_slot"));
    };
    // buf[dense_slot] = value
    auto storeSlot = [&](const std::string& buf, TExprPtr value) {
        return NOz::ArrayAssign(buf, NOz::Ident("dense_slot"), std::move(value));
    };
    // buf[dense_slot] += 1
    auto incrementSlot = [&](const std::string& buf) {
        return storeSlot(buf, NOz::Add(slotOf(buf), NOz::Int(types, 1)));
    };
    auto bitcast = [&](TExprPtr e, TTypePtr type) -> TExprPtr {
        return NQumir::MakeIntrusive<TBitcastExpr>(loc, std::move(e), std::move(type));
    };
    // The test that `value` replaces `prev` in a min or a max.
    auto better = [](const std::string& func, TExprPtr value, TExprPtr prev) {
        return NOz::Bin(func == "min" ? "<"_op : ">"_op, std::move(value), std::move(prev));
    };
    // The min or max of `value` and `prev`; `value` alone when `seed` holds.
    auto extremum = [&](const std::string& func, TExprPtr seed, TExprPtr value, TExprPtr prev) {
        return NOz::If(std::move(seed), value, NOz::If(better(func, value, prev), value, prev));
    };
    // A BinInt is an i128; aggregate state still lives in two i64 slot words,
    // so it is split and reassembled here rather than read as struct fields.
    auto i128Type = types.MakeInteger(TIntegerType::I128);
    auto shift64 = [&]() {
        return NOz::TypedInt(types, 64, i128Type);
    };
    auto binInt = [&](TExprPtr lo, TExprPtr hi) -> TExprPtr {
        // The low half must not sign-extend, so it goes through u64 first.
        auto loWide = NOz::Cast(NOz::Cast(std::move(lo), u64Type), i128Type);
        auto hiWide = NOz::Bin("<<"_op, NOz::Cast(std::move(hi), i128Type), shift64());
        return NQumir::MakeIntrusive<TStructConstructExpr>(loc, binIntType,
            std::vector<TExprPtr>{NOz::Bin("|"_op, std::move(hiWide), std::move(loWide))},
            std::vector<std::string>{"V"});
    };
    auto storeBinInt = [&](const std::string& loBuf,
                           const std::string& hiBuf) -> std::vector<TExprPtr> {
        auto raw = [&]() {
            return NOz::Field("next", "V");
        };
        return {
            storeSlot(loBuf, NOz::Cast(raw(), i64Type)),
            storeSlot(hiBuf, NOz::Cast(NOz::Bin(">>"_op, raw(), shift64()), i64Type)),
        };
    };
    auto binIntAccumulate = [&](const std::string& func,
                                TExprPtr seed) -> TExprPtr {
        if (func == "sum") {
            return NOz::Add(NOz::Ident("prev"), NOz::Ident("value"));
        }
        if (func == "min" || func == "max") {
            return extremum(func, std::move(seed), NOz::Ident("value"), NOz::Ident("prev"));
        }
        throw std::logic_error(
            "GenReducerFunDecls: unsupported BinInt aggregate: " + func);
    };

    std::vector<TExprPtr> result;
    result.reserve(layout.Reducers.size());
    for (size_t i = 0; i < layout.Reducers.size(); ++i) {
        const auto& r = layout.Reducers[i];
        const std::string& func = r.Func;

        if (r.IsString()) {
            continue;
        }

        NOz::TFunBuilder builder("reduce_" + std::to_string(i));
        if (r.IsBinInt()) {
            const std::string loBuf = "lo_buf";
            const std::string hiBuf = "hi_buf";
            builder
                .Param(loBuf, ptrI64Type)
                .Param(hiBuf, ptrI64Type)
                .Param("dense_slot", i64Type);
            if (r.NeedsValidity) {
                builder.Param("valid_buf", ptrI64Type);
            }
            builder
                .Param("value", binIntType)
                .Param(r.NeedsValidity ? "value_is_valid" : "is_new", boolType)
                .Return(voidType)
                .Var("prev", binIntType, binInt(slotOf(loBuf), slotOf(hiBuf)))
                .Var("next", binIntType);
            if (r.NeedsValidity) {
                auto stores = storeBinInt(loBuf, hiBuf);
                std::vector<TExprPtr> inner = {
                    NOz::Assign("next", binIntAccumulate(func,
                        NOz::Bin("=="_op, slotOf("valid_buf"), NOz::Int(types, 0)))),
                };
                inner.insert(inner.end(),
                    std::make_move_iterator(stores.begin()),
                    std::make_move_iterator(stores.end()));
                inner.push_back(incrementSlot("valid_buf"));
                builder.Stmt(NOz::If(NOz::Ident("value_is_valid"), NOz::Block(std::move(inner))));
            } else {
                builder.Assign("next", binIntAccumulate(func, NOz::Ident("is_new")));
                for (auto& stmt : storeBinInt(loBuf, hiBuf)) {
                    builder.Stmt(std::move(stmt));
                }
            }
            result.push_back(std::move(builder).Build());
            continue;
        }

        // Shape A: scalar accumulator over a single i64 buffer slot. Used for
        // the whole non-nullable-argument path and for count(*). Byte-identical
        // to the historical reducer contract.
        if (!r.NeedsValidity) {
            builder
                .Param("prev", i64Type)
                .Param("value", i64Type)
                .Param("is_new", boolType)
                .Return(i64Type);
            TExprPtr resultExpr;
            if (r.IsFloat()) {
                // f64 reducer: states/values are carried as i64 bits, so we
                // bitcast to f64, run f64 arithmetic, and bitcast back to i64.
                auto prevF = bitcast(NOz::Ident("prev"), f64Type);
                auto valueF = bitcast(NOz::Ident("value"), f64Type);
                if (func == "sum") {
                    resultExpr = bitcast(NOz::Add(prevF, valueF), i64Type);
                } else if (func == "min" || func == "max") {
                    resultExpr = bitcast(extremum(func, NOz::Ident("is_new"), valueF, prevF), i64Type);
                } else {
                    throw std::logic_error(
                        "GenReducerFunDecls: unsupported float aggregate: " + func);
                }
            } else if (func == "count") {
                resultExpr = NOz::Add(NOz::Ident("prev"), NOz::Int(types, 1));
            } else if (func == "sum") {
                resultExpr = NOz::Add(NOz::Ident("prev"), NOz::Ident("value"));
            } else if (func == "min" || func == "max") {
                resultExpr = extremum(func, NOz::Ident("is_new"), NOz::Ident("value"), NOz::Ident("prev"));
            } else {
                throw std::logic_error(
                    "GenReducerFunDecls: unknown aggregate function: " + func);
            }
            builder.Stmt(NOz::Return(std::move(resultExpr)));
            result.push_back(std::move(builder).Build());
            continue;
        }

        // Shape B-count: count(arg) with a nullable argument. Only counts rows
        // whose argument is non-null; count(*) never reaches here (HasArg false).
        if (func == "count") {
            builder
                .Param("buf", ptrI64Type)
                .Param("dense_slot", i64Type)
                .Param("value_is_valid", boolType)
                .Return(voidType)
                .Stmt(NOz::If(NOz::Ident("value_is_valid"), NOz::Block({incrementSlot("buf")})));
            result.push_back(std::move(builder).Build());
            continue;
        }

        // Shape B-agg: sum/min/max with a nullable argument. valid_buf tracks the
        // number of non-null contributions seen so far; the first valid value
        // seeds buf, and only later values accumulate/compare (so min/max never
        // fold against the zero-initialized buffer).
        builder
            .Param("buf", ptrI64Type)
            .Param("valid_buf", ptrI64Type)
            .Param("dense_slot", i64Type)
            .Param("value", i64Type)
            .Param("value_is_valid", boolType)
            .Return(voidType);
        auto storeValue = [&]() {
            return storeSlot("buf", NOz::Ident("value"));
        };
        TExprPtr accumulate;
        if (r.IsFloat()) {
            // States/values carried as i64 bits: bitcast to f64, op, bitcast back.
            auto prevF = bitcast(slotOf("buf"), f64Type);
            auto valueF = bitcast(NOz::Ident("value"), f64Type);
            if (func == "sum") {
                accumulate = storeSlot("buf", bitcast(NOz::Add(prevF, valueF), i64Type));
            } else if (func == "min" || func == "max") {
                accumulate = NOz::If(better(func, valueF, prevF), NOz::Block({storeValue()}));
            } else {
                throw std::logic_error(
                    "GenReducerFunDecls: unsupported float aggregate: " + func);
            }
        } else if (func == "sum") {
            accumulate = storeSlot("buf", NOz::Add(slotOf("buf"), NOz::Ident("value")));
        } else if (func == "min" || func == "max") {
            accumulate = NOz::If(
                better(func, NOz::Ident("value"), slotOf("buf")), NOz::Block({storeValue()}));
        } else {
            throw std::logic_error(
                "GenReducerFunDecls: unknown aggregate function: " + func);
        }
        auto seedOrAccumulate = NOz::If(NOz::Bin("=="_op, slotOf("valid_buf"), NOz::Int(types, 0)),
            NOz::Block({storeValue()}),
            NOz::Block({std::move(accumulate)}));
        builder.Stmt(NOz::If(NOz::Ident("value_is_valid"), NOz::Block({
            std::move(seedOrAccumulate),
            incrementSlot("valid_buf"),
        })));
        result.push_back(std::move(builder).Build());
    }
    return result;
}

NQumir::NAst::TExprPtr GenApplyReducersFunDecl(NQumir::NAst::TTypeFactory& types, const TAggReducerLayout& layout)
{
    using namespace NQumir::NAst;

    auto i64Type = types.MakeInteger();
    auto boolType = types.Make<TBoolType>();
    auto ptrI64Type = types.MakePointer(i64Type);

    NOz::TFunBuilder builder("agg_apply_reducers");
    builder
        .Param("agg_buffers", types.MakePointer(ptrI64Type))
        .Param("dense_slot", i64Type)
        .Param("value", i64Type)
        .Param("value_is_valid", boolType)
        .Param("is_new", boolType)
        .Return(types.Make<TVoidType>());
    auto bindBuffer = [&](const std::string& name, int index) {
        builder.Var(name, ptrI64Type, NOz::Index("agg_buffers", NOz::Int(types, index)));
    };

    for (size_t i = 0; i < layout.Reducers.size(); ++i) {
        const auto& r = layout.Reducers[i];
        const std::string bufName = "buf_" + std::to_string(i);
        const std::string reduceName = "reduce_" + std::to_string(i);
        bindBuffer(bufName, r.ValueBufIdx);
        if (r.IsBinInt() || r.IsString()) {
            // Legacy aht_update/agg_apply_reducers carries a single i64 value.
            // Wide/string aggregation is handled by the fused dispatch path, which
            // materializes typed per-column values before calling reducers.
            continue;
        }

        if (!r.NeedsValidity) {
            // Shape A: out-of-line scalar reducer; capture and store the result.
            auto prev = NOz::Index(bufName, NOz::Ident("dense_slot"));
            auto call = NOz::Call(reduceName, {prev, NOz::Ident("value"), NOz::Ident("is_new")});
            builder.Stmt(NOz::ArrayAssign(bufName, NOz::Ident("dense_slot"), call));
            continue;
        }

        if (r.Func == "count") {
            // Shape B-count: in-place reducer, no return value.
            builder.Stmt(NOz::Call(reduceName, {
                NOz::Ident(bufName), NOz::Ident("dense_slot"), NOz::Ident("value_is_valid")}));
            continue;
        }

        // Shape B-agg: in-place reducer over value buffer + valid-count buffer.
        const std::string validName = "validbuf_" + std::to_string(i);
        bindBuffer(validName, r.ValidBufIdx);
        builder.Stmt(NOz::Call(reduceName, {
            NOz::Ident(bufName), NOz::Ident(validName), NOz::Ident("dense_slot"),
            NOz::Ident("value"), NOz::Ident("value_is_valid")}));
    }

    return std::move(builder).Build();
}

} // namespace NKernel
} // namespace NQdb
