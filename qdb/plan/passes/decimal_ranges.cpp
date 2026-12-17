#include <qdb/plan/passes/decimal_ranges.h>
#include <qdb/plan/ops/aggregate.h>
#include <qdb/plan/ops/cte_ref.h>
#include <qdb/plan/ops/project.h>
#include <qdb/plan/ops/source.h>
#include <qdb/plan/ops/union.h>

#include <algorithm>
#include <map>
#include <memory>
#include <string>
#include <utility>

namespace NQdb {

namespace {

using TColumnKey = std::pair<const IOperator*, std::string>;
// A column met again, as in a chain of CTEs that each unite the previous one with
// itself, is not walked again; one still being walked has no range.
using TColumnRanges = std::map<TColumnKey, std::optional<TDecimalRange>>;

bool HasColumn(const TOperatorPtr& op, const std::string& column) {
    const auto columns = op->OutputColumns();
    return columns && std::ranges::contains(columns->Fields, column, [](const auto& field) { return field.first; });
}

std::optional<TDecimalRange> ColumnRange(const TOperatorPtr& op, const std::string& column, TColumnRanges& ranges);

std::optional<TDecimalRange> WalkColumnRange(const TOperatorPtr& op, const std::string& column, TColumnRanges& ranges) {
    if (auto source = TMaybeOp<TSourceOperator>(op)) {
        for (const auto& field : source.Cast()->TableSchema().Columns) {
            if (source.Cast()->OutputColumnName(field.Name) == column) {
                return source.Cast()->GetTable()->DecimalRange(field.Name);
            }
        }
        return std::nullopt;
    }
    if (auto project = TMaybeOp<TProjectOperator>(op)) {
        for (const auto& projection : project.Cast()->Projections()) {
            if (projection.Name == column) {
                auto ident = NQumir::NAst::TMaybeNode<NQumir::NAst::TIdentExpr>(projection.Expression);
                return ident ? ColumnRange(project.Cast()->Input(), ident.Cast()->Name, ranges) : std::nullopt;
            }
        }
        return std::nullopt;
    }
    if (TMaybeOp<TUnionAllOperator>(op)) {
        const auto& fields = op->OutputColumns()->Fields;
        const size_t position = std::ranges::find(fields, column, [](const auto& field) { return field.first; })
            - fields.begin();
        std::optional<TDecimalRange> hull;
        for (const auto& input : op->Inputs()) {
            auto range = ColumnRange(input, input->OutputColumns()->Fields[position].first, ranges);
            if (!range) {
                return std::nullopt;
            }
            hull = hull ? DecimalRangeHull(*hull, *range) : *range;
        }
        return hull;
    }
    if (auto cte = TMaybeOp<TCteRef>(op)) {
        return ColumnRange(cte.Cast()->Def()->Plan, column, ranges);
    }
    if (auto aggregate = TMaybeOp<TAggregateOperator>(op)) {
        if (std::ranges::contains(aggregate.Cast()->GroupKeys(), column)) {
            return ColumnRange(aggregate.Cast()->Input(), column, ranges);
        }
        for (const auto& agg : aggregate.Cast()->Aggs()) {
            if (agg.Name != column || (agg.Func != "min" && agg.Func != "max")) {
                continue;
            }
            auto ident = NQumir::NAst::TMaybeNode<NQumir::NAst::TIdentExpr>(agg.Arg);
            return ident ? ColumnRange(aggregate.Cast()->Input(), ident.Cast()->Name, ranges) : std::nullopt;
        }
        return std::nullopt;
    }
    // Joins, filters, sorts, limits and windows keep the values of an input column.
    for (const auto& input : op->Inputs()) {
        if (HasColumn(input, column)) {
            return ColumnRange(input, column, ranges);
        }
    }
    return std::nullopt;
}

std::optional<TDecimalRange> ColumnRange(const TOperatorPtr& op, const std::string& column, TColumnRanges& ranges) {
    TColumnKey key{op.Get(), column};
    if (auto it = ranges.find(key); it != ranges.end()) {
        return it->second;
    }
    ranges.emplace(key, std::nullopt);
    auto range = WalkColumnRange(op, column, ranges);
    ranges[key] = range;
    return range;
}

} // namespace

NKernel::TAnnotationContext KernelInputContext(const NKernel::TAnnotationContext& context, const TOperatorPtr& input) {
    auto result = context;
    result.DecimalRange = [input, ranges = std::make_shared<TColumnRanges>()](const std::string& column) {
        return ColumnRange(input, column, *ranges);
    };
    return result;
}

} // namespace NQdb
