#pragma once

#include <qdb/plan/types/nullable.h>

#include <qumir/parser/type.h>
#include <qumir/parser/type_factory.h>

namespace NQdb {

// Whether `type` itself, not a Nullable of it, is DictString: a VARCHAR column that a scan
// reads as dictionary codes. Only lowered plans carry it, as DECIMAL becomes its storage
// there; SQL types stay VARCHAR.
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
