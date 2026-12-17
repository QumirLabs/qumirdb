#pragma once

#include <qdb/plan/types/decimal.h>

#include <algorithm>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>

namespace NQdb {

// A closed range of the unscaled values of a DECIMAL at its scale. It is not part of the
// type: the planner proves it from Parquet min/max statistics and interval arithmetic, and
// ExpandDecimal computes in i64 where it has at most MaxDecimal64Precision digits.
// An operation whose bounds leave i128 gives nullopt: the type alone bounds its value.
struct TDecimalRange {
    __int128 Lo = 0;
    __int128 Hi = 0;

    bool operator==(const TDecimalRange&) const = default;
};

// The range of the unscaled values of a DECIMAL column by name (DecimalInputRanges in
// plan/passes/decimal_ranges.h); nullopt: only the column's type bounds it.
using TDecimalColumnRanges = std::function<std::optional<TDecimalRange>(const std::string&)>;

// 10^digits for digits in [0, 38].
inline __int128 DecimalPow10(int32_t digits) {
    __int128 value = 1;
    for (int32_t i = 0; i < digits; ++i) {
        value *= 10;
    }
    return value;
}

inline TDecimalRange DecimalTypeRange(TDecimalSpec spec) {
    const __int128 max = DecimalPow10(spec.Precision) - 1;
    return {.Lo = -max, .Hi = max};
}

// The digits of the largest magnitude in the range, at least one.
inline int32_t DecimalRangeDigits(TDecimalRange range) {
    auto magnitude = [](__int128 value) {
        return value < 0
            ? -static_cast<unsigned __int128>(value)
            : static_cast<unsigned __int128>(value);
    };
    unsigned __int128 largest = std::max(magnitude(range.Lo), magnitude(range.Hi));
    int32_t digits = 1;
    while (largest >= 10) {
        largest /= 10;
        ++digits;
    }
    return digits;
}

inline TDecimalRange DecimalRangeHull(TDecimalRange a, TDecimalRange b) {
    return {.Lo = std::min(a.Lo, b.Lo), .Hi = std::max(a.Hi, b.Hi)};
}

inline std::optional<TDecimalRange> AddDecimalRanges(TDecimalRange a, TDecimalRange b) {
    TDecimalRange sum;
    if (__builtin_add_overflow(a.Lo, b.Lo, &sum.Lo) || __builtin_add_overflow(a.Hi, b.Hi, &sum.Hi)) {
        return std::nullopt;
    }
    return sum;
}

inline std::optional<TDecimalRange> NegateDecimalRange(TDecimalRange a) {
    TDecimalRange negated;
    if (__builtin_sub_overflow(__int128{0}, a.Hi, &negated.Lo)
        || __builtin_sub_overflow(__int128{0}, a.Lo, &negated.Hi))
    {
        return std::nullopt;
    }
    return negated;
}

inline std::optional<TDecimalRange> SubDecimalRanges(TDecimalRange a, TDecimalRange b) {
    auto negated = NegateDecimalRange(b);
    return negated ? AddDecimalRanges(a, *negated) : std::nullopt;
}

inline std::optional<TDecimalRange> MulDecimalRanges(TDecimalRange a, TDecimalRange b) {
    __int128 products[4];
    const __int128 left[4] = {a.Lo, a.Lo, a.Hi, a.Hi};
    const __int128 right[4] = {b.Lo, b.Hi, b.Lo, b.Hi};
    for (int i = 0; i < 4; ++i) {
        if (__builtin_mul_overflow(left[i], right[i], &products[i])) {
            return std::nullopt;
        }
    }
    return TDecimalRange{
        .Lo = *std::min_element(products, products + 4),
        .Hi = *std::max_element(products, products + 4),
    };
}

// The range at a scale `delta` digits larger.
inline std::optional<TDecimalRange> ScaleDecimalRange(TDecimalRange a, int32_t delta) {
    if (delta < 0 || delta > MaxDecimalPrecision) {
        return std::nullopt;
    }
    const __int128 factor = DecimalPow10(delta);
    return MulDecimalRanges(a, {.Lo = factor, .Hi = factor});
}

} // namespace NQdb
