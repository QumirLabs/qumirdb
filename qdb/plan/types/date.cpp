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

// A folded constant: an integer, or an INTERVAL in microseconds.
struct TConstant {
    int64_t Value = 0;
    bool Interval = false;
};

bool FitsInteger(int64_t value, const NQumir::NAst::TIntegerType& type) {
    const int width = type.BitWidth();
    if (width >= 64) {
        return type.IsSigned() || value >= 0;
    }
    return type.IsSigned() ? (value >> (width - 1)) == 0 || (value >> (width - 1)) == -1
        : value >= 0 && (value >> width) == 0;
}

// An INTERVAL overflow raises; an integer one is no constant, and the kernel computes it.
std::optional<TConstant> Checked(const NQumir::NAst::TExprPtr& expr, bool overflow, TConstant result) {
    if (overflow && result.Interval) {
        throw NQumir::TError(expr->Location, "interval out of range");
    }
    return overflow ? std::nullopt : std::optional<TConstant>(result);
}

// The value of a constant expression (IntervalConstantDays), else nullopt.
std::optional<TConstant> FoldConstant(const NQumir::NAst::TExprPtr& expr) {
    if (auto number = NQumir::NAst::TMaybeNode<NQumir::NAst::TNumberExpr>(expr)) {
        const auto& type = number.Cast()->Type;
        auto integer = NQumir::NAst::TMaybeType<NQumir::NAst::TIntegerType>(type);
        if (!IsIntervalType(type) && (!integer || !integer.Cast()->IsSigned())) {
            return std::nullopt;
        }
        return TConstant{number.Cast()->IntValue, IsIntervalType(type)};
    }
    if (auto cast = NQumir::NAst::TMaybeNode<NQumir::NAst::TCastExpr>(expr)) {
        auto target = NQumir::NAst::TMaybeType<NQumir::NAst::TIntegerType>(cast.Cast()->Type);
        const auto operand = target ? FoldConstant(cast.Cast()->Operand) : std::nullopt;
        if (!operand || operand->Interval || !FitsInteger(operand->Value, *target.Cast())) {
            return std::nullopt;
        }
        return operand;
    }
    if (auto unary = NQumir::NAst::TMaybeNode<NQumir::NAst::TUnaryExpr>(expr)) {
        auto operand = unary.Cast()->Operator == "-" ? FoldConstant(unary.Cast()->Operand) : std::nullopt;
        if (!operand) {
            return std::nullopt;
        }
        return Checked(expr, __builtin_sub_overflow(int64_t{0}, operand->Value, &operand->Value), *operand);
    }
    auto binary = NQumir::NAst::TMaybeNode<NQumir::NAst::TBinaryExpr>(expr);
    if (!binary) {
        return std::nullopt;
    }
    const auto op = binary.Cast()->Operator;
    const auto left = FoldConstant(binary.Cast()->Left());
    const auto right = FoldConstant(binary.Cast()->Right());
    if (!left || !right) {
        return std::nullopt;
    }
    TConstant result{.Interval = left->Interval || right->Interval};
    bool overflow = false;
    if ((op == "+" || op == "-") && left->Interval == right->Interval) {
        overflow = op == "+" ? __builtin_add_overflow(left->Value, right->Value, &result.Value)
            : __builtin_sub_overflow(left->Value, right->Value, &result.Value);
    } else if (op == "*" && !(left->Interval && right->Interval)) {
        overflow = __builtin_mul_overflow(left->Value, right->Value, &result.Value);
    } else {
        return std::nullopt;
    }
    return Checked(expr, overflow, result);
}

} // namespace

std::optional<int32_t> IntervalConstantDays(const NQumir::NAst::TExprPtr& expr) {
    const auto constant = FoldConstant(expr);
    if (!constant || !constant->Interval) {
        return std::nullopt;
    }
    const int64_t micros = constant->Value;
    if (micros % MicrosPerDay != 0 || micros / MicrosPerDay < std::numeric_limits<int32_t>::min()
        || micros / MicrosPerDay > std::numeric_limits<int32_t>::max())
    {
        return std::nullopt;
    }
    return static_cast<int32_t>(micros / MicrosPerDay);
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
