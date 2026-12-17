#pragma once

#include <qdb/plan/types/nullable.h>

#include <qumir/parser/type.h>
#include <qumir/parser/type_factory.h>

namespace NQdb {

// The struct of qumirdb.oz's `(type StringDictionary ...)`: the TStringDictionary of io.h.
inline NQumir::NAst::TTypePtr StringDictionaryLayout(NQumir::NAst::TTypeFactory& types) {
    using NQumir::NAst::TIntegerType;
    const auto i64Type = types.MakeInteger();
    return types.MakeStruct({
        {"Size", i64Type},
        {"Offsets", types.MakePointer(i64Type)},
        {"Data", types.MakePointer(types.MakeInteger(TIntegerType::U8))},
        {"Hashes", types.MakePointer(types.MakeInteger(TIntegerType::U64))},
        {"Codes", types.MakePointer(types.MakeInteger(TIntegerType::I32))},
    });
}

// The struct of qumirdb.oz's `(type DictKey ...)`, a stored group key of an interned column.
inline NQumir::NAst::TTypePtr DictKeyLayout(NQumir::NAst::TTypeFactory& types) {
    using NQumir::NAst::TIntegerType;
    return types.MakeStruct({
        {"Data", types.MakePointer(types.MakeInteger(TIntegerType::U8))},
        {"Size", types.MakeInteger()},
        {"Code", types.MakeInteger()},
    });
}

inline NQumir::NAst::TTypePtr StringDictionaryType(NQumir::NAst::TTypeFactory& types) {
    return types.MakeNamed("StringDictionary", StringDictionaryLayout(types));
}

// The struct of qumirdb.oz's `(type DictString <struct (Code i32) (Dict <ptr StringDictionary>)>)`.
inline NQumir::NAst::TTypePtr DictStringLayout(NQumir::NAst::TTypeFactory& types) {
    return types.MakeStruct({
        {"Code", types.MakeInteger(NQumir::NAst::TIntegerType::I32)},
        {"Dict", types.MakePointer(StringDictionaryType(types))},
    });
}

// A VARCHAR column that a scan reads as dictionary codes, built complete. Only lowered
// plans carry it, as DECIMAL becomes its storage there; SQL types stay VARCHAR.
inline NQumir::NAst::TTypePtr MakeDictStringType(NQumir::NAst::TTypeFactory& types) {
    return types.MakeNamed("DictString", DictStringLayout(types));
}

// Whether `type` itself, not a Nullable of it, is DictString.
inline bool IsDictStringValueType(const NQumir::NAst::TTypePtr& type) {
    auto named = NQumir::NAst::TMaybeType<NQumir::NAst::TNamedType>(type);
    return named && named.Cast()->Name == "DictString";
}

// Whether `type` is the DictKey that stores a group key of an interned column.
inline bool IsDictKeyType(const NQumir::NAst::TTypePtr& type) {
    auto named = NQumir::NAst::TMaybeType<NQumir::NAst::TNamedType>(type);
    return named && named.Cast()->Name == "DictKey";
}

// Whether `type` is DictString or a Nullable of it.
inline bool IsDictStringType(const NQumir::NAst::TTypePtr& type) {
    return IsDictStringValueType(UnwrapNullableType(type));
}

// The SQL type of a lowered column type: VARCHAR for a DictString, keeping nullability.
inline NQumir::NAst::TTypePtr SqlValueType(
    NQumir::NAst::TTypeFactory& types,
    const NQumir::NAst::TTypePtr& type)
{
    if (!IsDictStringType(type)) {
        return type;
    }
    auto string = types.Make<NQumir::NAst::TStringType>();
    return IsNullableType(type) ? MakeNullableType(types, string) : string;
}

} // namespace NQdb
