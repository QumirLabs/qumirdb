#pragma once

#include <qdb/plan/types/dict_string.h>
#include <qdb/plan/types/nullable.h>
#include <qdb/utils/time_text.h>

#include <qumir/location.h>
#include <qumir/parser/ast.h>
#include <qumir/parser/type.h>
#include <qumir/parser/type_factory.h>

#include <cstdint>
#include <expected>
#include <optional>
#include <string>
#include <string_view>

namespace NQdb {

// DATE is a day count, an i32 in a column: `<named DATE [i32]>` over that i32. A
// min/max aggregate keeps its value in the i64 state of every integer aggregate, so its
// DATE is an I64 one. The argument keeps the two apart.
inline NQumir::NAst::TTypePtr MakeDateType(
    NQumir::NAst::TTypeFactory& types,
    NQumir::NAst::TIntegerType::EKind kind = NQumir::NAst::TIntegerType::I32)
{
    const NQumir::NAst::TTypePtr storage = types.MakeInteger(kind);
    return types.MakeNamed("DATE", storage, {NQumir::NAst::TGenericArg::TypeArg(storage)});
}

// An instant in microseconds since 1970-01-01T00:00:00Z, without a time zone.
inline NQumir::NAst::TTypePtr MakeTimestampType(NQumir::NAst::TTypeFactory& types) {
    const NQumir::NAst::TTypePtr storage = types.MakeInteger(NQumir::NAst::TIntegerType::I64);
    return types.MakeNamed("TIMESTAMP", storage, {NQumir::NAst::TGenericArg::TypeArg(storage)});
}

// An exact duration in microseconds.
inline NQumir::NAst::TTypePtr MakeIntervalType(NQumir::NAst::TTypeFactory& types) {
    const NQumir::NAst::TTypePtr storage = types.MakeInteger(NQumir::NAst::TIntegerType::I64);
    return types.MakeNamed("INTERVAL", storage, {NQumir::NAst::TGenericArg::TypeArg(storage)});
}

// qumirdb.oz's `(type DATE i32)`, the target of a SQL cast to DATE. Built complete,
// as the qumirdb.oz declaration completes it.
inline NQumir::NAst::TTypePtr DateCastTarget(NQumir::NAst::TTypeFactory& types) {
    return types.MakeNamed("DATE", types.MakeInteger(NQumir::NAst::TIntegerType::I32));
}

// The storage integer of a value type named `name` (DATE, TIMESTAMP or INTERVAL), else null.
inline const NQumir::NAst::TIntegerType* NamedStorageType(const NQumir::NAst::TTypePtr& type, std::string_view name) {
    auto named = NQumir::NAst::TMaybeType<NQumir::NAst::TNamedType>(type);
    if (!named || named.Cast()->Name != name || named.Cast()->TypeArgs.size() != 1) {
        return nullptr;
    }
    return NQumir::NAst::TMaybeType<NQumir::NAst::TIntegerType>(named.Cast()->TypeArgs[0].Type).Cast();
}

// The storage integer of a DATE value type, else null.
inline const NQumir::NAst::TIntegerType* DateStorageType(const NQumir::NAst::TTypePtr& type) {
    return NamedStorageType(type, "DATE");
}

// The storage integer of a DATE, TIMESTAMP or INTERVAL value type, else null.
inline const NQumir::NAst::TIntegerType* TemporalStorageType(const NQumir::NAst::TTypePtr& type) {
    for (const auto name : {"DATE", "TIMESTAMP", "INTERVAL"}) {
        if (const auto* storage = NamedStorageType(type, name)) {
            return storage;
        }
    }
    return nullptr;
}

inline bool IsDateType(const NQumir::NAst::TTypePtr& type) {
    return DateStorageType(UnwrapNullableType(type)) != nullptr;
}

// A DATE, or an INTEGER that holds a day count, as a DATE column of a JSON fixture or of the
// browser workbench does: a day INTERVAL adds days to either.
inline bool IsDayCountType(const NQumir::NAst::TTypePtr& type) {
    auto integer = NQumir::NAst::TMaybeType<NQumir::NAst::TIntegerType>(UnwrapNullableType(type));
    return IsDateType(type) || (integer && integer.Cast()->Width == NQumir::NAst::TIntegerType::I32);
}

inline bool IsTimestampType(const NQumir::NAst::TTypePtr& type) {
    return NamedStorageType(UnwrapNullableType(type), "TIMESTAMP") != nullptr;
}

inline bool IsIntervalType(const NQumir::NAst::TTypePtr& type) {
    return NamedStorageType(UnwrapNullableType(type), "INTERVAL") != nullptr;
}

inline bool IsTemporalType(const NQumir::NAst::TTypePtr& type) {
    return TemporalStorageType(UnwrapNullableType(type)) != nullptr;
}

// The type that value types `a` and `b`, one of them a DATE, TIMESTAMP or INTERVAL, meet in
// (comparisons, join keys, set operations, CASE, COALESCE): a DATE beside a TIMESTAMP is the
// TIMESTAMP of its midnight UTC, two DATEs the wider one; null when there is none.
NQumir::NAst::TTypePtr CommonTemporalType(
    NQumir::NAst::TTypeFactory& types, const NQumir::NAst::TTypePtr& a, const NQumir::NAst::TTypePtr& b);

// Qumir's UnwrapNamedType that keeps a DATE, TIMESTAMP or INTERVAL, whose rules and output
// are their own. A DictString is kept too: code that does not know dictionaries then fails
// on an unsupported type instead of reading codes as a struct.
inline NQumir::NAst::TTypePtr UnwrapNamedValueType(const NQumir::NAst::TTypePtr& type) {
    return TemporalStorageType(type) || IsDictStringValueType(type) ? type : NQumir::NAst::UnwrapNamedType(type);
}

// An integer type, or the storage integer of a DATE, TIMESTAMP or INTERVAL: they move and
// compare as one.
inline NQumir::NAst::TMaybeType<NQumir::NAst::TIntegerType> MaybeIntegerType(
    const NQumir::NAst::TTypePtr& type)
{
    if (const auto* storage = TemporalStorageType(type)) {
        return NQumir::NAst::TMaybeType<NQumir::NAst::TIntegerType>(storage);
    }
    return NQumir::NAst::TMaybeType<NQumir::NAst::TIntegerType>(type);
}

// The day count of the DATE cell `row` of a column of type `type` (IsDateType).
inline int64_t DateCellDays(const char* data, int64_t row, const NQumir::NAst::TTypePtr& type) {
    return DateStorageType(UnwrapNullableType(type))->Width == NQumir::NAst::TIntegerType::I64
        ? reinterpret_cast<const int64_t*>(data)[row]
        : reinterpret_cast<const int32_t*>(data)[row];
}

// A DATE constant: its day count, typed DATE.
NQumir::NAst::TExprPtr MakeDateLiteral(NQumir::NAst::TTypeFactory& types, NQumir::TLocation loc, int32_t days);

// A TIMESTAMP or INTERVAL constant: its microseconds, typed TIMESTAMP or INTERVAL.
NQumir::NAst::TExprPtr MakeTimestampLiteral(NQumir::NAst::TTypeFactory& types, NQumir::TLocation loc, int64_t micros);
NQumir::NAst::TExprPtr MakeIntervalLiteral(NQumir::NAst::TTypeFactory& types, NQumir::TLocation loc, int64_t micros);

// The microseconds of a timestamp string (qdb_try_parse_timestamp), or the error.
std::expected<int64_t, std::string> ParseTimestamp(std::string_view text);

// The TIMESTAMP constant of a timestamp string, or the error.
std::expected<NQumir::NAst::TExprPtr, std::string> ParseTimestampLiteral(
    NQumir::NAst::TTypeFactory& types, NQumir::TLocation loc, std::string_view text);

// The DATE constant of a date string, or the error PostgreSQL reports for an invalid one.
std::expected<NQumir::NAst::TExprPtr, std::string> ParseDateLiteral(
    NQumir::NAst::TTypeFactory& types, NQumir::TLocation loc, std::string_view text);

// The BOOLEAN constant of a string as PostgreSQL's boolin reads it, or its error for
// other text.
std::expected<NQumir::NAst::TExprPtr, std::string> ParseBoolLiteral(
    NQumir::NAst::TTypeFactory& types, NQumir::TLocation loc, std::string_view text);

// The literal the parser writes for a quoted string, else null; a CAST to VARCHAR is typed
// and stays one. PostgreSQL types such a literal by the operand it meets.
const NQumir::NAst::TStringLiteralExpr* QuotedLiteral(const NQumir::NAst::TExprPtr& expr);

} // namespace NQdb
