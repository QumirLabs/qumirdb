#include <qdb/plan/types/date.h>

#include <qdb/modules/qumirdb_runtime.h>

#include <qumir/error.h>

#include <algorithm>
#include <cctype>
#include <limits>

namespace NQdb {

NQumir::NAst::TExprPtr MakeDateLiteral(NQumir::NAst::TTypeFactory& types, NQumir::TLocation loc, int32_t days) {
    auto literal = NQumir::MakeIntrusive<NQumir::NAst::TNumberExpr>(loc, static_cast<int64_t>(days), types);
    literal->Type = MakeDateType(types);
    return literal;
}

std::expected<NQumir::NAst::TExprPtr, std::string> ParseDateLiteral(
    NQumir::NAst::TTypeFactory& types, NQumir::TLocation loc, std::string_view text)
{
    int32_t days = 0;
    const qdb_string_view view{reinterpret_cast<const uint8_t*>(text.data()), static_cast<int64_t>(text.size())};
    if (!qdb_try_parse_date(view, &days)) {
        return std::unexpected("invalid input syntax for type date: \"" + std::string(text) + "\"");
    }
    return MakeDateLiteral(types, loc, days);
}

NQumir::NAst::TExprPtr MakeTimestampLiteral(NQumir::NAst::TTypeFactory& types, NQumir::TLocation loc, int64_t micros) {
    auto literal = NQumir::MakeIntrusive<NQumir::NAst::TNumberExpr>(loc, micros, types);
    literal->Type = MakeTimestampType(types);
    return literal;
}

NQumir::NAst::TExprPtr MakeIntervalLiteral(NQumir::NAst::TTypeFactory& types, NQumir::TLocation loc, int64_t micros) {
    auto literal = NQumir::MakeIntrusive<NQumir::NAst::TNumberExpr>(loc, micros, types);
    literal->Type = MakeIntervalType(types);
    return literal;
}

namespace {

// The value of an integer literal, else nullopt.
std::optional<int64_t> IntegerLiteralValue(const NQumir::NAst::TExprPtr& expr) {
    auto number = NQumir::NAst::TMaybeNode<NQumir::NAst::TNumberExpr>(expr);
    if (!number || !NQumir::NAst::TMaybeType<NQumir::NAst::TIntegerType>(number.Cast()->Type)) {
        return std::nullopt;
    }
    return number.Cast()->IntValue;
}

// The microseconds of a constant INTERVAL expression (IntervalConstantDays), else nullopt.
std::optional<int64_t> IntervalConstantMicros(const NQumir::NAst::TExprPtr& expr) {
    if (auto number = NQumir::NAst::TMaybeNode<NQumir::NAst::TNumberExpr>(expr)) {
        if (!IsIntervalType(number.Cast()->Type)) {
            return std::nullopt;
        }
        return number.Cast()->IntValue;
    }
    auto binary = NQumir::NAst::TMaybeNode<NQumir::NAst::TBinaryExpr>(expr);
    if (!binary) {
        return std::nullopt;
    }
    const auto op = binary.Cast()->Operator;
    const auto left = IntervalConstantMicros(binary.Cast()->Left());
    const auto right = IntervalConstantMicros(binary.Cast()->Right());
    int64_t result = 0;
    bool overflow = false;
    if (left && right && (op == "+" || op == "-")) {
        overflow = op == "+" ? __builtin_add_overflow(*left, *right, &result)
            : __builtin_sub_overflow(*left, *right, &result);
    } else if (op == "*" && (left || right)) {
        const auto factor = left ? IntegerLiteralValue(binary.Cast()->Right()) : IntegerLiteralValue(binary.Cast()->Left());
        if (!factor) {
            return std::nullopt;
        }
        overflow = __builtin_mul_overflow(left ? *left : *right, *factor, &result);
    } else {
        return std::nullopt;
    }
    if (overflow) {
        throw NQumir::TError(expr->Location, "interval out of range");
    }
    return result;
}

} // namespace

std::optional<int32_t> IntervalConstantDays(const NQumir::NAst::TExprPtr& expr) {
    const auto micros = IntervalConstantMicros(expr);
    if (!micros || *micros % MicrosPerDay != 0 || *micros / MicrosPerDay < std::numeric_limits<int32_t>::min()
        || *micros / MicrosPerDay > std::numeric_limits<int32_t>::max())
    {
        return std::nullopt;
    }
    return static_cast<int32_t>(*micros / MicrosPerDay);
}

std::expected<NQumir::NAst::TExprPtr, std::string> ParseTimestampLiteral(
    NQumir::NAst::TTypeFactory& types, NQumir::TLocation loc, std::string_view text)
{
    int64_t micros = 0;
    const qdb_string_view view{reinterpret_cast<const uint8_t*>(text.data()), static_cast<int64_t>(text.size())};
    if (const int32_t status = qdb_try_parse_timestamp(view, &micros); status != 0) {
        return std::unexpected(TimestampInputError(status, text));
    }
    return MakeTimestampLiteral(types, loc, micros);
}

std::expected<NQumir::NAst::TExprPtr, std::string> ParseBoolLiteral(
    NQumir::NAst::TTypeFactory& types, NQumir::TLocation loc, std::string_view text)
{
    // Spaces around the word and its case do not matter, and a word may be cut to a
    // prefix that is still unique: "t", "ye" and "of" are words, "o" is not.
    auto value = text;
    while (!value.empty() && std::isspace(static_cast<unsigned char>(value.front()))) {
        value.remove_prefix(1);
    }
    while (!value.empty() && std::isspace(static_cast<unsigned char>(value.back()))) {
        value.remove_suffix(1);
    }
    auto prefixOf = [&](std::string_view word, size_t shortest) {
        return value.size() >= shortest && value.size() <= word.size()
            && std::ranges::equal(value, word.substr(0, value.size()), [](char a, char b) {
                return std::tolower(static_cast<unsigned char>(a)) == b;
            });
    };
    if (prefixOf("true", 1) || prefixOf("yes", 1) || prefixOf("on", 2) || value == "1") {
        return NQumir::MakeIntrusive<NQumir::NAst::TNumberExpr>(loc, true, types);
    }
    if (prefixOf("false", 1) || prefixOf("no", 1) || prefixOf("off", 2) || value == "0") {
        return NQumir::MakeIntrusive<NQumir::NAst::TNumberExpr>(loc, false, types);
    }
    return std::unexpected("invalid input syntax for type boolean: \"" + std::string(text) + "\"");
}

const NQumir::NAst::TStringLiteralExpr* QuotedLiteral(const NQumir::NAst::TExprPtr& expr) {
    auto cast = NQumir::NAst::TMaybeNode<NQumir::NAst::TCastExpr>(expr);
    if (!cast) {
        return nullptr;
    }
    auto target = NQumir::NAst::TMaybeType<NQumir::NAst::TNamedType>(cast.Cast()->Type);
    auto literal = NQumir::NAst::TMaybeNode<NQumir::NAst::TStringLiteralExpr>(cast.Cast()->Operand);
    return target && target.Cast()->Name == "StringView" && literal ? literal.Cast() : nullptr;
}

} // namespace NQdb
