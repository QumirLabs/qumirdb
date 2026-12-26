#include <qdb/kernel/cast_rules.h>
#include <qdb/kernel/gen.h>

#include <qdb/plan/types/date.h>
#include <qdb/plan/types/type_text.h>
#include <qdb/plan/types/decimal.h>

#include <qumir/error.h>

#include <string>

namespace NQdb {
namespace NKernel {

using namespace NQumir::NAst;
using NQumir::TLocation;

namespace {

enum class EKind {
    Bool,
    Integer,
    Float,
    String,
    Date,
    Timestamp,
    Interval,
    Decimal,
    Other,
};

// Classifies a value type in either spelling a cast sees: the planner's (TStringType,
// TIntegerType, a decimal) or qumirdb.oz's (StringView, DATE).
EKind KindOf(const TTypePtr& type) {
    if (!type) {
        return EKind::Other;
    }
    if (IsDecimalType(type)) {
        return EKind::Decimal;
    }
    if (IsDateType(type)) {
        return EKind::Date;
    }
    if (IsTimestampType(type)) {
        return EKind::Timestamp;
    }
    if (IsIntervalType(type)) {
        return EKind::Interval;
    }
    if (auto named = TMaybeType<TNamedType>(type)) {
        const std::string& name = named.Cast()->Name;
        if (name == "StringView") {
            return EKind::String;
        }
        if (name == "DATE") {
            return EKind::Date;
        }
        return KindOf(named.Cast()->UnderlyingType());
    }
    if (TMaybeType<TStringType>(type)) {
        return EKind::String;
    }
    if (TMaybeType<TBoolType>(type)) {
        return EKind::Bool;
    }
    if (MaybeIntegerType(type)) {
        return EKind::Integer;
    }
    if (TMaybeType<TFloatType>(type)) {
        return EKind::Float;
    }
    return EKind::Other;
}

TExprPtr Ident(const std::string& name, TLocation loc) {
    return NQumir::MakeIntrusive<TIdentExpr>(loc, name);
}

TExprPtr Call(const std::string& name, std::vector<TExprPtr> args, TLocation loc) {
    return NQumir::MakeIntrusive<TCallExpr>(loc, Ident(name, loc), std::move(args));
}

TExprPtr Int64(NQumir::NAst::TTypeFactory& types, int64_t value, TLocation loc) {
    auto literal = NQumir::MakeIntrusive<TNumberExpr>(loc, value, types);
    literal->Type = types.MakeInteger();
    return literal;
}

TExprPtr CastToI64(NQumir::NAst::TTypeFactory& types, const TExprPtr& operand, TLocation loc) {
    return NQumir::MakeIntrusive<TCastExpr>(loc, operand, types.MakeInteger());
}

// The scale of a DECIMAL type a rule converts from or to; the kinds guarantee it is one.
int32_t ScaleOf(const TTypePtr& type) {
    return DecimalSpecOfValueType(type)->Scale;
}

int32_t PrecisionOf(const TTypePtr& type) {
    return DecimalSpecOfValueType(type)->Precision;
}

// The digits an integer type can hold; 64-bit takes 20 for u64.
int32_t IntegerDigits(const TTypePtr& type) {
    switch (MaybeIntegerType(UnwrapNamedValueType(type)).Cast()->BitWidth()) {
        case 8:
            return 3;
        case 16:
            return 5;
        case 32:
            return 10;
    }
    return 20;
}

// The digits go to the kernel's scratch arena, like the bytes of `||`; `__arena__` is
// the placeholder the codegen binds to it. One runtime function serves every signed
// width and one every unsigned width: a u64 above 2^63-1 has no i64 to widen to.
TExprPtr IntegerToString(NQumir::NAst::TTypeFactory& types, const TExprPtr& operand, const TTypePtr& from, const TTypePtr&,
    TLocation loc)
{
    const bool isSigned = MaybeIntegerType(UnwrapNamedValueType(from)).Cast()->IsSigned();
    auto wide = NQumir::MakeIntrusive<TCastExpr>(loc, operand,
        types.MakeInteger(isSigned ? TIntegerType::I64 : TIntegerType::U64));
    return Call(isSigned ? "qdb_string_from_i64" : "qdb_string_from_u64",
        {KernelParamIdent(types, "__arena__", loc), std::move(wide)}, loc);
}

// qdb_sql_date is the `cast` operator StringView -> DATE of qumirdb.oz; the rule keeps a
// string column cast to DATE on it after the planner has erased DATE to i32, and erases
// the nominal DATE it returns the same way.
TExprPtr StringToDate(NQumir::NAst::TTypeFactory& types, const TExprPtr& operand, const TTypePtr&, const TTypePtr&, TLocation loc) {
    return NQumir::MakeIntrusive<TCastExpr>(loc, Call("qdb_sql_date", {operand}, loc),
        types.MakeInteger(TIntegerType::I32));
}

// qdb_string_from_date formats the day count as an ISO date into the kernel's arena. The
// operand is cast to DATE first: the rule is chosen by the nominal type the query wrote,
// but the planner has erased the value it carries to i32, and the i32 -> DATE `cast`
// operator of qumirdb.oz restores the type the function takes.
TExprPtr DateToString(NQumir::NAst::TTypeFactory& types, const TExprPtr& operand, const TTypePtr&, const TTypePtr&, TLocation loc) {
    auto date = NQumir::MakeIntrusive<TCastExpr>(loc, operand, DateCastTarget(types));
    return Call("qdb_string_from_date", {KernelParamIdent(types, "__arena__", loc), std::move(date)}, loc);
}

// The conversions of a TIMESTAMP, an i64 of microseconds since 1970-01-01T00:00:00Z, are
// qumirdb.oz functions: DATE -> TIMESTAMP is midnight UTC and raises outside the TIMESTAMP
// range, TIMESTAMP -> DATE rounds toward minus infinity, and the text is ISO 8601 UTC.
TExprPtr DateToTimestamp(NQumir::NAst::TTypeFactory& types, const TExprPtr& operand, const TTypePtr&, const TTypePtr&, TLocation loc) {
    return Call("qdb_timestamp_from_date", {CastToI64(types, operand, loc)}, loc);
}

TExprPtr TimestampToDate(NQumir::NAst::TTypeFactory&, const TExprPtr& operand, const TTypePtr&, const TTypePtr&, TLocation loc) {
    return Call("qdb_date_from_timestamp", {operand}, loc);
}

TExprPtr TimestampToString(NQumir::NAst::TTypeFactory& types, const TExprPtr& operand, const TTypePtr&, const TTypePtr&, TLocation loc) {
    return Call("qdb_string_from_timestamp", {KernelParamIdent(types, "__arena__", loc), operand}, loc);
}

TExprPtr StringToTimestamp(NQumir::NAst::TTypeFactory&, const TExprPtr& operand, const TTypePtr&, const TTypePtr&, TLocation loc) {
    return Call("qdb_sql_timestamp", {operand}, loc);
}

TExprPtr IntervalToString(NQumir::NAst::TTypeFactory& types, const TExprPtr& operand, const TTypePtr&, const TTypePtr&, TLocation loc) {
    return Call("qdb_string_from_interval", {KernelParamIdent(types, "__arena__", loc), operand}, loc);
}

bool IsDecimal64(const TTypePtr& type) {
    return DecimalStorageOf(*DecimalSpecOfValueType(type)) == EDecimalStorage::I64;
}

// A DECIMAL is its unscaled digits in a plain i64 (precision <= 18) or in a BinInt; the
// conversions below come from qumirdb.oz and take the scale as a literal.
// qdb_decimal*_from_* round the value to the target scale, qdb_decimal*_to_* round half
// away from zero and saturate.
TExprPtr IntegerToDecimal(NQumir::NAst::TTypeFactory& types, const TExprPtr& operand, const TTypePtr& from, const TTypePtr& to,
    TLocation loc)
{
    if (!IsDecimal64(to)) {
        return Call("qdb_decimal_from_i64", {CastToI64(types, operand, loc), Int64(types, ScaleOf(to), loc)}, loc);
    }
    // Digits that do not fit the precision raise, like DuckDB, instead of wrapping in i64.
    const bool fits = IntegerDigits(from) <= PrecisionOf(to) - ScaleOf(to);
    if (!fits && !MaybeIntegerType(UnwrapNamedValueType(from)).Cast()->IsSigned()) {
        auto wide = NQumir::MakeIntrusive<TCastExpr>(loc, operand,
            types.MakeInteger(TIntegerType::U64));
        return Call("qdb_decimal64_scale_up_checked_u64",
            {std::move(wide), Int64(types, ScaleOf(to), loc), Int64(types, PrecisionOf(to), loc)}, loc);
    }
    return fits
        ? Call("qdb_decimal64_scale_up", {CastToI64(types, operand, loc), Int64(types, ScaleOf(to), loc)}, loc)
        : Call("qdb_decimal64_scale_up_checked", {CastToI64(types, operand, loc),
            Int64(types, ScaleOf(to), loc), Int64(types, PrecisionOf(to), loc)}, loc);
}

TExprPtr FloatToDecimal(NQumir::NAst::TTypeFactory& types, const TExprPtr& operand, const TTypePtr& from, const TTypePtr& to,
    TLocation loc)
{
    auto floating = TMaybeType<TFloatType>(UnwrapNamedValueType(from));
    if (floating && floating.Cast()->Width == TFloatType::F32) {
        // REAL has its own rounding (six digits first), so it does not go through f64.
        auto wide = Call("qdb_decimal_from_f32", {operand, Int64(types, ScaleOf(to), loc)}, loc);
        return IsDecimal64(to)
            ? Call("qdb_decimal64_narrow_checked", {std::move(wide), Int64(types, PrecisionOf(to), loc)}, loc)
            : wide;
    }
    if (!IsDecimal64(to)) {
        return Call("qdb_decimal_from_f64", {operand, Int64(types, ScaleOf(to), loc)}, loc);
    }
    return Call("qdb_decimal64_from_f64",
        {operand, Int64(types, ScaleOf(to), loc), Int64(types, PrecisionOf(to), loc)}, loc);
}

// Only the scale changes the digits: the same scale is the identity, a larger one
// multiplies by a power of ten, in the wider of the two storages. A scale down would have
// to round and is not implemented.
TExprPtr DecimalToDecimal(NQumir::NAst::TTypeFactory& types, const TExprPtr& operand, const TTypePtr& from, const TTypePtr& to,
    TLocation loc)
{
    const int32_t fromScale = ScaleOf(from);
    const int32_t toScale = ScaleOf(to);
    if (fromScale > toScale) {
        throw NQumir::TError(
            "decimal scale down cast is not implemented: " +
            std::to_string(fromScale) + " -> " + std::to_string(toScale));
    }
    const int32_t delta = toScale - fromScale;
    if (IsDecimal64(from) && IsDecimal64(to)) {
        // A target with fewer integer digits can overflow: it raises instead of wrapping.
        if (PrecisionOf(to) - toScale < PrecisionOf(from) - fromScale) {
            return Call("qdb_decimal64_scale_up_checked",
                {operand, Int64(types, delta, loc), Int64(types, PrecisionOf(to), loc)}, loc);
        }
        return delta == 0
            ? operand
            : Call("qdb_decimal64_scale_up", {operand, Int64(types, delta, loc)}, loc);
    }
    TExprPtr wide = IsDecimal64(from)
        ? Call("qdb_decimal_from_unscaled", {operand}, loc)
        : operand;
    if (delta != 0) {
        wide = Call("qdb_decimal_scale_up", {std::move(wide), Int64(types, delta, loc)}, loc);
    }
    return IsDecimal64(to)
        ? Call("qdb_decimal64_narrow_checked", {std::move(wide), Int64(types, PrecisionOf(to), loc)}, loc)
        : wide;
}

// REAL goes through DOUBLE: the runtime converts only to f64.
TExprPtr DecimalToFloat(NQumir::NAst::TTypeFactory& types, const TExprPtr& operand, const TTypePtr& from, const TTypePtr& to,
    TLocation loc)
{
    auto value = Call(IsDecimal64(from) ? "qdb_decimal64_to_f64" : "qdb_decimal_to_f64",
        {operand, Int64(types, ScaleOf(from), loc)}, loc);
    auto floating = TMaybeType<TFloatType>(UnwrapNamedValueType(to));
    if (floating && floating.Cast()->Width == TFloatType::F32) {
        return NQumir::MakeIntrusive<TCastExpr>(loc, std::move(value),
            types.MakeFloat(TFloatType::F32));
    }
    return value;
}

// SQL TRUE is 1; Qumir's own cast of a bool gives -1 (all bits set).
TExprPtr BoolToNumber(NQumir::NAst::TTypeFactory&, const TExprPtr& operand, const TTypePtr&, const TTypePtr& to,
    TLocation loc)
{
    return NQumir::MakeIntrusive<TCastExpr>(loc, Call("qdb_bool_to_i64", {operand}, loc), to);
}

// Qumir's float -> integer cast truncates; SQL rounds half to even (issue #412). The
// operand is widened to f64: the runtime has no rounding for f32.
TExprPtr FloatToInteger(NQumir::NAst::TTypeFactory& types, const TExprPtr& operand, const TTypePtr&, const TTypePtr& to,
    TLocation loc)
{
    auto wide = NQumir::MakeIntrusive<TCastExpr>(loc, operand,
        types.MakeFloat(TFloatType::F64));
    return NQumir::MakeIntrusive<TCastExpr>(loc, Call("qdb_rint", {std::move(wide)}, loc), to);
}

TExprPtr DecimalToInteger(NQumir::NAst::TTypeFactory& types, const TExprPtr& operand, const TTypePtr& from, const TTypePtr& to,
    TLocation loc)
{
    // Only i32 and i64 are SQL integer types.
    const int bits = MaybeIntegerType(UnwrapNamedValueType(to)).Cast()->BitWidth();
    if (bits != 32 && bits != 64) {
        throw NQumir::TError("decimal cast to a " + std::to_string(bits) +
            "-bit integer is not implemented; only INTEGER and BIGINT exist");
    }
    const std::string prefix = IsDecimal64(from)
        ? "qdb_decimal64_to_"
        : "qdb_decimal_to_";
    return Call(prefix + (bits == 32 ? "i32" : "i64"),
        {operand, Int64(types, ScaleOf(from), loc)}, loc);
}

struct TCastRule {
    EKind From;
    EKind To;
    // Builds the conversion of a plain `operand` of type `from` (kind From) to the cast
    // target `to` (kind To).
    TExprPtr (*Build)(NQumir::NAst::TTypeFactory& types, const TExprPtr& operand,
        const TTypePtr& from, const TTypePtr& to, TLocation loc);
};

// One row per conversion Qumir does not perform itself and a `cast` operator of
// qumirdb.oz cannot: integer -> VARCHAR and DATE -> VARCHAR need the kernel's arena,
// which a one-argument operator cannot receive, and a DECIMAL conversion needs the scale
// of the types. VARCHAR -> DATE is an operator (qdb_sql_date), the row only survives the
// planner's erasure of DATE to i32, as the TIMESTAMP rows survive that of TIMESTAMP to i64.
// Boolean -> number is a row because Qumir forbids a `cast` operator between its own types.
// A cast a plain operator can express (boolean -> VARCHAR) belongs in qumirdb.oz instead;
// ExpandNullable spells the target of a cast to VARCHAR as StringView so that such an
// operator is a candidate.
// The rows with a DECIMAL side are applied by ExpandDecimal, the others by
// ExpandNullable (see cast_rules.h).
const TCastRule CastRules[] = {
    {EKind::Bool, EKind::Integer, BoolToNumber},
    {EKind::Bool, EKind::Float, BoolToNumber},
    {EKind::Integer, EKind::String, IntegerToString},
    {EKind::Date, EKind::String, DateToString},
    {EKind::String, EKind::Date, StringToDate},
    {EKind::Date, EKind::Timestamp, DateToTimestamp},
    {EKind::Timestamp, EKind::Date, TimestampToDate},
    {EKind::Timestamp, EKind::String, TimestampToString},
    {EKind::String, EKind::Timestamp, StringToTimestamp},
    {EKind::Interval, EKind::String, IntervalToString},
    {EKind::Integer, EKind::Decimal, IntegerToDecimal},
    {EKind::Float, EKind::Decimal, FloatToDecimal},
    {EKind::Decimal, EKind::Decimal, DecimalToDecimal},
    {EKind::Decimal, EKind::Float, DecimalToFloat},
    {EKind::Decimal, EKind::Integer, DecimalToInteger},
    {EKind::Float, EKind::Integer, FloatToInteger},
};

bool HasDecimalSide(EKind from, EKind to) {
    return from == EKind::Decimal || to == EKind::Decimal;
}

const TCastRule* FindCastRule(EKind from, EKind to) {
    for (const auto& rule : CastRules) {
        if (rule.From == from && rule.To == to) {
            return &rule;
        }
    }
    return nullptr;
}

// A cast to VARCHAR that neither a row nor a `cast` operator of qumirdb.oz converts
// (DOUBLE, DECIMAL; issue #393) is rejected here with the SQL type names: Qumir would
// report the unresolved cast only when the kernel is compiled.
bool IsUnsupportedToString(EKind from, EKind to) {
    return to == EKind::String && (from == EKind::Float || from == EKind::Decimal);
}

// PostgreSQL has no cast of a DATE to a number. The reverse is left alone: the regression
// fixtures hold day counts in JSON, which cannot say DATE, and cast them to DATE. A
// TIMESTAMP or an INTERVAL converts by the rows above only: its unit is not a number's,
// so timestamp_s/ms/us and epoch_s/ms/us name it.
bool IsUnsupportedTemporalCast(EKind from, EKind to) {
    if (from == EKind::Date && (to == EKind::Integer || to == EKind::Float || to == EKind::Decimal)) {
        return true;
    }
    const bool micros = from == EKind::Timestamp || from == EKind::Interval
        || to == EKind::Timestamp || to == EKind::Interval;
    return micros && from != to && !FindCastRule(from, to);
}

} // namespace

TExprPtr ApplyCastRule(
    NQumir::NAst::TTypeFactory& types,
    const TTypePtr& from,
    const TTypePtr& to,
    const TExprPtr& operand,
    TLocation loc)
{
    const EKind fromKind = KindOf(from);
    const EKind toKind = KindOf(to);
    if (!HasDecimalSide(fromKind, toKind)) {
        if (const TCastRule* rule = FindCastRule(fromKind, toKind)) {
            return rule->Build(types, operand, from, to, loc);
        }
    }
    if (IsUnsupportedToString(fromKind, toKind)) {
        throw NQumir::TError(loc,
            "CAST from " + SqlTypeName(from) + " to VARCHAR is not implemented");
    }
    if (IsUnsupportedTemporalCast(fromKind, toKind)) {
        throw NQumir::TError(loc,
            "cannot cast type " + SqlTypeName(from) + " to " + SqlTypeName(to));
    }
    return nullptr;
}

TExprPtr ApplyDecimalCastRule(
    NQumir::NAst::TTypeFactory& types,
    const TTypePtr& from,
    const TTypePtr& to,
    const TExprPtr& operand,
    TLocation loc)
{
    const EKind fromKind = KindOf(from);
    const EKind toKind = KindOf(to);
    if (!HasDecimalSide(fromKind, toKind)) {
        return nullptr;
    }
    if (const TCastRule* rule = FindCastRule(fromKind, toKind)) {
        return rule->Build(types, operand, from, to, loc);
    }
    return nullptr;
}

bool HasCastRule(const TTypePtr& from, const TTypePtr& to) {
    const EKind fromKind = KindOf(from);
    const EKind toKind = KindOf(to);
    return (!HasDecimalSide(fromKind, toKind) && FindCastRule(fromKind, toKind))
        || IsUnsupportedToString(fromKind, toKind) || IsUnsupportedTemporalCast(fromKind, toKind);
}

} // namespace NKernel
} // namespace NQdb
