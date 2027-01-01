#include <qdb/kernel/column_value.h>
#include <qdb/kernel/builder.h>
#include <qdb/kernel/gen.h>
#include <qdb/plan/types/date.h>
#include <qdb/plan/types/dict_string.h>
#include <qdb/plan/types/decimal.h>
#include <qdb/plan/types/nullable.h>
#include <qdb/plan/types/type_text.h>

#include <qumir/parser/operator.h>

#include <stdexcept>
#include <utility>
#include <vector>

namespace NQdb::NKernel {

namespace Oz = NOz;

int64_t FixedValueWidth(const NQumir::NAst::TTypePtr& type) {
    using namespace NQumir::NAst;
    if (HasBinIntLayout(type)) {
        return 16;
    }
    // Tasks call this, so it reads the storage width without building a storage type.
    if (auto decimal = DecimalSpecOf(type)) {
        return DecimalStorageBytes(*decimal);
    }
    if (IsDictStringType(type)) {
        return 4;
    }
    const auto& valueType = UnwrapNamedValueType(UnwrapNullableType(type));
    if (auto integer = MaybeIntegerType(valueType)) {
        return integer.Cast()->BitWidth() / 8;
    }
    if (auto floating = TMaybeType<TFloatType>(valueType)) {
        return floating.Cast()->BitWidth() / 8;
    }
    if (TMaybeType<TBoolType>(valueType)) {
        return 1;
    }
    return 0;
}

namespace {

// The type a column of `logicalType` loads as, before BinInt and string views:
// without nullability, and a decimal as its storage, a BinInt or the plain i64
// of p <= 18.
NQumir::NAst::TTypePtr LoadedValueType(
    NQumir::NAst::TTypeFactory& types,
    const NQumir::NAst::TTypePtr& logicalType)
{
    auto valueType = IsNullableType(logicalType) ? UnwrapNullableType(logicalType) : logicalType;
    if (auto decimal = DecimalSpecOfValueType(valueType)) {
        valueType = DecimalStorageType(types, *decimal);
    }
    return valueType;
}

} // namespace

NQumir::NAst::TTypePtr ColumnValueType(
    NQumir::NAst::TTypeFactory& types,
    const NQumir::NAst::TTypePtr& logicalType,
    const NQumir::NAst::TTypePtr& stringViewType)
{
    using namespace NQumir::NAst;
    auto valueType = LoadedValueType(types, logicalType);
    if (IsBinIntStorageType(valueType)) {
        return BinIntStorageType(types);
    }
    if (TMaybeType<TStringType>(UnwrapNamedValueType(valueType))) {
        return AsNamed(types, "StringView", stringViewType);
    }
    return valueType;
}

TColumnValueAst BuildColumnValueAst(
    NQumir::NAst::TTypeFactory& types,
    const std::string& columnName,
    const std::string& rowName,
    const std::string& temporaryPrefix,
    const NQumir::NAst::TTypePtr& logicalType,
    const NQumir::NAst::TTypePtr& stringViewType,
    bool needValue)
{
    using namespace NQumir::NAst;
    using namespace NQumir::NAst::NLiterals;
    NQumir::TLocation loc{};

    auto i32Type = types.MakeInteger(TIntegerType::I32);
    auto i64Type = types.MakeInteger();
    auto u8Type = types.MakeInteger(TIntegerType::U8);
    auto u64Type = types.MakeInteger(TIntegerType::U64);
    auto boolType = types.Make<TBoolType>();
    auto ptrU8Type = types.MakePointer(u8Type);
    auto field = [&](const std::string& name) {
        return Oz::Field(columnName, name);
    };

    const bool nullable = IsNullableType(logicalType);
    auto valueType = LoadedValueType(types, logicalType);
    const bool isBinIntValue = IsBinIntStorageType(valueType);
    auto type = isBinIntValue ? BinIntStorageType(types) : UnwrapNamedValueType(valueType);
    const std::string validName = temporaryPrefix + "_valid";
    const std::string valueName = temporaryPrefix + "_value";
    std::vector<TExprPtr> commonSetup;
    TExprPtr validity;
    if (nullable) {
        auto maskIsNull = Oz::Bin("=="_op, Oz::Cast(field("Mask"), i64Type), Oz::Int(types, 0));
        auto maskBit = Oz::Call("bitoff", {field("Mask"), Oz::Ident(rowName), field("MaskBitOffset")});
        auto isValid = Oz::Bin("||"_op, std::move(maskIsNull), std::move(maskBit));
        commonSetup = {
            Oz::Var(validName, boolType),
            Oz::Assign(validName, std::move(isValid)),
        };
        validity = Oz::Ident(validName);
    } else {
        validity = Oz::Bool(types, true);
    }
    if (!needValue) {
        return {
            .Setup = std::move(commonSetup),
            .IsValid = std::move(validity),
        };
    }

    auto zeroBinInt = [&]() -> TExprPtr {
        auto zero = Oz::TypedInt(types, 0, types.MakeInteger(TIntegerType::I128));
        return NQumir::MakeIntrusive<TStructConstructExpr>(loc, BinIntStorageType(types),
            std::vector<TExprPtr>{std::move(zero)},
            std::vector<std::string>{"V"});
    };

    if (IsDictStringValueType(valueType)) {
        // A NULL row has code 0, which every dictionary has: the code is read unconditionally.
        const std::string codesName = temporaryPrefix + "_codes";
        auto pointerType = types.MakePointer(i32Type);
        commonSetup.insert(commonSetup.end(), {
            Oz::Var(codesName, pointerType),
            Oz::Assign(codesName, Oz::Cast(Oz::Cast(field("Data"), i64Type), pointerType)),
        });
        auto value = NQumir::MakeIntrusive<TStructConstructExpr>(loc, valueType,
            std::vector<TExprPtr>{Oz::Index(Oz::Ident(codesName), Oz::Ident(rowName)), field("Dictionary")});
        return {
            .Setup = std::move(commonSetup),
            .Value = std::move(value),
            .IsValid = std::move(validity),
            .ValueType = valueType,
        };
    }
    if (MaybeIntegerType(type) || TMaybeType<TFloatType>(type) ||
        isBinIntValue)
    {
        auto storageType = isBinIntValue ? BinIntStorageType(types) : valueType;
        auto pointerType = types.MakePointer(storageType);
        auto data = Oz::Cast(Oz::Cast(field("Data"), i64Type), pointerType);
        const std::string dataName = temporaryPrefix + "_data";
        if (!nullable) {
            return {
                .Setup = {
                    Oz::Var(dataName, pointerType),
                    Oz::Assign(dataName, std::move(data)),
                },
                .Value = Oz::Index(Oz::Ident(dataName), Oz::Ident(rowName)),
                .IsValid = std::move(validity),
                .ValueType = storageType,
            };
        }
        commonSetup.insert(commonSetup.end(), {
            Oz::Var(dataName, pointerType),
            Oz::Var(valueName, storageType),
            Oz::Assign(valueName,
                isBinIntValue ? zeroBinInt() : Oz::Cast(Oz::Int(types, 0), storageType)),
            Oz::If(Oz::Ident(validName),
                Oz::Block({
                    Oz::Assign(dataName, std::move(data)),
                    Oz::Assign(valueName, Oz::Index(Oz::Ident(dataName), Oz::Ident(rowName))),
                })),
        });
        return {
            .Setup = std::move(commonSetup),
            .Value = Oz::Ident(valueName),
            .IsValid = std::move(validity),
            .ValueType = storageType,
        };
    }
    if (TMaybeType<TBoolType>(type)) {
        auto data = Oz::Cast(Oz::Cast(field("Data"), i64Type), ptrU8Type);
        auto value = Oz::Call("bitoff", {std::move(data), Oz::Ident(rowName), field("DataBitOffset")});
        if (!nullable) {
            return {
                .Setup = {},
                .Value = std::move(value),
                .IsValid = std::move(validity),
                .ValueType = valueType,
            };
        }
        commonSetup.insert(commonSetup.end(), {
            Oz::Var(valueName, valueType),
            Oz::Assign(valueName, Oz::Bool(types, false)),
            Oz::If(Oz::Ident(validName), Oz::Block({Oz::Assign(valueName, std::move(value))})),
        });
        return {
            .Setup = std::move(commonSetup),
            .Value = Oz::Ident(valueName),
            .IsValid = std::move(validity),
            .ValueType = valueType,
        };
    }
    if (TMaybeType<TStringType>(type)) {
        auto namedStringView = AsNamed(types, "StringView", stringViewType);
        const std::string offsets32Name = temporaryPrefix + "_offsets32";
        const std::string offsets64Name = temporaryPrefix + "_offsets64";
        const std::string startName = temporaryPrefix + "_start";
        const std::string endName = temporaryPrefix + "_end";
        auto ptrI32Type = types.MakePointer(i32Type);
        auto ptrI64Type = types.MakePointer(i64Type);
        std::vector<TExprPtr> offsetSetup = {
            Oz::Var(offsets32Name, ptrI32Type),
            Oz::Var(offsets64Name, ptrI64Type),
            Oz::Var(startName, i64Type),
            Oz::Var(endName, i64Type),
        };
        commonSetup.insert(commonSetup.end(),
            std::make_move_iterator(offsetSetup.begin()),
            std::make_move_iterator(offsetSetup.end()));
        auto buildOffsetsBranch = [&](const std::string& offsetsName) -> TExprPtr {
            auto start = Oz::Bin("-"_op,
                Oz::Cast(Oz::Index(Oz::Ident(offsetsName), Oz::Ident(rowName)), i64Type),
                Oz::Cast(Oz::Index(Oz::Ident(offsetsName), Oz::Int(types, 0)), i64Type));
            auto end = Oz::Bin("-"_op,
                Oz::Cast(Oz::Index(Oz::Ident(offsetsName),
                    Oz::Bin("+"_op, Oz::Ident(rowName), Oz::Int(types, 1))), i64Type),
                Oz::Cast(Oz::Index(Oz::Ident(offsetsName), Oz::Int(types, 0)), i64Type));
            return Oz::Block({
                Oz::Assign(startName, std::move(start)),
                Oz::Assign(endName, std::move(end)),
            });
        };
        std::vector<TExprPtr> loadValue = {
            Oz::Assign(offsets32Name,
                Oz::Cast(Oz::Cast(field("Offsets"), i64Type), ptrI32Type)),
            Oz::Assign(offsets64Name,
                Oz::Cast(Oz::Cast(field("Offsets"), i64Type), ptrI64Type)),
            Oz::If(
                Oz::Bin("=="_op, field("OffsetWidth"), Oz::TypedInt(types, 4, u8Type)),
                buildOffsetsBranch(offsets32Name),
                buildOffsetsBranch(offsets64Name)),
        };
        auto dataAddress = Oz::Bin("+"_op, Oz::Cast(field("Data"), i64Type),
            Oz::Ident(startName));
        auto data = Oz::Cast(std::move(dataAddress), ptrU8Type);
        auto size = Oz::Bin("-"_op, Oz::Ident(endName), Oz::Ident(startName));
        auto value = NQumir::MakeIntrusive<TStructConstructExpr>(loc, namedStringView,
            std::vector<TExprPtr>{std::move(data), std::move(size)});
        if (!nullable) {
            commonSetup.insert(commonSetup.end(),
                std::make_move_iterator(loadValue.begin()),
                std::make_move_iterator(loadValue.end()));
            return {
                .Setup = std::move(commonSetup),
                .Value = std::move(value),
                .IsValid = std::move(validity),
                .ValueType = std::move(namedStringView),
            };
        }
        commonSetup.insert(commonSetup.begin() + 2, {
            Oz::Var(valueName, namedStringView),
            Oz::Assign(valueName,
                NQumir::MakeIntrusive<TStructConstructExpr>(loc, namedStringView,
                    std::vector<TExprPtr>{
                        Oz::NullPtr(types, ptrU8Type), Oz::Int(types, 0)})),
        });
        loadValue.push_back(Oz::Assign(valueName, std::move(value)));
        commonSetup.push_back(Oz::If(Oz::Ident(validName), Oz::Block(std::move(loadValue))));
        return {
            .Setup = std::move(commonSetup),
            .Value = Oz::Ident(valueName),
            .IsValid = std::move(validity),
            .ValueType = std::move(namedStringView),
        };
    }

    throw std::logic_error(
        "BuildColumnValueAst: unsupported logical type " +
        SqlTypeName(logicalType));
}

} // namespace NQdb::NKernel
