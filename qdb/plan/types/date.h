#pragma once

#include <qdb/plan/types/dict_string.h>
#include <qdb/plan/types/nullable.h>

#include <qumir/location.h>
#include <qumir/parser/ast.h>
#include <qumir/parser/type.h>
#include <qumir/parser/type_factory.h>

#include <cstdint>
#include <cstdio>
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

// The ISO 8601 date of a day count since 1970-01-01 in the proleptic Gregorian calendar,
// as qdb_string_from_date prints it: at least four year digits and a minus sign when
// negative. Howard Hinnant's civil_from_days ("chrono-Compatible Low-Level Date
// Algorithms").
inline std::string FormatDate(int64_t days) {
    const int64_t z = days + 719468;
    const int64_t era = (z >= 0 ? z : z - 146096) / 146097;
    const int64_t doe = z - era * 146097;
    const int64_t yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    const int64_t doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    const int64_t mp = (5 * doy + 2) / 153;
    const int day = static_cast<int>(doy - (153 * mp + 2) / 5 + 1);
    const int month = static_cast<int>(mp < 10 ? mp + 3 : mp - 9);
    const int64_t year = yoe + era * 400 + (month <= 2);
    char buf[40];
    const int size = std::snprintf(buf, sizeof(buf), year < 0 ? "-%04lld-%02d-%02d" : "%04lld-%02d-%02d",
        static_cast<long long>(year < 0 ? -year : year), month, day);
    return std::string(buf, static_cast<size_t>(size));
}

inline constexpr int64_t MicrosPerDay = 86'400'000'000;

// The ISO 8601 UTC text of a TIMESTAMP, as qdb_string_from_timestamp prints it. A year
// outside 0000..9999 has a sign and at least five digits (ISO 8601 expanded years).
inline std::string FormatTimestamp(int64_t micros) {
    // Floor division: an instant before 1970 belongs to the day that starts before it.
    // The remainder is adjusted, not multiplied back: days * MicrosPerDay overflows near INT64_MIN.
    int64_t days = micros / MicrosPerDay;
    int64_t time = micros % MicrosPerDay;
    if (time < 0) {
        time += MicrosPerDay;
        --days;
    }
    char buf[32];
    const int size = std::snprintf(buf, sizeof(buf), "T%02d:%02d:%02d.%06dZ",
        static_cast<int>(time / 3'600'000'000), static_cast<int>(time / 60'000'000 % 60),
        static_cast<int>(time / 1'000'000 % 60), static_cast<int>(time % 1'000'000));
    std::string date = FormatDate(days);
    if (date[0] != '-' && date.size() > 10) {
        date.insert(0, "+");
    } else if (date[0] == '-' && date.size() == 11) {
        date.insert(1, "0");
    }
    return date + std::string(buf, static_cast<size_t>(size));
}

// The text of an INTERVAL in results: an XML Schema xs:dayTimeDuration with every field
// and six fraction digits, [-]PnDTnHnMn.nnnnnnS.
// Hours stay below 24 and minutes and seconds below 60; a day is exactly 86400 s.
inline std::string FormatInterval(int64_t micros) {
    const uint64_t magnitude = micros < 0 ? 0 - static_cast<uint64_t>(micros) : static_cast<uint64_t>(micros);
    const uint64_t time = magnitude % MicrosPerDay;
    char buf[64];
    const int size = std::snprintf(buf, sizeof(buf), "%sP%lluDT%lluH%lluM%llu.%06lluS", micros < 0 ? "-" : "",
        static_cast<unsigned long long>(magnitude / MicrosPerDay),
        static_cast<unsigned long long>(time / 3'600'000'000),
        static_cast<unsigned long long>(time / 60'000'000 % 60),
        static_cast<unsigned long long>(time / 1'000'000 % 60),
        static_cast<unsigned long long>(time % 1'000'000));
    return std::string(buf, static_cast<size_t>(size));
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
