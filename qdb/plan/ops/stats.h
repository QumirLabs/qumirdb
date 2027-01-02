#pragma once

#include <bit>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <type_traits>
#include <vector>
#include <algorithm>

namespace NQdb {

// A relation that rows were read from: a table, the output of a CTE, or for a UNION ALL
// the relations of its branches together. One object per read: the columns of one row
// have it in common.
struct TRelationRead {
    uint64_t RowCount = 0;
    // The table or the CTE, of which every read has the same rows. Empty for a UNION ALL.
    std::string Name;
};

// A column of a relation that holds every value of a column read from it.
struct TColumnOrigin {
    std::shared_ptr<const TRelationRead> Relation;
    std::string Column;
    // Its set and its distinct values in the relation.
    std::optional<uint64_t> Domain;
    std::optional<uint64_t> Distinct;
};
using TColumnOriginPtr = std::shared_ptr<const TColumnOrigin>;

// Per-column statistics for the whole file (not per-row-group). Scalar values
// (Min/Max/Histogram) are stored as raw 8-byte patterns and read back with the
// column's own type via GetMinValue<T>() etc.; only 8-byte T is valid.
struct TStats {
    uint64_t RowCount = 0;
    // Planner cost in abstract work units. It is not wall-clock time; the
    // optimizer uses it to compare alternative plans with the same statistics.
    double Cost = 0.0;

    // A column takes its values from a set: those of a column of a table. A
    // condition on the column itself, an equality of join keys and a union
    // change the set. Everything else selects rows, which hold fewer of its
    // values: a condition on another column, a join, a grouping, a LIMIT.
    struct TColumnStats {
        // MinValue, MaxValue, Domain and Histogram describe the set.
        std::optional<uint64_t> MinValue;
        std::optional<uint64_t> MaxValue;
        std::optional<uint64_t> NullCount;
        // The number of values in the set: what a join and a filter divide by.
        std::optional<uint64_t> Domain;
        // Whether the table's values were counted, not estimated (e.g. by HyperLogLog).
        // It stays set when the set is cut, an estimate by then.
        bool DomainIsExact = false;
        // The distinct values in the rows, at most Domain: the groups of a key
        // are counted from it. A filter lowers it only for the columns whose
        // values it bounds, so it can exceed RowCount. EstimateStats sets it
        // wherever Domain is known; a table has none.
        std::optional<uint64_t> Distinct;
        // The columns the set was read from, the first with its Distinct wherever
        // Domain is known. Keys that a join equates have the origins of both.
        std::vector<TColumnOriginPtr> Origins;
        // Equi-depth histogram: bucket boundaries (quantiles). With N+1 entries there
        // are N buckets, each holding ~RowCount/N rows, so entry i is the value at
        // the i/N quantile (entry 0 = min, last = max). Used to estimate range-
        // predicate selectivity. Empty when unavailable (e.g. string columns).
        std::vector<uint64_t> Histogram;

        template<typename T>
        std::optional<T> GetMinValue() const {
            if (!MinValue) {
                return std::nullopt;
            }
            return std::bit_cast<T>(*MinValue);
        }

        template<typename T>
        std::optional<T> GetMaxValue() const {
            if (!MaxValue) {
                return std::nullopt;
            }
            return std::bit_cast<T>(*MaxValue);
        }

        template<typename T>
        std::optional<T> GetHistogramValue(size_t idx) const {
            if (idx >= Histogram.size()) {
                return std::nullopt;
            }
            return std::bit_cast<T>(Histogram[idx]);
        }

        // Fraction of rows with value <= c, or < c when strict. The two differ
        // only for a heavy value, which repeats as a boundary. NaN compares
        // with nothing, so it has no fraction.
        template<typename T>
        std::optional<double> FractionBelow(T c, bool strict = false) const {
            if (Histogram.empty()) {
                return std::nullopt;
            }
            if constexpr (std::is_floating_point_v<T>) {
                if (std::isnan(c)) {
                    return std::nullopt;
                }
            }
            auto val = [&](uint64_t v) {
                return std::bit_cast<T>(v);
            };

            auto it = strict
                ? std::lower_bound(Histogram.begin(), Histogram.end(), c, [&](uint64_t a, T b) {
                    return val(a) < b;
                })
                : std::upper_bound(Histogram.begin(), Histogram.end(), c, [&](T a, uint64_t b) {
                    return a < val(b);
                });

            if (it == Histogram.begin()) {
                return 0.0; // c is below the first boundary
            }
            if (it == Histogram.end()) {
                return 1.0; // c is at or above the last boundary
            }

            size_t belowCount = std::distance(Histogram.begin(), it); // # < c
            size_t bucketIdx = belowCount - 1; // bucket containing c
            T lo = val(Histogram[bucketIdx]);
            T hi = val(Histogram[bucketIdx + 1]);
            double frac = 0.0;
            if (hi != lo) {
                if constexpr (std::is_floating_point_v<T>) {
                    // An infinite width does not tell where c lies.
                    const double width = hi - lo;
                    frac = std::isinf(width)
                        ? 0.5
                        : (c - lo) / width;
                } else {
                    // Unsigned: the difference of two int64 values can overflow,
                    // and doubles beyond 2^53 lose it.
                    const auto from = static_cast<uint64_t>(lo);
                    frac = static_cast<double>(static_cast<uint64_t>(c) - from)
                        / static_cast<double>(static_cast<uint64_t>(hi) - from);
                }
            }
            return (bucketIdx + frac) / (double)(Histogram.size() - 1);
        }
    };

    using TColumnStatsPtr = std::shared_ptr<TColumnStats>;
    std::map<std::string, TColumnStatsPtr> ColumnStats;
};

using TStatsPtr = std::shared_ptr<TStats>;

}
