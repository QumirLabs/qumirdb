#include "estimate_stats.h"
#include "const_eval.h"
#include "flatten_conjuncts.h"
#include "flatten_disjuncts.h"
#include "unbound_vars.h"

#include <qdb/io/table.h>
#include <qdb/kernel/column_value.h>
#include <qdb/plan/ops/source.h>
#include <qdb/plan/ops/one_row.h>
#include <qdb/plan/ops/cte_consumer.h>
#include <qdb/plan/ops/cte_ref.h>
#include <qdb/plan/ops/aggregate.h>
#include <qdb/plan/ops/filter.h>
#include <qdb/plan/ops/hop.h>
#include <qdb/plan/ops/project.h>
#include <qdb/plan/ops/join.h>
#include <qdb/plan/ops/late_materialize.h>
#include <qdb/plan/ops/limit.h>
#include <qdb/plan/ops/sort.h>
#include <qdb/plan/ops/union.h>
#include <qdb/plan/ops/window.h>
#include <qdb/plan/types/date.h>
#include <qdb/plan/types/nullable.h>

#include <algorithm>
#include <cmath>
#include <limits>
#include <set>
#include <span>
#include <stdexcept>
#include <unordered_set>

namespace NQdb {

using namespace NQumir::NAst;
using namespace NQumir::NAst::NLiterals;

double EstimateTypeWidth(const TTypePtr& type) {
    auto inner = UnwrapNamedValueType(UnwrapNullableType(type));
    if (const auto width = NKernel::FixedValueWidth(type)) {
        return static_cast<double>(width);
    }
    if (TMaybeType<TStringType>(inner)) {
        return 16.0;
    }
    if (auto structure = TMaybeType<TStructType>(inner)) {
        double total = 0.0;
        for (const auto& [_, fieldType] : structure.Cast()->Fields) {
            total += EstimateTypeWidth(fieldType);
        }
        return total;
    }
    return 8.0;
}

namespace {

constexpr double JoinOutputBatchRows = 1024.0;
constexpr double JoinOutputBatchPenalty = 4096.0;

} // namespace

double EstimateJoinCost(
    double leftCost,
    double rightCost,
    double leftRows,
    double rightRows,
    double outputRows,
    double outputRowWidth,
    double keyWidth)
{
    const double safeLeftRows = std::max(leftRows, 0.0);
    const double safeRightRows = std::max(rightRows, 0.0);
    const double safeOutputRows = std::max(outputRows, 0.0);
    const double safeOutputWidth = std::max(outputRowWidth, 1.0);
    const double safeKeyWidth = std::max(keyWidth, 0.0);
    const double batches = std::ceil(safeOutputRows / JoinOutputBatchRows);

    return std::max(leftCost, 0.0)
        + std::max(rightCost, 0.0)
        + (safeLeftRows + safeRightRows) * safeKeyWidth
        + safeOutputRows * safeOutputWidth
        + batches * JoinOutputBatchPenalty;
}

double JoinCostPerLeftRow(double share, double outputRowWidth, double keyWidth) {
    return std::max(keyWidth, 0.0)
        + std::max(share, 0.0) * (std::max(outputRowWidth, 1.0) + JoinOutputBatchPenalty / JoinOutputBatchRows);
}

namespace {

TTypePtr ColumnTypeOf(const TOperatorPtr& op, const std::string& name) {
    if (!op) {
        return nullptr;
    }
    auto structure = op->OutputColumns();
    if (!structure) {
        return nullptr;
    }
    for (const auto& [fieldName, fieldType] : structure->Fields) {
        if (fieldName == name) {
            return fieldType;
        }
    }
    return nullptr;
}

} // namespace

double ColumnWidth(const TOperatorPtr& op, const std::string& name) {
    auto type = ColumnTypeOf(op, name);
    return type
        ? EstimateTypeWidth(type)
        : 8.0;
}

double JoinKeyWidth(const TOperatorPtr& left, const TOperatorPtr& right,
    const std::vector<TJoinKey>& keys)
{
    double total = 0.0;
    for (const auto& key : keys) {
        total += std::max(
            ColumnWidth(left, key.Left),
            ColumnWidth(right, key.Right));
    }
    return total;
}

namespace {

double OutputRowWidth(const TOperatorPtr& op) {
    return op ? EstimateTypeWidth(op->OutputColumns()) : 1.0;
}

constexpr double LikeSelectivity = 0.05;

// One end of a range on a column.
struct TRangeEnd {
    double Value = 0.0;
    bool Inclusive = false; // `<=` or `>=`
    double Below = 0.0; // fraction of rows below the end
};

struct TRangeBound {
    std::string Column;
    bool Upper = false; // `col < c` or `col <= c`
    TRangeEnd End;
};

// The tightest ends of a range on a column.
struct TColumnRange {
    std::optional<TRangeEnd> Lower;
    std::optional<TRangeEnd> Upper;

    bool Holds(double value) const {
        return (!Lower || value > Lower->Value || (value == Lower->Value && Lower->Inclusive))
            && (!Upper || value < Upper->Value || (value == Upper->Value && Upper->Inclusive));
    }
};

// The values a predicate allows a column: at most Count, from First to Last.
struct TAllowedValues {
    double Count = std::numeric_limits<double>::infinity();
    double First = -std::numeric_limits<double>::infinity();
    double Last = std::numeric_limits<double>::infinity();

    void Intersect(const TAllowedValues& other) {
        Count = std::min(Count, other.Count);
        First = std::max(First, other.First);
        Last = std::min(Last, other.Last);
    }
};

// The constants a predicate allows a column, each keeping 1/ndv of its
// non-NULL rows.
struct TValueSet {
    std::string Column;
    double Ndv = 1.0;
    // The fraction of the rows where the column is not NULL.
    double NonNull = 1.0;
    std::set<double> Numbers;
    std::set<std::string> Strings;
    // A NULL among the constants, which no value equals.
    bool HasNull = false;

    double Size() const {
        return static_cast<double>(Numbers.size() + Strings.size());
    }

    TAllowedValues Allowed() const {
        TAllowedValues allowed{.Count = Size()};
        if (Strings.empty() && !Numbers.empty()) {
            allowed.First = *Numbers.begin();
            allowed.Last = *Numbers.rbegin();
        }
        return allowed;
    }

    double Selectivity() const {
        return std::min(1.0, Size() / Ndv) * NonNull;
    }

    void Unite(TValueSet other) {
        Numbers.merge(other.Numbers);
        Strings.merge(other.Strings);
    }

    void Intersect(const TValueSet& other) {
        std::erase_if(Numbers, [&](double value) { return !other.Numbers.contains(value); });
        std::erase_if(Strings, [&](const std::string& value) { return !other.Strings.contains(value); });
    }

    // Takes out the values `x <> c` or `x NOT IN (...)` rule out; with a NULL
    // among them the predicate is never TRUE.
    void Subtract(const TValueSet& other) {
        if (other.HasNull) {
            Numbers.clear();
            Strings.clear();
            return;
        }
        std::erase_if(Numbers, [&](double value) { return other.Numbers.contains(value); });
        std::erase_if(Strings, [&](const std::string& value) { return other.Strings.contains(value); });
    }
};

// Whether expr can be NULL, which makes a predicate over it UNKNOWN rather than
// FALSE. Only what is known to be NULL-free counts as such.
bool MayBeNull(const TExprPtr& expr, const TStructType& input) {
    if (TMaybeNode<TNumberExpr>(expr) || TMaybeNode<TStringLiteralExpr>(expr)) {
        return false;
    }
    if (auto ident = TMaybeNode<TIdentExpr>(expr)) {
        const auto& name = ident.Cast()->Name;
        for (const auto& [column, type] : input.Fields) {
            if (column == name) {
                return IsNullableType(type);
            }
        }
        return true;
    }
    std::span<const TExprPtr> operands;
    if (auto maybeCall = TMaybeNode<TCallExpr>(expr)) {
        auto call = maybeCall.Cast();
        auto callee = TMaybeNode<TIdentExpr>(call->Callee());
        if (!callee) {
            return true;
        }
        const auto& name = callee.Cast()->Name;
        if (name == "qdb_is_null") {
            return false;
        }
        // These return NULL only for a NULL argument.
        if (name != "qdb_in_list" && name != "qdb_string_view_sql_like") {
            return true;
        }
        operands = call->Args();
    } else if (TMaybeNode<TCastExpr>(expr) || TMaybeNode<TUnaryExpr>(expr) || TMaybeNode<TBinaryExpr>(expr)) {
        operands = expr->Children();
    } else {
        return true;
    }
    return std::ranges::any_of(operands, [&](const TExprPtr& operand) {
        return MayBeNull(operand, input);
    });
}

// The range of a numeric column's values, as doubles.
struct TValueRange {
    double Min = 0.0;
    double Max = 0.0;
    bool Integer = false;
    bool Signed = false;

    // A value as the column's statistics store it, and back.
    uint64_t Bits(double value) const {
        if (!Integer) {
            return std::bit_cast<uint64_t>(value);
        }
        return Signed
            ? std::bit_cast<uint64_t>(static_cast<int64_t>(value))
            : static_cast<uint64_t>(value);
    }

    double Value(uint64_t bits) const {
        if (!Integer) {
            return std::bit_cast<double>(bits);
        }
        return Signed
            ? static_cast<double>(std::bit_cast<int64_t>(bits))
            : static_cast<double>(bits);
    }
};

std::optional<TValueRange> ValueRange(const TStats::TColumnStats& stats, const TTypePtr& columnType) {
    // A named type such as DECIMAL is not compared by its raw value.
    const auto& type = UnwrapNullableType(columnType);
    const auto integer = MaybeIntegerType(type);
    if (!stats.MinValue || !stats.MaxValue || (!integer && !TMaybeType<TFloatType>(type))) {
        return std::nullopt;
    }
    TValueRange range{.Integer = static_cast<bool>(integer), .Signed = integer && integer.Cast()->IsSigned()};
    range.Min = range.Value(*stats.MinValue);
    range.Max = range.Value(*stats.MaxValue);
    // A double holds every integer exactly only up to 2^53.
    const double limit = range.Integer
        ? 0x1p53
        : std::numeric_limits<double>::max();
    const bool known = range.Min <= range.Max && std::abs(range.Min) <= limit && std::abs(range.Max) <= limit;
    return known
        ? std::optional(range)
        : std::nullopt;
}

// The fractions of a column's rows and of the values of its set that lie in a range.
struct TRangeShare {
    double Rows = 1.0;
    double Values = 1.0;
};

// The part of a column from `lo` to `hi`. Only a histogram tells how the rows
// spread over the column's range. A bucket with equal ends holds one value, and the
// others share the rest of the set, as far as a column of integers has room for them.
TRangeShare ShareWithin(const TStats::TColumnStats& stats, const TValueRange& range, double lo, double hi) {
    if (range.Integer) {
        lo = std::ceil(lo);
        hi = std::floor(hi);
    }
    if (lo > hi) {
        return {.Rows = 0.0, .Values = 0.0};
    }
    const auto& bounds = stats.Histogram;
    if (bounds.empty()) {
        return {};
    }
    // The rows up to an integer are those below the next one.
    auto within = [&]<class TValue>(TValue lower, TValue upper) {
        return *stats.FractionBelow(upper + TValue{1}, true) - *stats.FractionBelow(lower, true);
    };
    const double rows = !range.Integer
        ? *stats.FractionBelow(hi) - *stats.FractionBelow(lo, true)
        : range.Signed
            ? within(static_cast<int64_t>(lo), static_cast<int64_t>(hi))
            : within(static_cast<uint64_t>(lo), static_cast<uint64_t>(hi));
    if (!stats.Domain) {
        return {.Rows = rows, .Values = rows};
    }
    const double domain = std::max(1.0, static_cast<double>(*stats.Domain));
    // The buckets that hold several values, and how much of them lies inside.
    double wide = std::max(1.0, static_cast<double>(bounds.size()) - 1.0);
    double wideInside = rows * wide;
    double rest = domain;
    double values = 0.0;
    for (auto it = bounds.begin(); it != bounds.end();) {
        const auto next = std::find_if(it, bounds.end(), [&](uint64_t bound) { return bound != *it; });
        const double single = static_cast<double>(next - it) - 1.0;
        if (single > 0.0) {
            wide -= single;
            rest -= 1.0;
            if (const double value = range.Value(*it); lo <= value && value <= hi) {
                wideInside -= single;
                values += 1.0;
            }
        }
        it = next;
    }
    values += std::max(0.0, rest) * std::max(0.0, wideInside) / std::max(1.0, wide);
    if (range.Integer) {
        const double room = hi - lo + 1.0;
        const double roomOutside = range.Max - range.Min + 1.0 - room;
        values = std::min(room, std::max(values, domain - roomOutside));
    }
    const double share = std::min(1.0, values / domain);
    // Every value has a row, so the rows of a unique column lie where its values do.
    const auto& origin = *stats.Origins.front();
    const double perValue = std::max(1.0,
        static_cast<double>(origin.Relation->RowCount) / static_cast<double>(*origin.Distinct));
    const double most = 1.0 - (1.0 - share) / perValue;
    // A histogram does not resolve one value, and the range can hold one.
    return {.Rows = std::max({std::min(rows, most), share / perValue, 1.0 / domain}), .Values = share};
}

// One filter's statistics and schema, with the constant evaluator shared by the query.
class TSelectivityEstimator {
public:
    TSelectivityEstimator(
        const TStats& inputStats,
        const TStructType& operatorType,
        bool overSource,
        TConstEvaluator& evaluator)
        : InputStats_(inputStats)
        , OperatorType_(operatorType)
        , OverSource_(overSource)
        , Evaluator_(evaluator) {}

    double Estimate(const TExprPtr& atom) {
        if (auto maybeUnary = TMaybeNode<TUnaryExpr>(atom)) {
            auto unary = maybeUnary.Cast();
            if (unary->Operator == "!"_op) {
                return EstimateNot(*unary);
            }
        }
        if (auto maybeCall = TMaybeNode<TCallExpr>(atom)) {
            return EstimateCall(atom, *maybeCall.Cast());
        }
        if (auto maybeBinary = TMaybeNode<TBinaryExpr>(atom)) {
            return EstimateBinary(atom, *maybeBinary.Cast());
        }
        return 0.5;
    }

    // The values of a column's set that a predicate allows, as far as its
    // constants bound them. The fraction of the rows it keeps bounds nothing:
    // values differ in their rows.
    TAllowedValues Allowed(const std::string& column, const TExprPtr& predicate) {
        std::vector<TExprPtr> conjuncts;
        FlattenConjuncts(predicate, conjuncts);
        const auto range = RangeOf(column);
        const bool integer = range && range->Integer;
        TAllowedValues allowed;
        if (range) {
            allowed.First = range->Min;
            allowed.Last = range->Max;
        }
        for (const auto& conjunct : conjuncts) {
            std::vector<TExprPtr> disjuncts;
            FlattenDisjuncts(conjunct, disjuncts);
            if (auto set = ValueSet(conjunct)) {
                if (set->Column == column) {
                    allowed.Intersect(set->Allowed());
                }
            } else if (disjuncts.size() > 1) {
                TAllowedValues any{.Count = 0.0, .First = allowed.Last, .Last = allowed.First};
                for (const auto& disjunct : disjuncts) {
                    const auto part = Allowed(column, disjunct);
                    any.Count += part.Count;
                    any.First = std::min(any.First, part.First);
                    any.Last = std::max(any.Last, part.Last);
                }
                allowed.Intersect(any);
            } else if (auto bound = RangeBound(conjunct); bound && bound->Column == column) {
                if (bound->Upper) {
                    allowed.Last = std::min(allowed.Last, integer ? LastInteger(bound->End) : bound->End.Value);
                } else {
                    allowed.First = std::max(allowed.First, integer ? FirstInteger(bound->End) : bound->End.Value);
                }
            }
        }
        const auto& stats = *InputStats_.ColumnStats.at(column);
        if (range && stats.Domain && std::isinf(allowed.Count)) {
            allowed.Count = static_cast<double>(*stats.Domain)
                * ShareWithin(stats, *range, allowed.First, allowed.Last).Values;
        } else if (integer) {
            // Each constant is taken to be a value of the column, so no histogram thins them.
            allowed.Count = std::min(allowed.Count, std::max(0.0, allowed.Last - allowed.First + 1.0));
        }
        return allowed;
    }

    std::optional<TValueRange> RangeOf(const std::string& column) const {
        return ValueRange(*InputStats_.ColumnStats.at(column), ColumnType(column));
    }

private:
    double EstimateNot(const TUnaryExpr& unary) {
        // NOT keeps the rows where the operand is FALSE. If it can also be
        // UNKNOWN, that is not the complement of TRUE, and the statistics
        // do not say how many rows are UNKNOWN.
        if (MayBeNull(unary.Operand, OperatorType_)) {
            return 0.5;
        }
        // NOT IN is the chain of `<>` it stands for: each value keeps
        // 1 - 1/ndv of the rows.
        if (auto values = ValueSet(unary.Operand)) {
            return std::pow(1.0 - 1.0 / values->Ndv, values->Size());
        }
        return 1.0 - Estimate(unary.Operand);
    }

    double EstimateCall(const TExprPtr& atom, const TCallExpr& call) {
        auto maybeCallee = TMaybeNode<TIdentExpr>(call.Callee());
        if (!maybeCallee) {
            return 0.5;
        }
        auto callee = maybeCallee.Cast();
        if (callee->Name == "qdb_string_view_sql_like") {
            return LikeSelectivity;
        }
        // A source's null count and row count describe the same rows.
        if (
            callee->Name == "qdb_is_null" && call.Args().size() == 1 &&
            OverSource_)
        {
            if (auto column = TMaybeNode<TIdentExpr>(call.Args()[0])) {
                auto colIt = InputStats_.ColumnStats.find(column.Cast()->Name);
                if (colIt != InputStats_.ColumnStats.end() && colIt->second->NullCount) {
                    return static_cast<double>(*colIt->second->NullCount)
                        / static_cast<double>(InputStats_.RowCount);
                }
            }
        }
        // A NULL is in no set.
        if (auto values = ValueSet(atom)) {
            return values->Selectivity();
        }
        return 0.5;
    }

    double EstimateBinary(const TExprPtr& atom, const TBinaryExpr& binary) {
        if (binary.Operator == "&&"_op) {
            return EstimateConjunction(atom);
        }
        if (binary.Operator == "||"_op) {
            return EstimateDisjunction(atom);
        }
        if (binary.Operator == "=="_op || binary.Operator == "!="_op) {
            return EstimateEquality(binary);
        }
        if (auto bound = RangeBound(atom)) {
            const double fraction = bound->Upper
                ? bound->End.Below
                : 1.0 - bound->End.Below;
            return fraction * NonNullFraction(bound->Column);
        }
        if (auto fraction = EstimateColumnComparison(binary)) {
            return *fraction;
        }
        return 0.5;
    }

    double EstimateConjunction(const TExprPtr& atom) {
        std::vector<TExprPtr> conjuncts;
        FlattenConjuncts(atom, conjuncts);
        // Bounds on one column form one range, and the sets of values allowed
        // one column intersect. Multiplying them as independent predicates
        // distorts a narrow range a lot, and counts a column constrained
        // twice twice.
        std::map<std::string, TColumnRange> ranges;
        std::map<std::string, TValueSet> sets;
        std::map<std::string, std::vector<std::pair<TExprPtr, TValueSet>>> exclusions;
        double selectivity = 1.0;
        for (const auto& conjunct : conjuncts) {
            if (auto bound = RangeBound(conjunct)) {
                auto& range = ranges[bound->Column];
                const auto& end = bound->End;
                // The tighter end wins; at the same constant the strict one.
                if (bound->Upper) {
                    if (
                        !range.Upper || end.Value < range.Upper->Value ||
                        (end.Value == range.Upper->Value && !end.Inclusive))
                    {
                        range.Upper = end;
                    }
                } else if (
                    !range.Lower || end.Value > range.Lower->Value ||
                    (end.Value == range.Lower->Value && !end.Inclusive))
                {
                    range.Lower = end;
                }
            } else if (auto values = ValueSet(conjunct)) {
                auto [it, inserted] = sets.try_emplace(values->Column, *values);
                if (!inserted) {
                    it->second.Intersect(*values);
                }
            } else if (auto excluded = ExcludedValues(conjunct)) {
                exclusions[excluded->Column].emplace_back(conjunct, std::move(*excluded));
            } else {
                selectivity *= Estimate(conjunct);
            }
        }
        // The values `<>` and `NOT IN` rule out leave a column's set; without
        // a set, each keeps its own share of the rows.
        for (const auto& [column, excluded] : exclusions) {
            auto it = sets.find(column);
            for (const auto& [conjunct, values] : excluded) {
                if (it != sets.end()) {
                    it->second.Subtract(values);
                } else {
                    selectivity *= Estimate(conjunct);
                }
            }
        }
        // A range on a column with a set of values keeps the values inside it.
        for (auto& [column, values] : sets) {
            if (auto it = ranges.find(column); it != ranges.end()) {
                std::erase_if(values.Numbers, [&](double value) { return !it->second.Holds(value); });
                ranges.erase(it);
            }
            selectivity *= values.Selectivity();
        }
        for (const auto& [column, range] : ranges) {
            const double upper = range.Upper
                ? range.Upper->Below
                : 1.0;
            const double lower = range.Lower
                ? range.Lower->Below
                : 0.0;
            double fraction = std::max(upper - lower, 0.0);
            // The histogram cannot resolve a range narrower than a bucket,
            // but a range that can hold a value of the column keeps one
            // distinct value. It never keeps more than either end alone.
            auto ndv = KnownDomain(column);
            if (
                range.Lower && range.Upper && ndv &&
                RangeCanHoldValue(column, *range.Lower, *range.Upper))
            {
                fraction = std::min({
                    std::max(fraction, 1.0 / *ndv),
                    upper,
                    1.0 - lower});
            }
            selectivity *= fraction * NonNullFraction(column);
        }
        return selectivity;
    }

    // OR keeps the rows that any disjunct keeps. The values allowed one
    // column are one set, and an OR on the column is their union; disjuncts
    // on different columns are taken as independent, so the rows that none of
    // them keeps are the product of their complements.
    double EstimateDisjunction(const TExprPtr& atom) {
        std::vector<TExprPtr> disjuncts;
        FlattenDisjuncts(atom, disjuncts);
        std::map<std::string, TValueSet> sets;
        double none = 1.0;
        for (const auto& disjunct : disjuncts) {
            if (auto values = ValueSet(disjunct)) {
                auto [it, inserted] = sets.try_emplace(values->Column, *values);
                if (!inserted) {
                    it->second.Unite(std::move(*values));
                }
            } else {
                none *= 1.0 - Estimate(disjunct);
            }
        }
        for (const auto& [column, values] : sets) {
            none *= 1.0 - values.Selectivity();
        }
        return 1.0 - none;
    }

    // A NULL compares as UNKNOWN, so `=` and `!=` keep only non-NULL rows:
    // their share of the column's values, of its non-NULL rows.
    double EstimateEquality(const TBinaryExpr& binary) {
        const bool negated = binary.Operator == "!="_op;
        auto leftIdent = TMaybeNode<TIdentExpr>(binary.Left());
        auto rightIdent = TMaybeNode<TIdentExpr>(binary.Right());
        if (leftIdent && rightIdent) {
            return EstimateColumnEquality(
                leftIdent.Cast()->Name,
                rightIdent.Cast()->Name,
                negated);
        }
        const std::string* column = nullptr;
        const TExprPtr* value = nullptr;
        if (leftIdent && IsConstExpr(binary.Right())) {
            column = &leftIdent.Cast()->Name;
            value = &binary.Right();
        } else if (rightIdent && IsConstExpr(binary.Left())) {
            column = &rightIdent.Cast()->Name;
            value = &binary.Left();
        }
        if (!column) {
            return 0.5;
        }
        const double selectivity = EstimateConstantEquality(*column, *value);
        return (negated ? 1.0 - selectivity : selectivity) * NonNullFraction(*column);
    }

    double EstimateColumnEquality(
        const std::string& leftName,
        const std::string& rightName,
        bool negated) const
    {
        // NaN != NaN, so a float column keeps the general estimate below.
        auto type = ColumnType(leftName);
        const bool mayBeNaN = type
            && TMaybeType<TFloatType>(UnwrapNamedValueType(UnwrapNullableType(type)));
        if (leftName == rightName && !mayBeNaN) {
            // A column equals itself on every non-NULL row, whatever its
            // NDV; `x != x` holds on no row.
            return negated
                ? 0.0
                : NonNullFraction(leftName);
        }
        double selectivity = 0.5;
        auto leftNdv = KnownDomain(leftName);
        auto rightNdv = KnownDomain(rightName);
        if (leftNdv && rightNdv) {
            selectivity = 1.0 / std::max(*leftNdv, *rightNdv);
        }
        return (negated ? 1.0 - selectivity : selectivity)
            * NonNullFraction(leftName) * NonNullFraction(rightName);
    }

    double EstimateConstantEquality(const std::string& colName, const TExprPtr& value) {
        auto it = InputStats_.ColumnStats.find(colName);
        if (it == InputStats_.ColumnStats.end()) {
            return 0.5;
        }
        auto inRangeResult = InRange(value, colName);
        if (inRangeResult.has_value() && !*inRangeResult) {
            return 0.0;
        }
        auto ndv = KnownDomain(colName);
        return ndv
            ? 1.0 / *ndv
            : 0.5;
    }

    static bool IsConstExpr(const TExprPtr& expr) {
        return FindUnboundVars(expr).empty();
    }

    // The type of a column's values; a nullable column's NULLs have no value.
    TTypePtr ColumnType(const std::string& colName) const {
        for (const auto& [col, type] : OperatorType_.Fields) {
            if (col == colName) {
                return UnwrapNullableType(type);
            }
        }
        return nullptr;
    }

    // The domain a column's non-NULL rows are divided among, when the statistics
    // have one. A domain of 0 divides nothing and counts as unknown: an all-NULL
    // column keeps no rows through its null count instead.
    std::optional<double> KnownDomain(const std::string& colName) const {
        auto it = InputStats_.ColumnStats.find(colName);
        if (it == InputStats_.ColumnStats.end() || !it->second->Domain || *it->second->Domain == 0) {
            return std::nullopt;
        }
        return static_cast<double>(*it->second->Domain);
    }

    // Fraction of the rows where a column is not NULL. A source's null count
    // describes its rows; above other operators the NULLs left are not known,
    // and they are not counted.
    double NonNullFraction(const std::string& colName) const {
        auto it = InputStats_.ColumnStats.find(colName);
        if (
            !OverSource_ || it == InputStats_.ColumnStats.end() || !it->second->NullCount)
        {
            return 1.0;
        }
        return 1.0 - std::min(1.0,
            static_cast<double>(*it->second->NullCount) / static_cast<double>(InputStats_.RowCount));
    }

    std::optional<double> FractionBelow(
        const std::string& colName,
        const TExprPtr& bound,
        bool strict)
    {
        auto colIt = InputStats_.ColumnStats.find(colName);
        auto type = ColumnType(colName);
        // Check the statistics first: evaluating the bound is the costly step.
        if (
            colIt == InputStats_.ColumnStats.end() || colIt->second->Histogram.empty() ||
            !(TMaybeType<TFloatType>(type) || MaybeIntegerType(type)))
        {
            return std::nullopt;
        }
        auto num = Evaluator_.Evaluate(bound);
        if (!num) {
            return std::nullopt;
        }
        return num->IsFloat()
            ? FractionBelowValue(*colIt->second, type, num->FloatValue, strict)
            : FractionBelowValue(*colIt->second, type, num->IntValue, strict);
    }

    // Fraction of a numeric column's non-NULL rows below an integer or a
    // double value.
    template <class TValue>
    static std::optional<double> FractionBelowValue(
        const TStats::TColumnStats& stats,
        const TTypePtr& type,
        TValue value,
        bool strict)
    {
        if (TMaybeType<TFloatType>(type)) {
            return stats.FractionBelow(static_cast<double>(value), strict);
        }
        if (!MaybeIntegerType(type)) {
            return std::nullopt;
        }
        if constexpr (std::is_floating_point_v<TValue>) {
            if (std::isnan(value)) {
                return std::nullopt;
            }
            // Outside the int64 range the bound is above or below every value.
            if (value >= 0x1p63) {
                return 1.0;
            }
            if (value < -0x1p63) {
                return 0.0;
            }
            // An integer is below 24.5 exactly when it is <= 24.
            const double whole = std::floor(value);
            return stats.FractionBelow(static_cast<int64_t>(whole), strict && whole == value);
        } else {
            return stats.FractionBelow(value, strict);
        }
    }

    // `x < y` for two columns taken as independent: the mean, over the rows
    // of y, of the fraction of x below them. Each bucket of y's equi-depth
    // histogram holds an equal share of its rows, spread evenly between its
    // boundaries, so it contributes the mean fraction at its two ends. A NULL
    // on either side compares as UNKNOWN.
    std::optional<double> EstimateColumnComparison(const TBinaryExpr& binary) const {
        const bool less = binary.Operator == "<"_op || binary.Operator == "<="_op;
        const bool greater = binary.Operator == ">"_op || binary.Operator == ">="_op;
        auto maybeLeft = TMaybeNode<TIdentExpr>(binary.Left());
        auto maybeRight = TMaybeNode<TIdentExpr>(binary.Right());
        if ((!less && !greater) || !maybeLeft || !maybeRight) {
            return std::nullopt;
        }
        // `x > y` is `y < x`, and `<` counts the rows of x strictly below y.
        const bool strict = binary.Operator == "<"_op || binary.Operator == ">"_op;
        const auto& lowerName = (less ? maybeLeft : maybeRight).Cast()->Name;
        const auto& upperName = (less ? maybeRight : maybeLeft).Cast()->Name;
        auto lowerIt = InputStats_.ColumnStats.find(lowerName);
        auto upperIt = InputStats_.ColumnStats.find(upperName);
        if (lowerIt == InputStats_.ColumnStats.end() || upperIt == InputStats_.ColumnStats.end()) {
            return std::nullopt;
        }
        const auto& lower = *lowerIt->second;
        const auto& upper = *upperIt->second;
        const auto lowerType = ColumnType(lowerName);
        const auto upperType = ColumnType(upperName);
        const bool upperFloat = static_cast<bool>(TMaybeType<TFloatType>(upperType));
        if (upper.Histogram.size() < 2 || !(upperFloat || MaybeIntegerType(upperType))) {
            return std::nullopt;
        }
        auto below = [&](size_t boundary) {
            return upperFloat
                ? FractionBelowValue(lower, lowerType, *upper.GetHistogramValue<double>(boundary), strict)
                : FractionBelowValue(lower, lowerType, *upper.GetHistogramValue<int64_t>(boundary), strict);
        };
        const size_t buckets = upper.Histogram.size() - 1;
        double sum = 0.0;
        for (size_t bucket = 0; bucket < buckets; ++bucket) {
            auto start = below(bucket);
            auto end = below(bucket + 1);
            if (!start || !end) {
                return std::nullopt;
            }
            sum += (*start + *end) / 2.0;
        }
        return sum / static_cast<double>(buckets)
            * NonNullFraction(lowerName) * NonNullFraction(upperName);
    }

    std::optional<TRangeBound> RangeBound(const TExprPtr& expr) {
        auto maybeBinary = TMaybeNode<TBinaryExpr>(expr);
        if (!maybeBinary) {
            return std::nullopt;
        }
        auto binary = maybeBinary.Cast();
        const bool less = binary->Operator == "<"_op || binary->Operator == "<="_op;
        const bool greater = binary->Operator == ">"_op || binary->Operator == ">="_op;
        if (!less && !greater) {
            return std::nullopt;
        }
        // An upper bound keeps the rows below it and a lower bound drops
        // them, so `<` and `>=` count the rows strictly below the constant.
        const bool inclusive = binary->Operator == "<="_op || binary->Operator == ">="_op;
        // The bound folded already when the fraction was found.
        auto value = [&](const TExprPtr& bound) {
            auto number = Evaluator_.Evaluate(bound);
            return number->IsFloat()
                ? number->FloatValue
                : static_cast<double>(number->IntValue);
        };
        // `col OP const`
        if (auto leftIdent = TMaybeNode<TIdentExpr>(binary->Left())) {
            const auto& name = leftIdent.Cast()->Name;
            if (auto f = FractionBelow(name, binary->Right(), less != inclusive)) {
                return TRangeBound{name, less, {value(binary->Right()), inclusive, *f}};
            }
        }
        // `const OP col`  ==  `col (flip OP) const`
        if (auto rightIdent = TMaybeNode<TIdentExpr>(binary->Right())) {
            const auto& name = rightIdent.Cast()->Name;
            if (auto f = FractionBelow(name, binary->Left(), greater != inclusive)) {
                return TRangeBound{name, greater, {value(binary->Left()), inclusive, *f}};
            }
        }
        return std::nullopt;
    }

    // The smallest integer above a lower end of a range.
    static double FirstInteger(const TRangeEnd& lower) {
        return lower.Inclusive
            ? std::ceil(lower.Value)
            : std::floor(lower.Value) + 1.0;
    }

    // The largest integer below an upper end of a range.
    static double LastInteger(const TRangeEnd& upper) {
        return upper.Inclusive
            ? std::floor(upper.Value)
            : std::ceil(upper.Value) - 1.0;
    }

    // Whether a range can hold a value of a column, as far as its statistics tell.
    bool RangeCanHoldValue(const std::string& colName, TRangeEnd lower, TRangeEnd upper) const {
        const auto range = RangeOf(colName);
        if (!range) {
            return true;
        }
        if (range->Integer) {
            lower = {.Value = FirstInteger(lower), .Inclusive = true};
            upper = {.Value = LastInteger(upper), .Inclusive = true};
        }
        auto below = [](double a, bool aInclusive, double b, bool bInclusive) {
            return a < b || (a == b && !(aInclusive && bInclusive));
        };
        return !below(upper.Value, upper.Inclusive, lower.Value, lower.Inclusive)
            && !below(upper.Value, upper.Inclusive, range->Min, true)
            && !below(range->Max, true, lower.Value, lower.Inclusive);
    }

    std::optional<bool> InRange(const TExprPtr& expr, const std::string& colName) {
        if (InputStats_.ColumnStats.count(colName) == 0) {
            return std::nullopt;
        }
        auto colStats = InputStats_.ColumnStats.at(colName);
        if (!colStats->MinValue || !colStats->MaxValue) {
            return std::nullopt;
        }
        const auto type = ColumnType(colName);
        auto integerType = MaybeIntegerType(type);
        if (type && !integerType && !TMaybeType<TFloatType>(type)) {
            return std::nullopt;
        }
        auto number = Evaluator_.Evaluate(expr);
        if (!number) {
            return std::nullopt;
        }
        if (integerType) {
            return integerType.Cast()->IsSigned()
                ? NumberInRange<int64_t>(*colStats, *number)
                : NumberInRange<uint64_t>(*colStats, *number);
        }
        // TODO: only double supported
        return NumberInRange<double>(*colStats, *number);
    }

    template<class TValue>
    static bool NumberInRange(const TStats::TColumnStats& stats, const TNumberExpr& number) {
        if (number.IsFloat()) {
            return *stats.GetMinValue<TValue>() <= number.FloatValue
                && number.FloatValue <= *stats.GetMaxValue<TValue>();
        }
        return *stats.GetMinValue<TValue>() <= number.IntValue
            && number.IntValue <= *stats.GetMaxValue<TValue>();
    }

    // The values `expr` allows a column, when it allows constants: `col = c`,
    // `col IN (...)` and an OR of these on one column. A NULL, a NaN and a
    // number outside the column's min/max match no row and are left out. Only
    // a column with an NDV has a set.
    std::optional<TValueSet> ValueSet(const TExprPtr& expr) {
        if (auto maybeBinary = TMaybeNode<TBinaryExpr>(expr)) {
            auto binary = maybeBinary.Cast();
            if (binary->Operator == "||"_op) {
                std::vector<TExprPtr> disjuncts;
                FlattenDisjuncts(expr, disjuncts);
                std::optional<TValueSet> values;
                for (const auto& disjunct : disjuncts) {
                    auto part = ValueSet(disjunct);
                    if (!part || (values && part->Column != values->Column)) {
                        return std::nullopt;
                    }
                    if (values) {
                        values->Unite(std::move(*part));
                    } else {
                        values = std::move(part);
                    }
                }
                return values;
            }
            return binary->Operator == "=="_op
                ? ComparedValue(*binary)
                : std::nullopt;
        }
        auto maybeCall = TMaybeNode<TCallExpr>(expr);
        if (!maybeCall) {
            return std::nullopt;
        }
        auto call = maybeCall.Cast();
        auto callee = TMaybeNode<TIdentExpr>(call->Callee());
        if (!callee || callee.Cast()->Name != "qdb_in_list" || call->Args().size() < 2) {
            return std::nullopt;
        }
        auto column = TMaybeNode<TIdentExpr>(call->Args()[0]);
        if (!column) {
            return std::nullopt;
        }
        return ColumnValues(column.Cast()->Name, call->Args().subspan(1));
    }

    // The values a conjunct rules out of a column: `col <> c`, `NOT IN` and
    // the NOT of an OR of equalities on one column.
    std::optional<TValueSet> ExcludedValues(const TExprPtr& expr) {
        if (auto maybeUnary = TMaybeNode<TUnaryExpr>(expr)) {
            auto unary = maybeUnary.Cast();
            return unary->Operator == "!"_op
                ? ValueSet(unary->Operand)
                : std::nullopt;
        }
        auto maybeBinary = TMaybeNode<TBinaryExpr>(expr);
        if (!maybeBinary) {
            return std::nullopt;
        }
        auto binary = maybeBinary.Cast();
        return binary->Operator == "!="_op
            ? ComparedValue(*binary)
            : std::nullopt;
    }

    // The constant a column is compared with, as a set of one value.
    std::optional<TValueSet> ComparedValue(const TBinaryExpr& binary) {
        auto maybeLeft = TMaybeNode<TIdentExpr>(binary.Left());
        auto maybeRight = TMaybeNode<TIdentExpr>(binary.Right());
        if (maybeLeft && !maybeRight && IsConstExpr(binary.Right())) {
            auto left = maybeLeft.Cast();
            return ColumnValues(left->Name, std::span(&binary.Right(), 1));
        }
        if (maybeRight && !maybeLeft && IsConstExpr(binary.Left())) {
            auto right = maybeRight.Cast();
            return ColumnValues(right->Name, std::span(&binary.Left(), 1));
        }
        return std::nullopt;
    }

    std::optional<TValueSet> ColumnValues(const std::string& name, std::span<const TExprPtr> items) {
        auto ndv = KnownDomain(name);
        if (!ndv) {
            return std::nullopt;
        }
        TValueSet values{
            .Column = name,
            .Ndv = *ndv,
            .NonNull = NonNullFraction(name),
        };
        for (const auto& item : items) {
            if (auto maybeNull = TMaybeNode<TCallExpr>(item)) {
                auto nullCallee = TMaybeNode<TIdentExpr>(maybeNull.Cast()->Callee());
                if (nullCallee && nullCallee.Cast()->Name == "qdb_sql_null") {
                    values.HasNull = true;
                    continue;
                }
            }
            if (auto maybeCast = TMaybeNode<TCastExpr>(item)) {
                if (auto literal = TMaybeNode<TStringLiteralExpr>(maybeCast.Cast()->Operand)) {
                    values.Strings.insert(literal.Cast()->Value);
                    continue;
                }
            }
            auto number = Evaluator_.Evaluate(item);
            if (!number) {
                return std::nullopt;
            }
            const double value = number->IsFloat()
                ? number->FloatValue
                : static_cast<double>(number->IntValue);
            if (std::isnan(value) || InRange(item, name) == false) {
                continue;
            }
            values.Numbers.insert(value);
        }
        return values;
    }

    const TStats& InputStats_;
    const TStructType& OperatorType_;
    const bool OverSource_;
    TConstEvaluator& Evaluator_;
};

// Selectivity of a join's residual over the joined rows: the columns of both
// inputs side by side, the cross product of their rows. Only the residual's
// own columns are read.
double EstimateResidual(
    const TOperatorPtr& left,
    const TOperatorPtr& right,
    const TExprPtr& residual,
    TConstEvaluator& evaluator)
{
    TStats stats;
    std::vector<std::pair<std::string, TTypePtr>> fields;
    for (const auto& column : FindUnboundVars(residual)) {
        for (const auto& input : {left, right}) {
            if (auto type = FieldType(input->OutputColumns(), column)) {
                fields.emplace_back(column, std::move(type));
                if (auto it = input->Stats_->ColumnStats.find(column); it != input->Stats_->ColumnStats.end()) {
                    stats.ColumnStats.insert(*it);
                }
                break;
            }
        }
    }
    const double rows = static_cast<double>(left->Stats_->RowCount)
        * static_cast<double>(right->Stats_->RowCount);
    stats.RowCount = static_cast<uint64_t>(std::min(rows, 0x1p63));
    const TStructType& type = *evaluator.Types().MakeStruct(std::move(fields));
    const double selectivity = TSelectivityEstimator(stats, type, false, evaluator).Estimate(residual);
    return std::clamp(selectivity, 0.0, 1.0);
}

// Cuts the set of a column with this range to the values from `first` to `last`.
void CutRange(TStats::TColumnStats& column, const TValueRange& range, double first, double last) {
    column.MinValue = range.Bits(first);
    column.MaxValue = range.Bits(last);
    auto& histogram = column.Histogram;
    if (histogram.empty()) {
        return;
    }
    std::erase_if(histogram, [&](uint64_t bits) {
        const double value = range.Value(bits);
        return value < first || value > last;
    });
    if (histogram.empty() || range.Value(histogram.front()) > first) {
        histogram.insert(histogram.begin(), *column.MinValue);
    }
    if (histogram.size() < 2 || range.Value(histogram.back()) < last) {
        histogram.push_back(*column.MaxValue);
    }
}

// Cuts the sets of the columns whose values the predicate bounds.
void CutFilteredSets(TStats& stats, const TExprPtr& predicate, TSelectivityEstimator& estimator) {
    for (const auto& name : FindUnboundVars(predicate)) {
        auto it = stats.ColumnStats.find(name);
        if (it == stats.ColumnStats.end() || !it->second->Domain) {
            continue;
        }
        const auto allowed = estimator.Allowed(name, predicate);
        if (allowed.Count >= static_cast<double>(*it->second->Domain)) {
            continue;
        }
        auto column = std::make_shared<TStats::TColumnStats>(*it->second);
        column->Domain = static_cast<uint64_t>(std::max(1.0, std::round(allowed.Count)));
        column->Distinct = std::min(*column->Distinct, *column->Domain);
        if (const auto range = estimator.RangeOf(name); range && allowed.First <= allowed.Last) {
            CutRange(*column, *range, allowed.First, allowed.Last);
        }
        it->second = std::move(column);
    }
}

TStatsPtr ComputeFilterStats(const NQumir::TIntrusivePtr<TFilterOperator>& filter, TConstEvaluator& evaluator) {
    auto inputStats = filter->Input()->Stats_;
    double selectivity = 0.5;
    auto outputStats = std::make_shared<TStats>();
    outputStats->ColumnStats = inputStats->ColumnStats;
    if (const auto* inputType = filter->Input()->OutputColumns()) {
        // A source's null counts and row count describe the same rows.
        TSelectivityEstimator estimator(
            *inputStats, *inputType, TMaybeOp<TSourceOperator>(filter->Input()), evaluator);
        selectivity = std::clamp(estimator.Estimate(filter->Predicate()), 0.0, 1.0);
        CutFilteredSets(*outputStats, filter->Predicate(), estimator);
    }
    outputStats->RowCount = std::max<uint64_t>(1, inputStats->RowCount * selectivity);
    outputStats->Cost = inputStats->Cost
        + static_cast<double>(inputStats->RowCount)
            * std::max(OutputRowWidth(filter->Input()), 1.0);
    return outputStats;
}

// The column of `input` whose values `expr` returns, or null for a computed value. The cast
// that makes a branch of a UNION ALL nullable changes no value.
const std::string* ReferencedColumn(const TOperatorPtr& input, const TExprPtr& expr) {
    auto maybeCast = TMaybeNode<TCastExpr>(expr);
    auto maybeIdent = TMaybeNode<TIdentExpr>(maybeCast ? maybeCast.Cast()->Operand : expr);
    if (!maybeIdent) {
        return nullptr;
    }
    const auto& name = maybeIdent.Cast()->Name;
    const bool sameValues = !maybeCast
        || FieldType(input->OutputColumns(), name) == UnwrapNullableType(expr->Type);
    return sameValues
        ? &name
        : nullptr;
}

TStatsPtr ComputeProjectStats(const NQumir::TIntrusivePtr<TProjectOperator>& project) {
    auto inputStats = project->Input()->Stats_;
    auto outputStats = std::make_shared<TStats>();
    outputStats->RowCount = inputStats->RowCount;
    outputStats->Cost = inputStats->Cost
        + static_cast<double>(outputStats->RowCount)
            * std::max(OutputRowWidth(project), 1.0);
    for (const auto& proj : project->Projections()) {
        if (const auto* column = ReferencedColumn(project->Input(), proj.Expression)) {
            auto it = inputStats->ColumnStats.find(*column);
            if (it != inputStats->ColumnStats.end()) {
                outputStats->ColumnStats[proj.Name] = it->second;
            }
        }
    }
    return outputStats;
}

// Fallback NDV for a join key column that has no statistics.
constexpr double UnknownNdv = 100.0;

struct TJoinCardinality {
    double Rows = 0.0;
    // The share of a side's rows whose key the other side holds.
    double MatchedL = 1.0;
    double MatchedR = 1.0;
};

// One side of an equi-join key pair.
struct TJoinKeySide {
    double Domain = UnknownNdv;
    double Distinct = UnknownNdv;
    // What lies in the range that both sides' keys span; all when one is unknown.
    TRangeShare Shared;
    // The most that a filter of this side can place there.
    TRangeShare Reach;
    // None for a computed key.
    std::span<const TColumnOriginPtr> Origins;

    const TColumnOrigin* OriginIn(const TRelationRead& relation) const {
        auto it = std::ranges::find(Origins, &relation, [](const auto& origin) { return origin->Relation.get(); });
        return it != Origins.end()
            ? it->get()
            : nullptr;
    }
};

struct TJoinKeyStats {
    TJoinKeySide Left;
    TJoinKeySide Right;
    // Two references to a CTE hold the same values: this part of the set.
    double Held = 1.0;
};

// Whether two columns were read from one column: in one read, or of one table or CTE.
bool SameColumn(const TColumnOrigin& a, const TColumnOrigin& b) {
    return a.Column == b.Column
        && (a.Relation == b.Relation
            || (!a.Relation->Name.empty() && a.Relation->Name == b.Relation->Name));
}

TStats::TColumnStatsPtr ColumnStatsOf(const TOperatorPtr& op, const std::string& name) {
    if (!op || !op->Stats_) {
        return nullptr;
    }
    auto it = op->Stats_->ColumnStats.find(name);
    return it != op->Stats_->ColumnStats.end()
        ? it->second
        : nullptr;
}

// Statistics of the key pair `leftColumn = rightColumn` of two inputs whose
// stats are estimated.
TJoinKeyStats EstimateJoinKey(
    const TOperatorPtr& left,
    const std::string& leftColumn,
    const TOperatorPtr& right,
    const std::string& rightColumn)
{
    const auto leftStats = ColumnStatsOf(left, leftColumn);
    const auto rightStats = ColumnStatsOf(right, rightColumn);
    auto read = [](const TStats::TColumnStatsPtr& stats) {
        TJoinKeySide side;
        if (stats) {
            side.Origins = stats->Origins;
        }
        if (stats && stats->Domain) {
            side.Domain = static_cast<double>(*stats->Domain);
            side.Distinct = static_cast<double>(*stats->Distinct);
        }
        return side;
    };
    TJoinKeyStats key{.Left = read(leftStats), .Right = read(rightStats)};
    // Which values of a cut set a key without statistics holds is not known, so it is
    // taken from the whole set.
    const bool knownL = leftStats && leftStats->Domain;
    const bool knownR = rightStats && rightStats->Domain;
    if (knownL != knownR) {
        const auto& known = knownL ? leftStats : rightStats;
        key.Left.Domain = key.Right.Domain = static_cast<double>(*known->Origins.front()->Distinct);
    }
    if (!leftStats || !rightStats) {
        return key;
    }
    for (const auto& a : leftStats->Origins) {
        for (const auto& b : rightStats->Origins) {
            if (SameColumn(*a, *b) && a->Domain) {
                key.Held = std::min(key.Held, static_cast<double>(*a->Distinct) / static_cast<double>(*a->Domain));
            }
        }
    }
    const auto leftRange = ValueRange(*leftStats, ColumnTypeOf(left, leftColumn));
    const auto rightRange = ValueRange(*rightStats, ColumnTypeOf(right, rightColumn));
    if (leftRange && rightRange) {
        const double lo = std::max(leftRange->Min, rightRange->Min);
        const double hi = std::min(leftRange->Max, rightRange->Max);
        key.Left.Shared = ShareWithin(*leftStats, *leftRange, lo, hi);
        key.Right.Shared = ShareWithin(*rightStats, *rightRange, lo, hi);
        // Filtered keys are taken to lie in the range of the other table. A condition on
        // the other key is independent of the filter and leaves its part of them, or what
        // the histogram counts there when it is more.
        auto reach = [](const TRangeShare& shared, const TStats::TColumnStats& other) {
            const double left = other.Domain
                ? static_cast<double>(*other.Domain) / static_cast<double>(*other.Origins.front()->Distinct)
                : 1.0;
            return TRangeShare{.Rows = std::max(shared.Rows, left), .Values = std::max(shared.Values, left)};
        };
        key.Left.Reach = reach(key.Left.Shared, *rightStats);
        key.Right.Reach = reach(key.Right.Shared, *leftStats);
    }
    return key;
}

// A side of several keys as of one, their columns taken as independent.
TJoinKeySide Product(const std::vector<TJoinKeyStats>& keys, TJoinKeySide TJoinKeyStats::* side) {
    TJoinKeySide all{.Domain = 1.0, .Distinct = 1.0};
    for (const auto& key : keys) {
        const double domain = (key.*side).Domain * key.Held;
        all.Domain *= domain;
        all.Distinct *= std::min((key.*side).Distinct, domain);
        all.Shared.Rows *= (key.*side).Shared.Rows;
        all.Shared.Values *= (key.*side).Shared.Values;
        all.Reach.Rows *= (key.*side).Reach.Rows;
        all.Reach.Values *= (key.*side).Reach.Values;
    }
    return all;
}

// Inner equi-join cardinality on separate keys over the range both sides' keys span:
// rows = sharedL*sharedR / max(domainL, domainR), where a side's domain is its key ndv
// inside that range and its shared rows are the rows there.
TJoinCardinality EstimateSeparateKeys(
    double leftRows,
    double rightRows,
    const std::vector<TJoinKeyStats>& keys)
{
    auto left = Product(keys, &TJoinKeyStats::Left);
    auto right = Product(keys, &TJoinKeyStats::Right);
    left.Distinct = std::min(left.Distinct, leftRows);
    right.Distinct = std::min(right.Distinct, rightRows);
    // The inner-join denominator is the key Domain, not the values the rows hold:
    // with those a filtered dimension whose surviving rows exceed the fact-side
    // FK ndv would make a PK-FK join look non-reducing.
    //
    // Only keys inside the range both sides span can match, so each side's
    // domain is restricted to that range: a fact references a few years of a
    // date dimension that spans two centuries.
    const double domainL = left.Domain * left.Shared.Values;
    const double domainR = right.Domain * right.Shared.Values;
    const double domain = std::max({domainL, domainR, 1.0});
    // An input's distinct keys are placed inside the shared range as far as
    // it holds them, and its rows follow its keys. Unfiltered, an input has
    // its whole NDV, and the range holds the fraction measured above. A
    // filtered input keeps fewer keys, which are taken to fit: a query filters
    // a dimension for the rows it joins, so a filter on the date dimension is
    // judged against the dates the fact references, not against all of them.
    const double sharedL = std::min(left.Reach.Rows, left.Domain * left.Shared.Rows / left.Distinct);
    const double sharedR = std::min(right.Reach.Rows, right.Domain * right.Shared.Rows / right.Distinct);
    // A row in the range finds its key on the other side with the probability
    // that the other side holds it, one of the values of the set.
    return {
        .Rows = leftRows * sharedL * rightRows * sharedR / domain,
        .MatchedL = sharedL * std::min(1.0, std::min(domainR, right.Distinct * right.Reach.Values) / domain),
        .MatchedR = sharedR * std::min(1.0, std::min(domainL, left.Distinct * left.Reach.Values) / domain)};
}

// The cardinality when the pairs between the relations `left` and `right` are one foreign
// key, or nothing when there are fewer than two. The key has at most the rows of the
// referenced relation: the one with more values in some column and fewer in none, else the
// smaller.
std::optional<TJoinCardinality> EstimateForeignKey(
    double leftRows,
    double rightRows,
    const std::vector<TJoinKeyStats>& keys,
    const TRelationRead& left,
    const TRelationRead& right)
{
    // NDVs are estimates: values within this factor are taken as equal.
    constexpr double NdvTolerance = 1.1;
    double rowsL = static_cast<double>(left.RowCount);
    double rowsR = static_cast<double>(right.RowCount);
    bool moreL = false;
    bool moreR = false;
    double combinations = 1.0;
    double common = 1.0;
    std::vector<TJoinKeyStats> pairs;
    std::vector<TJoinKeyStats> others;
    auto whole = [](const TColumnOrigin* origin) {
        return origin
            ? static_cast<double>(origin->Domain.value_or(0))
            : 0.0;
    };
    for (const auto& key : keys) {
        const auto* originL = key.Left.OriginIn(left);
        const auto* originR = key.Right.OriginIn(right);
        if ((!originL && !key.Left.Origins.empty())
            || (!originR && !key.Right.Origins.empty())
            || (!originL && !originR))
        {
            others.push_back(key);
            continue;
        }
        pairs.push_back(key);
        combinations *= key.Held
            * std::max({key.Left.Domain, key.Right.Domain, whole(originL), whole(originR)});
        common *= key.Held * std::max(
            key.Left.Domain * key.Left.Shared.Values,
            key.Right.Domain * key.Right.Shared.Values);
        // A relation whose side of a pair is computed lacks a column and bounds nothing.
        if (!originL) {
            rowsL = std::numeric_limits<double>::infinity();
        } else if (!originR) {
            rowsR = std::numeric_limits<double>::infinity();
        } else if (originL->Distinct && originR->Distinct) {
            moreL |= *originL->Distinct > NdvTolerance * *originR->Distinct;
            moreR |= *originR->Distinct > NdvTolerance * *originL->Distinct;
        }
    }
    if (pairs.size() < 2) {
        return std::nullopt;
    }
    const double referenced = moreL == moreR
        ? std::min(rowsL, rowsR)
        : moreL ? rowsL : rowsR;
    const double part = std::min(1.0, referenced / combinations);
    const auto sideL = Product(pairs, &TJoinKeyStats::Left);
    const auto sideR = Product(pairs, &TJoinKeyStats::Right);
    // Parts a and b of D keys, c of them common: a * L and b * R rows have c * L * R / D
    // matches, so the divisor is a * b / c * D. Shares c / a and c / b meet among c * D.
    const double domain = std::max(1.0, common * part);
    auto inside = [&](const TJoinKeySide& side) {
        return TJoinKeySide{
            .Domain = domain,
            .Distinct = std::min(side.Distinct, std::max(1.0, side.Domain * part)) * side.Shared.Values};
    };
    others.push_back({.Left = inside(sideL), .Right = inside(sideR)});
    auto result = EstimateSeparateKeys(
        leftRows * sideL.Shared.Rows,
        rightRows * sideR.Shared.Rows,
        others);
    result.MatchedL *= sideL.Shared.Rows;
    result.MatchedR *= sideR.Shared.Rows;
    return result;
}

// Inner equi-join cardinality.
TJoinCardinality EstimateEquiJoin(
    double leftRows,
    double rightRows,
    const std::vector<TJoinKeyStats>& keys)
{
    if (keys.size() < 2) {
        return EstimateSeparateKeys(leftRows, rightRows, keys);
    }
    std::optional<TJoinCardinality> composite;
    for (const auto& key : keys) {
        for (const auto& a : key.Left.Origins) {
            for (const auto& b : key.Right.Origins) {
                // Equated columns have several relations. The most rows do not depend on
                // the order of the joins below.
                const auto card = EstimateForeignKey(leftRows, rightRows, keys, *a->Relation, *b->Relation);
                if (card && (!composite || card->Rows > composite->Rows)) {
                    composite = card;
                }
            }
        }
    }
    return composite
        ? *composite
        : EstimateSeparateKeys(leftRows, rightRows, keys);
}

// The input column that an operator passes on as `column`, or null when it
// computes or reads the column itself.
const std::string* PassedColumn(const TOperatorPtr& op, const std::string& column) {
    if (op->Inputs().empty()) {
        return nullptr;
    }
    if (auto maybeProject = TMaybeOp<TProjectOperator>(op)) {
        auto project = maybeProject.Cast();
        for (const auto& projection : project->Projections()) {
            if (projection.Name == column) {
                return ReferencedColumn(project->Input(), projection.Expression);
            }
        }
        return nullptr;
    }
    auto maybeAggregate = TMaybeOp<TAggregateOperator>(op);
    const bool passed = maybeAggregate
        ? std::ranges::contains(maybeAggregate.Cast()->GroupKeys(), column)
        : FieldType(op->Inputs().front()->OutputColumns(), column) != nullptr;
    return passed
        ? &column
        : nullptr;
}

// Fraction of the rows with key matches that keep one the residual accepts.
// A row with m matches, each accepted with probability s, loses them all
// with probability (1 - s)^m.
double MatchAccepted(double selectivity, double matches, double matchedRows) {
    if (selectivity >= 1.0) {
        return 1.0;
    }
    const double perRow = std::max(1.0, matches / std::max(matchedRows, 1.0));
    return 1.0 - std::pow(1.0 - selectivity, perRow);
}

// Selectivity of a join's residual over its inputs. The inputs are already
// filtered by the side filters derived from it, which it implies: over them
// it keeps P(residual) / P(side filters) of the key matches, rather than its
// P(residual) once more.
double ResidualSelectivity(
    const TOperatorPtr& left,
    const TOperatorPtr& right,
    const TExprPtr& residual,
    const std::vector<TExprPtr>& derivedSideFilters,
    TConstEvaluator& evaluator)
{
    if (!residual) {
        return 1.0;
    }
    double selectivity = EstimateResidual(left, right, residual, evaluator);
    for (const auto& filter : derivedSideFilters) {
        const double implied = EstimateResidual(left, right, filter, evaluator);
        if (implied > 0.0) {
            selectivity /= implied;
        }
    }
    return std::min(selectivity, 1.0);
}

// Rows of a join of two inputs whose stats are estimated.
uint64_t JoinRows(
    const TOperatorPtr& left,
    const TOperatorPtr& right,
    const std::vector<TJoinKey>& keys,
    EJoinType type,
    const TExprPtr& residualPredicate,
    const std::vector<TExprPtr>& derivedSideFilters,
    TConstEvaluator& evaluator)
{
    const auto& leftStats = *left->Stats_;
    const auto& rightStats = *right->Stats_;
    std::vector<TJoinKeyStats> keyStats;
    keyStats.reserve(keys.size());
    for (const auto& key : keys) {
        keyStats.push_back(EstimateJoinKey(left, key.Left, right, key.Right));
        // A join filters keys for the rows it finds, so they are taken to have a match. An
        // anti join looks for rows without one: its filters are independent of the keys.
        if (type == EJoinType::LeftAnti || type == EJoinType::RightAnti) {
            auto& sides = keyStats.back();
            sides.Left.Reach = sides.Left.Shared;
            sides.Right.Reach = sides.Right.Shared;
        }
    }
    auto card = EstimateEquiJoin(
        leftStats.RowCount,
        rightStats.RowCount,
        keyStats);
    // The residual accepts a share of the key matches, taken as independent
    // of the keys.
    const double residual = ResidualSelectivity(
        left,
        right,
        residualPredicate,
        derivedSideFilters,
        evaluator);
    uint64_t rowCount = std::max<uint64_t>(1, (uint64_t)std::min(0x1p63, card.Rows * residual));
    switch (type) {
        case EJoinType::LeftSemi:
        case EJoinType::LeftAnti: {
            double semiFrac = card.MatchedL;
            semiFrac *= MatchAccepted(residual, card.Rows, semiFrac * (double)leftStats.RowCount);
            if (type == EJoinType::LeftAnti) {
                semiFrac = 1.0 - semiFrac;
            }
            rowCount = std::max<uint64_t>(1, (uint64_t)(semiFrac * (double)leftStats.RowCount));
            break;
        }
        case EJoinType::RightSemi:
        case EJoinType::RightAnti: {
            double semiFrac = card.MatchedR;
            semiFrac *= MatchAccepted(residual, card.Rows, semiFrac * (double)rightStats.RowCount);
            if (type == EJoinType::RightAnti) {
                semiFrac = 1.0 - semiFrac;
            }
            rowCount = std::max<uint64_t>(1, (uint64_t)(semiFrac * (double)rightStats.RowCount));
            break;
        }
        case EJoinType::Left:
            rowCount = std::max(rowCount, leftStats.RowCount);
            break;
        case EJoinType::Right:
            rowCount = std::max(rowCount, rightStats.RowCount);
            break;
        case EJoinType::Full:
            rowCount = std::max(rowCount, leftStats.RowCount + rightStats.RowCount);
            break;
        case EJoinType::LeftMark:
            // Every left row, exactly once.
            rowCount = std::max<uint64_t>(1, leftStats.RowCount);
            break;
        default:
            break;
    }
    return rowCount;
}

// A column has no more distinct values than the operator has rows.
// Copy-on-write: operators share the column statistics of their inputs.
void CapDistinct(TStats& stats) {
    for (auto& [name, slot] : stats.ColumnStats) {
        if (slot->Distinct && *slot->Distinct > stats.RowCount) {
            auto copy = std::make_shared<TStats::TColumnStats>(*slot);
            copy->Distinct = stats.RowCount;
            slot = std::move(copy);
        }
    }
}

// The statistics of at most `rows` of the rows that `stats` describes, at least
// one as in every estimate.
TStatsPtr BoundRows(const TStats& stats, uint64_t rows) {
    auto bounded = std::make_shared<TStats>(stats);
    bounded->RowCount = std::max<uint64_t>(1, std::min(bounded->RowCount, rows));
    CapDistinct(*bounded);
    return bounded;
}

// The values of a key in the matched rows are in the sets of both sides. The
// smaller set describes them, and every column that the two were read from holds them.
TStats::TColumnStatsPtr IntersectSets(
    const TStats::TColumnStatsPtr& left,
    const TStats::TColumnStatsPtr& right)
{
    const bool leftIsSmaller = left->Domain && (!right->Domain || *left->Domain <= *right->Domain);
    auto both = std::make_shared<TStats::TColumnStats>(leftIsSmaller ? *left : *right);
    const auto& other = leftIsSmaller ? *right : *left;
    if (both->Distinct && other.Distinct) {
        both->Distinct = std::min(*both->Distinct, *other.Distinct);
    }
    // Two references to a CTE share the origins of its definition.
    for (const auto& origin : other.Origins) {
        if (!std::ranges::contains(both->Origins, origin)) {
            both->Origins.push_back(origin);
        }
    }
    return both;
}

TStatsPtr ComputeJoinStats(
    const NQumir::TIntrusivePtr<TJoinOperator>& join,
    TConstEvaluator& evaluator,
    const std::unordered_set<std::string>* columns = nullptr)
{
    auto leftStats = join->Left()->Stats_;
    auto rightStats = join->Right()->Stats_;
    const uint64_t rowCount = JoinRows(
        join->Left(),
        join->Right(),
        join->Keys(),
        join->JoinType(),
        join->Filter(),
        join->DerivedSideFilters(),
        evaluator);
    auto outputStats = std::make_shared<TStats>();

    auto keep = [&](const std::string& column) {
        return !columns || columns->contains(column);
    };
    auto jt = join->JoinType();
    if (jt == EJoinType::Inner || jt == EJoinType::Left || jt == EJoinType::Full || jt == EJoinType::LeftSemi || jt == EJoinType::LeftAnti || jt == EJoinType::LeftMark) {
        for (const auto& [colName, colStats] : leftStats->ColumnStats) {
            // assume qualification
            if (keep(colName)) {
                outputStats->ColumnStats[colName] = colStats;
            }
        }
    }
    if (jt == EJoinType::Inner || jt == EJoinType::Right || jt == EJoinType::Full || jt == EJoinType::RightSemi || jt == EJoinType::RightAnti) {
        for (const auto& [colName, colStats] : rightStats->ColumnStats) {
            // assume qualification
            if (keep(colName)) {
                outputStats->ColumnStats[colName] = colStats;
            }
        }
    }
    outputStats->RowCount = rowCount;
    outputStats->Cost = EstimateJoinCost(
        leftStats->Cost,
        rightStats->Cost,
        static_cast<double>(leftStats->RowCount),
        static_cast<double>(rightStats->RowCount),
        static_cast<double>(rowCount),
        OutputRowWidth(join),
        JoinKeyWidth(join->Left(), join->Right(), join->Keys()));

    // A join that also returns the unmatched rows of a side keeps the values of
    // its key; for an anti join, which drops the matched ones, they are an upper bound.
    if (jt == EJoinType::Inner || jt == EJoinType::LeftSemi || jt == EJoinType::RightSemi) {
        for (const auto& key : join->Keys()) {
            const auto left = ColumnStatsOf(join->Left(), key.Left);
            const auto right = ColumnStatsOf(join->Right(), key.Right);
            const auto typeL = UnwrapNullableType(ColumnTypeOf(join->Left(), key.Left));
            const auto typeR = UnwrapNullableType(ColumnTypeOf(join->Right(), key.Right));
            // A column's type tells how its stored values are read.
            if (!left || !right || typeL != typeR) {
                continue;
            }
            const auto both = IntersectSets(left, right);
            for (const auto* name : {&key.Left, &key.Right}) {
                if (auto it = outputStats->ColumnStats.find(*name); it != outputStats->ColumnStats.end()) {
                    it->second = both;
                }
            }
        }
    }
    CapDistinct(*outputStats);
    return outputStats;
}

// The statistics of a reference to a CTE: a read of the rows that every
// reference holds. Its computed columns, of an unknown set, are read there too.
TStatsPtr CteStats(const TOperatorPtr& plan, uint32_t id) {
    if (!plan->Stats_) {
        return nullptr;
    }
    auto read = std::make_shared<TStats>(*plan->Stats_);
    CapDistinct(*read);
    const auto relation = std::make_shared<const TRelationRead>(
        TRelationRead{.RowCount = read->RowCount, .Name = "cte #" + std::to_string(id)});
    for (const auto& [name, _] : plan->OutputColumns()->Fields) {
        auto& slot = read->ColumnStats[name];
        auto column = slot
            ? std::make_shared<TStats::TColumnStats>(*slot)
            : std::make_shared<TStats::TColumnStats>();
        column->Origins.push_back(std::make_shared<const TColumnOrigin>(
            TColumnOrigin{.Relation = relation, .Column = name, .Domain = column->Domain, .Distinct = column->Distinct}));
        slot = std::move(column);
    }
    return read;
}

TStatsPtr ComputeSourceStats(const NQumir::TIntrusivePtr<TSourceOperator>& source) {
    auto raw = source->GetTable()->Stats();
    if (!raw) {
        return nullptr;
    }
    const std::string& alias = source->GetAlias();
    auto out = std::make_shared<TStats>();
    out->RowCount = std::max<uint64_t>(1, raw->RowCount);
    out->Cost = static_cast<double>(out->RowCount)
        * std::max(OutputRowWidth(source), 1.0);
    const auto relation = std::make_shared<const TRelationRead>(
        TRelationRead{.RowCount = out->RowCount, .Name = source->GetTable()->Path()});
    for (const auto& col : source->TableSchema().Columns) {
        const std::string name(col.Name);
        auto it = raw->ColumnStats.find(name);
        if (it != raw->ColumnStats.end()) {
            auto column = std::make_shared<TStats::TColumnStats>(*it->second);
            column->Distinct = column->Domain;
            column->Origins = {std::make_shared<const TColumnOrigin>(
                TColumnOrigin{.Relation = relation, .Column = name, .Domain = column->Domain, .Distinct = column->Domain})};
            out->ColumnStats[alias + "." + name] = std::move(column);
        }
    }
    return out;
}

// HOP puts a row into size / slide windows on average. The copies keep the values
// of the row, so the input's column statistics stay; the window column has none.
TStatsPtr ComputeHopStats(const NQumir::TIntrusivePtr<THopOperator>& hop) {
    auto inputStats = hop->Input()->Stats_;
    const double rows = static_cast<double>(inputStats->RowCount)
        * static_cast<double>(hop->Size()) / static_cast<double>(hop->Slide());
    auto outputStats = std::make_shared<TStats>();
    outputStats->RowCount = std::max<uint64_t>(1, static_cast<uint64_t>(std::min(rows, 0x1p63)));
    outputStats->Cost = inputStats->Cost + rows * std::max(OutputRowWidth(hop), 1.0);
    outputStats->ColumnStats = inputStats->ColumnStats;
    return outputStats;
}

// The equi-depth histogram of the `rows` of all branches, or none when a branch has none.
std::vector<uint64_t> UniteHistograms(
    std::span<const TOperatorPtr> branches,
    const std::string& column,
    const TValueRange& range,
    double rows)
{
    size_t buckets = 0;
    for (const auto& branch : branches) {
        const auto stats = ColumnStatsOf(branch, column);
        if (stats->Histogram.size() < 2) {
            return {};
        }
        buckets = std::max(buckets, stats->Histogram.size() - 1);
    }
    // The upper bound of every bucket of the branches and its rows. A condition on a narrow
    // range leaves a branch few buckets, so they are cut: the rows lie all over a bucket.
    std::vector<std::pair<double, double>> parts;
    for (const auto& branch : branches) {
        const auto stats = ColumnStatsOf(branch, column);
        const size_t last = stats->Histogram.size() - 1;
        const size_t pieces = buckets / last;
        const double pieceRows = static_cast<double>(branch->Stats_->RowCount) / static_cast<double>(last * pieces);
        for (size_t i = 1; i <= last; ++i) {
            const double lower = range.Value(stats->Histogram[i - 1]);
            const double upper = range.Value(stats->Histogram[i]);
            for (size_t piece = 1; piece <= pieces; ++piece) {
                const double part = static_cast<double>(piece) / static_cast<double>(pieces);
                const double at = lower + (upper - lower) * part;
                parts.emplace_back(range.Integer ? std::floor(at) : at, pieceRows);
            }
        }
    }
    std::ranges::sort(parts);
    std::vector<uint64_t> united{range.Bits(range.Min)};
    double below = 0.0;
    for (const auto& [upper, partRows] : parts) {
        below += partRows;
        while (united.size() < buckets && below * static_cast<double>(buckets) >= static_cast<double>(united.size()) * rows) {
            united.push_back(range.Bits(upper));
        }
    }
    united.resize(buckets + 1, range.Bits(range.Max));
    return united;
}

// A column of a UNION ALL. Its set has as many equally frequent values as give the size of
// the self-join, rows * rows / Domain. That is at least the sum over the branches, and more
// when the branches share the set.
TStats::TColumnStatsPtr UniteColumn(
    std::span<const TOperatorPtr> branches,
    const TTypePtr& type,
    TColumnOrigin origin)
{
    auto united = std::make_shared<TStats::TColumnStats>();
    double rows = 0.0;
    double selfJoins = 0.0;
    double distinct = 0.0;
    // The self-joins of the sets before the conditions of the branches, and the most integers
    // between the ends of one: a part of the values has about that part of the range.
    double wholeJoins = 0.0;
    double room = 0.0;
    std::optional<TValueRange> range;
    for (size_t i = 0; i < branches.size(); ++i) {
        // AlignSetOpBranches gave the branches the column names and types of the union.
        const auto stats = ColumnStatsOf(branches[i], origin.Column);
        if (!stats || !stats->Domain) {
            united->Origins = {std::make_shared<const TColumnOrigin>(std::move(origin))};
            return united;
        }
        const double branchRows = static_cast<double>(branches[i]->Stats_->RowCount);
        const double domain = std::max(1.0, static_cast<double>(*stats->Domain));
        rows += branchRows;
        selfJoins += branchRows * branchRows / domain;
        distinct += std::min(branchRows, static_cast<double>(*stats->Distinct));
        const double whole = std::max(domain, static_cast<double>(*stats->Origins.front()->Distinct));
        wholeJoins += branchRows * branchRows / whole;
        const auto ends = ValueRange(*stats, type);
        if (ends && ends->Integer) {
            room = std::max(room, (ends->Max - ends->Min + 1.0) * whole / domain);
        }
        if (i == 0) {
            range = ends;
            united->Origins = stats->Origins;
        } else if (range && ends) {
            range->Min = std::min(range->Min, ends->Min);
            range->Max = std::max(range->Max, ends->Max);
        } else {
            range.reset();
        }
        std::erase_if(united->Origins, [&](const auto& common) {
            return !common->Domain || std::ranges::none_of(stats->Origins, [&](const auto& other) {
                return SameColumn(*common, *other);
            });
        });
    }
    // The most values that the set has: those of a column that all branches were read from,
    // and the integers between the ends.
    double most = std::numeric_limits<double>::infinity();
    for (const auto& common : united->Origins) {
        most = std::min(most, static_cast<double>(*common->Domain));
        distinct = std::min(distinct, static_cast<double>(*common->Distinct));
    }
    if (range) {
        united->MinValue = range->Bits(range->Min);
        united->MaxValue = range->Bits(range->Max);
        united->Histogram = UniteHistograms(branches, origin.Column, *range, rows);
        if (range->Integer) {
            most = std::min(most, range->Max - range->Min + 1.0);
        }
    }
    distinct = std::min(distinct, most);
    const double domain = std::round(std::clamp(rows * rows / selfJoins, distinct, most));
    united->Domain = static_cast<uint64_t>(domain);
    united->Distinct = static_cast<uint64_t>(distinct);
    const double whole = std::round(std::clamp(rows * rows / wholeJoins, domain, std::max(most, room)));
    origin.Domain = origin.Distinct = static_cast<uint64_t>(std::min(whole, 0x1p63));
    united->Origins.push_back(std::make_shared<const TColumnOrigin>(std::move(origin)));
    return united;
}

// The rows of all branches, read from the relations of all of them.
TStatsPtr ComputeUnionStats(const NQumir::TIntrusivePtr<TUnionAllOperator>& un) {
    auto out = std::make_shared<TStats>();
    double rows = 0.0;
    double read = 0.0;
    for (const auto& branch : un->Inputs()) {
        uint64_t most = branch->Stats_->RowCount;
        for (const auto& [_, column] : branch->Stats_->ColumnStats) {
            for (const auto& origin : column->Origins) {
                most = std::max(most, origin->Relation->RowCount);
            }
        }
        rows += static_cast<double>(branch->Stats_->RowCount);
        read += static_cast<double>(most);
        out->Cost += branch->Stats_->Cost;
    }
    out->RowCount = static_cast<uint64_t>(std::min(rows, 0x1p63));
    const auto relation = std::make_shared<const TRelationRead>(
        TRelationRead{.RowCount = static_cast<uint64_t>(std::min(read, 0x1p63))});
    for (const auto& [name, type] : un->OutputColumns()->Fields) {
        out->ColumnStats[name] = UniteColumn(un->Inputs(), type, {.Relation = relation, .Column = name});
    }
    return out;
}

TStatsPtr ComputeAggregateStats(const NQumir::TIntrusivePtr<TAggregateOperator>& aggregate)
{
    auto inputStats = aggregate->Input()->Stats_;
    const auto& keys = aggregate->GroupKeys();
    const double inputRows = std::max<double>(1.0, static_cast<double>(inputStats->RowCount));

    double rows;
    if (keys.empty()) {
        rows = 1.0;
    } else if (!aggregate->GroupingSets().empty()) {
        rows = 0.0;
        for (const auto& set : aggregate->GroupingSets()) {
            std::vector<std::string> columns;
            columns.reserve(set.size());
            for (size_t index : set) {
                if (index < keys.size()) {
                    columns.push_back(keys[index]);
                }
            }
            rows += EstimateGroups(aggregate->Input(), columns).Guessed;
        }
    } else {
        rows = EstimateGroups(aggregate->Input(), keys).Guessed;
    }

    auto outputStats = std::make_shared<TStats>();
    outputStats->RowCount = std::max<uint64_t>(1, static_cast<uint64_t>(std::min(rows, 0x1p63)));
    // A grouping set reads the input when no other set contains it (an equal
    // one only counts once); the other sets fold the groups of a superset, at
    // most the output rows (kernel/state/aggregate.oz).
    double inputPasses = 1.0;
    double foldedRows = 0.0;
    if (const auto& sets = aggregate->GroupingSets(); !sets.empty()) {
        auto sorted = sets;
        for (auto& set : sorted) {
            std::ranges::sort(set);
        }
        inputPasses = 0.0;
        for (size_t i = 0; i < sorted.size(); ++i) {
            bool folds = false;
            for (size_t j = 0; j < sorted.size() && !folds; ++j) {
                folds = j != i && std::ranges::includes(sorted[j], sorted[i])
                    && (sorted[j].size() > sorted[i].size() || j < i);
            }
            inputPasses += folds ? 0.0 : 1.0;
        }
        foldedRows = inputPasses < static_cast<double>(sets.size()) ? rows : 0.0;
    }
    outputStats->Cost = inputStats->Cost
        + (inputRows * inputPasses + foldedRows) * std::max(OutputRowWidth(aggregate), 1.0);

    for (const auto& key : keys) {
        auto it = inputStats->ColumnStats.find(key);
        if (it == inputStats->ColumnStats.end()) {
            continue;
        }
        auto column = std::make_shared<TStats::TColumnStats>(*it->second);
        column->NullCount = std::nullopt;
        // It counts the rows of the table, and a group is one row.
        column->Histogram.clear();
        outputStats->ColumnStats[key] = std::move(column);
    }
    CapDistinct(*outputStats);
    return outputStats;
}

// A group key as the operator below names it, with the fewest distinct values
// that an operator above has for it; infinite while none has any.
struct TGroupKey {
    std::string Column;
    double Distinct = std::numeric_limits<double>::infinity();

    double Values(double unknown) const {
        return std::isinf(Distinct)
            ? unknown
            : Distinct;
    }
};

void AddGroupKey(std::vector<TGroupKey>& keys, TGroupKey key) {
    auto it = std::ranges::find(keys, key.Column, &TGroupKey::Column);
    if (it == keys.end()) {
        keys.push_back(std::move(key));
    } else {
        it->Distinct = std::min(it->Distinct, key.Distinct);
    }
}

// Infinite when not known. No values count as unknown, as for a predicate.
double DistinctValues(const TOperatorPtr& op, const std::string& column) {
    const auto stats = ColumnStatsOf(op, column);
    return stats && stats->Distinct && *stats->Distinct > 0
        ? static_cast<double>(*stats->Distinct)
        : std::numeric_limits<double>::infinity();
}

// The combinations of `keys` in the rows of `op`: at most the product of those
// its inputs hold, and at most its rows. So the columns of one table count at
// most its filtered rows, however many of them are keys. A key without an NDV
// anywhere counts `unknown` values.
double CountGroups(const TOperatorPtr& op, std::vector<TGroupKey> keys, double unknown) {
    if (keys.empty()) {
        return 1.0;
    }
    for (auto& key : keys) {
        key.Distinct = std::min(key.Distinct, DistinctValues(op, key.Column));
    }
    double groups = 1.0;
    if (auto maybeJoin = TMaybeOp<TJoinOperator>(op)) {
        auto join = maybeJoin.Cast();
        auto rowsOf = [](const TOperatorPtr& input) {
            return input->Stats_
                ? input->Stats_->RowCount
                : std::numeric_limits<uint64_t>::max();
        };
        const bool leftIsSmaller = rowsOf(join->Left()) <= rowsOf(join->Right());
        std::vector<TGroupKey> left;
        std::vector<TGroupKey> right;
        for (auto& key : keys) {
            // The columns an inner join equates are one key. The smaller side
            // holds fewer of its values.
            if (join->JoinType() == EJoinType::Inner) {
                for (const auto& pair : join->Keys()) {
                    if (key.Column == pair.Left || key.Column == pair.Right) {
                        key.Distinct = std::min({
                            key.Distinct,
                            DistinctValues(join->Left(), pair.Left),
                            DistinctValues(join->Right(), pair.Right)});
                        key.Column = leftIsSmaller ? pair.Left : pair.Right;
                        break;
                    }
                }
            }
            if (FieldType(join->Left()->OutputColumns(), key.Column)) {
                AddGroupKey(left, std::move(key));
            } else if (FieldType(join->Right()->OutputColumns(), key.Column)) {
                AddGroupKey(right, std::move(key));
            } else {
                groups *= key.Values(unknown); // the mark of a mark join
            }
        }
        groups *= CountGroups(join->Left(), std::move(left), unknown)
            * CountGroups(join->Right(), std::move(right), unknown);
    } else if (auto maybeUnion = TMaybeOp<TUnionAllOperator>(op)) {
        // The branches can hold different combinations, but no more than those of the
        // united columns.
        groups = 0.0;
        for (const auto& branch : maybeUnion.Cast()->Inputs()) {
            groups += CountGroups(branch, keys, unknown);
        }
        double united = 1.0;
        for (const auto& key : keys) {
            united *= key.Distinct;
        }
        groups = std::min(groups, united);
    } else {
        std::vector<TGroupKey> inner;
        for (const auto& key : keys) {
            if (const auto* column = PassedColumn(op, key.Column)) {
                AddGroupKey(inner, {*column, key.Distinct});
            } else {
                groups *= key.Values(unknown);
            }
        }
        if (!inner.empty()) {
            groups *= CountGroups(op->Inputs().front(), std::move(inner), unknown);
        }
    }
    return op->Stats_
        ? std::min(groups, std::max(1.0, static_cast<double>(op->Stats_->RowCount)))
        : groups;
}

// The work of sorting the rows of `input` by `keys` and writing them with the
// columns of `op`. A radix sort moves every row id once per byte of the keys.
double SortWork(const TOperatorPtr& op, const TOperatorPtr& input, const std::vector<std::string>& keys) {
    double keyWidth = 0.0;
    for (const auto& key : keys) {
        keyWidth += ColumnWidth(input, key);
    }
    return static_cast<double>(input->Stats_->RowCount)
        * (keyWidth * sizeof(int64_t) + std::max(OutputRowWidth(op), 1.0));
}

std::vector<std::string> KeyColumns(const std::vector<TSortKey>& keys) {
    std::vector<std::string> columns;
    columns.reserve(keys.size());
    for (const auto& key : keys) {
        columns.push_back(key.Column);
    }
    return columns;
}

TStatsPtr ComputeSortStats(const NQumir::TIntrusivePtr<TSortOperator>& sort) {
    auto stats = std::make_shared<TStats>(*sort->Input()->Stats_);
    stats->Cost += SortWork(sort, sort->Input(), KeyColumns(sort->Keys()));
    return stats;
}

// A heap of the first rows compares every input row by its keys.
TStatsPtr ComputeTopSortStats(const NQumir::TIntrusivePtr<TTopSortOperator>& top) {
    const auto& inputStats = top->Input()->Stats_;
    auto stats = BoundRows(*inputStats, static_cast<uint64_t>(top->Limit()));
    for (const auto& key : top->Keys()) {
        stats->Cost += static_cast<double>(inputStats->RowCount) * ColumnWidth(top->Input(), key.Column);
    }
    return stats;
}

TStatsPtr ComputeLimitStats(const NQumir::TIntrusivePtr<TLimitOperator>& limit) {
    return BoundRows(*limit->Input()->Stats_, static_cast<uint64_t>(limit->Limit()));
}

TStatsPtr ComputeSkipStats(const NQumir::TIntrusivePtr<TSkipOperator>& skip) {
    const auto& inputStats = skip->Input()->Stats_;
    return BoundRows(
        *inputStats, inputStats->RowCount - std::min(inputStats->RowCount, static_cast<uint64_t>(skip->Rows())));
}

// A window keeps the rows and columns of its input; the columns it computes have
// no statistics. With a bound K a partition keeps K - 1 + t rows: at most K - 1
// before the last group of peers, and its t rows. A row_number has no ties, so t
// is 1; for a rank it is the rows over the groups of the partition and order keys.
// A key without an NDV bounds nothing.
TStatsPtr ComputeWindowStats(const NQumir::TIntrusivePtr<TWindowOperator>& window) {
    const auto& inputStats = window->Input()->Stats_;
    auto stats = std::make_shared<TStats>(*inputStats);
    if (const auto& top = window->TopK()) {
        const double rows = static_cast<double>(inputStats->RowCount);
        std::vector<TGroupKey> keys;
        for (const auto& key : window->PartitionKeys()) {
            AddGroupKey(keys, {key});
        }
        const double partitions = CountGroups(
            window->Input(), keys, std::numeric_limits<double>::infinity());
        double peers = 1.0;
        if (top->Func == "rank") {
            for (const auto& key : window->OrderKeys()) {
                AddGroupKey(keys, {key.Column});
            }
            peers = rows / CountGroups(window->Input(), std::move(keys), 1.0);
        }
        const double kept = std::max(1.0, static_cast<double>(top->K) - 1.0 + peers);
        stats = BoundRows(*inputStats, static_cast<uint64_t>(std::min(rows, partitions * kept)));
    }
    auto keys = KeyColumns(window->OrderKeys());
    keys.insert(keys.end(), window->PartitionKeys().begin(), window->PartitionKeys().end());
    stats->Cost += SortWork(window, window->Input(), keys);
    return stats;
}

// The rule of each operator; its inputs have estimates.
TStatsPtr ComputeStatsFor(TOperatorPtr op, TConstEvaluator& evaluator) {
    if (auto source = TMaybeOp<TSourceOperator>(op)) {
        return ComputeSourceStats(source.Cast());
    }
    if (auto maybeRef = TMaybeOp<TCteRef>(op)) {
        const auto def = maybeRef.Cast()->Def();
        return CteStats(def->Plan, def->Id);
    }
    if (auto maybeConsumer = TMaybeOp<TCteConsumer>(op)) {
        const auto consumer = maybeConsumer.Cast();
        return CteStats(consumer->Materialization()->Plan, consumer->Def()->Id);
    }
    if (TMaybeOp<TOneRowOperator>(op)) {
        auto stats = std::make_shared<TStats>();
        stats->RowCount = 1;
        stats->Cost = 1.0;
        return stats;
    }
    if (auto maybeUnion = TMaybeOp<TUnionAllOperator>(op)) {
        return ComputeUnionStats(maybeUnion.Cast());
    }

    if (auto maybeFilter = TMaybeOp<TFilterOperator>(op)) {
        return ComputeFilterStats(maybeFilter.Cast(), evaluator);
    }
    if (auto maybeProject = TMaybeOp<TProjectOperator>(op)) {
        return ComputeProjectStats(maybeProject.Cast());
    }
    if (auto maybeJoin = TMaybeOp<TJoinOperator>(op)) {
        return ComputeJoinStats(maybeJoin.Cast(), evaluator);
    }
    if (auto maybeAggregate = TMaybeOp<TAggregateOperator>(op)) {
        return ComputeAggregateStats(maybeAggregate.Cast());
    }
    if (auto maybeHop = TMaybeOp<THopOperator>(op)) {
        return ComputeHopStats(maybeHop.Cast());
    }
    if (auto maybeSort = TMaybeOp<TSortOperator>(op)) {
        return ComputeSortStats(maybeSort.Cast());
    }
    if (auto maybeTop = TMaybeOp<TTopSortOperator>(op)) {
        return ComputeTopSortStats(maybeTop.Cast());
    }
    if (auto maybeLimit = TMaybeOp<TLimitOperator>(op)) {
        return ComputeLimitStats(maybeLimit.Cast());
    }
    if (auto maybeSkip = TMaybeOp<TSkipOperator>(op)) {
        return ComputeSkipStats(maybeSkip.Cast());
    }
    if (auto maybeWindow = TMaybeOp<TWindowOperator>(op)) {
        return ComputeWindowStats(maybeWindow.Cast());
    }
    if (auto maybeLate = TMaybeOp<TLateMaterializeOperator>(op)) {
        return maybeLate.Cast()->Input()->Stats_;
    }
    // Without its estimate the operators above would silently lose theirs.
    throw std::logic_error("EstimateStats: unsupported operator: " + std::string(op->RelName()));
}

} // namespace

TGroupCount EstimateGroups(const TOperatorPtr& input, const std::vector<std::string>& keys) {
    std::vector<TGroupKey> groupKeys;
    for (const auto& key : keys) {
        AddGroupKey(groupKeys, {key});
    }
    return {
        .Known = CountGroups(input, groupKeys, 1.0),
        .Guessed = CountGroups(input, groupKeys, UnknownNdv)};
}

TStatsPtr EstimateJoinStats(
    const NQumir::TIntrusivePtr<TJoinOperator>& join,
    TConstEvaluator& evaluator,
    const std::unordered_set<std::string>* columns)
{
    return ComputeJoinStats(join, evaluator, columns);
}

uint64_t EstimateInnerJoinRows(
    const TOperatorPtr& left,
    const TOperatorPtr& right,
    const std::vector<TJoinKey>& keys,
    const TExprPtr& residual,
    TConstEvaluator& evaluator)
{
    return JoinRows(left, right, keys, EJoinType::Inner, residual, {}, evaluator);
}

TStatsPtr EstimateStats(TOperatorPtr op, TConstEvaluator& evaluator) {
    bool known = true;
    for (const auto& input : op->Inputs()) {
        known &= EstimateStats(input, evaluator) != nullptr;
    }
    auto stats = known
        ? ComputeStatsFor(op, evaluator)
        : nullptr;
    if (stats && op->AtMostOneRow) {
        stats = BoundRows(*stats, 1);
    }
    return op->Stats_ = std::move(stats);
}

} // namespace NQdb
