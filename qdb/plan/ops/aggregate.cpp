#include <qdb/plan/ops/aggregate.h>

#include <qdb/plan/passes/unbound_vars.h>
#include <qdb/plan/types/date.h>
#include <qdb/plan/types/decimal.h>
#include <qdb/plan/types/dict_string.h>
#include <qdb/plan/types/nullable.h>
#include <qdb/plan/types/type_text.h>

#include <qumir/error.h>
#include <qumir/parser/ast.h>
#include <qumir/parser/core/lexer.h>
#include <qumir/parser/core/parser.h>
#include <qumir/parser/core/printer.h>
#include <qumir/parser/type.h>

#include <sstream>

namespace NQdb {

using namespace NQumir::NAst;

TTypePtr AggregateResultType(NQumir::NAst::TTypeFactory& types, const std::string& func, const TTypePtr& argType) {
    if (func == "count") {
        return types.MakeInteger(); // i64
    }
    if (argType) {
        // Nullable must be unwrapped before the integer check, else a nullable
        // integer arg falls through and the i32-width output is read against the
        // reducer's i64 state buffer (every other output element reads a high 0).
        const bool nullable = IsNullableType(argType);
        auto inner = nullable ? UnwrapNullableType(argType) : argType;
        if (IsDateType(inner) && (func == "min" || func == "max")) {
            TTypePtr dateType = MakeDateType(types, TIntegerType::I64);
            return nullable ? MakeNullableType(types, std::move(dateType)) : dateType;
        }
        if (IsTemporalType(inner) && (func == "sum" || func == "avg")) {
            throw NQumir::TError("function " + func + "(" + SqlTypeName(inner) + ") does not exist");
        }
        if (inner && inner->Kind == TIntegerType::TypeId) {
            // i64 state for every integer aggregate, incl. min/max over narrow ints.
            TTypePtr i64Type = types.MakeInteger();
            return nullable ? MakeNullableType(types, std::move(i64Type)) : i64Type;
        }
        // A sum needs more digits than any of its terms: it keeps the scale and takes
        // the widest precision, as in DuckDB.
        if (auto decimal = DecimalSpecOfValueType(inner); decimal && func == "sum") {
            auto sumType = MakeDecimalType(types, {.Precision = MaxDecimalPrecision, .Scale = decimal->Scale});
            return nullable ? MakeNullableType(types, std::move(sumType)) : sumType;
        }
    }
    // A float argument feeds the f64 reducer state whatever its width.
    if (argType) {
        const bool nullable = IsNullableType(argType);
        auto inner = nullable ? UnwrapNullableType(argType) : argType;
        if (inner && TMaybeType<TFloatType>(inner)) {
            TTypePtr f64Type = types.MakeFloat();
            return nullable ? MakeNullableType(types, std::move(f64Type)) : f64Type;
        }
    }
    // Other reducers are not connected yet; preserve the declared type.
    return argType;
}

TTypePtr ComputeAggregateOutputType(
    NQumir::NAst::TTypeFactory& types,
    const TTypePtr& inputSchema,
    const std::vector<std::string>& groupKeys,
    const std::vector<TAggregateSpec>& aggs,
    bool nullableKeys,
    bool global)
{
    auto* inputStruct = static_cast<const TStructType*>(inputSchema);
    std::vector<std::pair<std::string, TTypePtr>> outFields;
    // The kernel emits the grouping-set id as the leading key so masked-NULL and
    // real-NULL groups stay distinct; downstream references keys by name.
    if (nullableKeys) {
        outFields.emplace_back(TAggregateOperator::GroupingIdColumn, types.MakeInteger(TIntegerType::I32));
    }
    // A dictionary code column groups and aggregates as the strings it stands for.
    auto sqlType = [&](const std::string& name) {
        auto type = FieldType(inputStruct, name);
        return type ? SqlValueType(types, type) : type;
    };
    for (const auto& key : groupKeys) {
        auto type = sqlType(key);
        if (nullableKeys && type && !IsNullableType(type)) {
            type = MakeNullableType(types, std::move(type));
        }
        outFields.emplace_back(key, std::move(type));
    }
    for (const auto& agg : aggs) {
        TTypePtr argType = nullptr;
        if (agg.Arg) {
            if (auto ident = TMaybeNode<TIdentExpr>(agg.Arg)) {
                argType = sqlType(ident.Cast()->Name);
            }
        }
        auto resultType = AggregateResultType(types, agg.Func, argType);
        if (global && agg.Func != "count" && !agg.EmptyIsZero &&
            resultType && !IsNullableType(resultType))
        {
            resultType = MakeNullableType(types, std::move(resultType));
        }
        outFields.emplace_back(agg.Name, std::move(resultType));
    }
    return types.MakeStruct(std::move(outFields));
}

TAggregateOperator::TAggregateOperator(NQumir::NAst::TTypeFactory& types, TOperatorPtr input, std::vector<std::string> groupKeys,
    std::vector<TAggregateSpec> aggs, bool global)
    : TOperatorBase({std::move(input)})
    , GroupKeys_(std::move(groupKeys))
    , Aggs_(std::move(aggs))
    , Global_(global)
{
    auto inputSchema = Input()->OutputColumns();
    Type = types.MakeFunction(
        std::vector<TTypePtr>{inputSchema},
        ComputeAggregateOutputType(types, inputSchema, GroupKeys_, Aggs_, !GroupingSets_.empty(), !EmptyInputGroups().empty()));
}

std::vector<int64_t> TAggregateOperator::EmptyInputGroups() const {
    std::vector<int64_t> groups;
    if (GroupingSets_.empty()) {
        if (Global_) {
            groups.push_back(0);
        }
        return groups;
    }
    for (size_t id = 0; id < GroupingSets_.size(); ++id) {
        if (GroupingSets_[id].empty()) {
            groups.push_back(static_cast<int64_t>(id));
        }
    }
    return groups;
}

std::vector<TColumnReference> TAggregateOperator::ColumnReferences() const {
    std::vector<TColumnReference> references;
    for (const auto& key : GroupKeys_) {
        references.push_back({.Name = key});
    }
    for (const auto& agg : Aggs_) {
        AppendColumnReferences(references, agg.Arg);
    }
    return references;
}

const std::string TAggregateOperator::ToString() const {
    std::string s = "(rel aggregate " + Input()->ToString();
    s += " (keys";
    for (const auto& key : GroupKeys_) {
        s += " " + key;
    }
    s += ")";
    for (const auto& agg : Aggs_) {
        s += " (agg " + agg.Name + " " + agg.Func;
        if (agg.Arg) {
            s += " " + NQumir::NAst::NCore::PrintAst(agg.Arg);
        }
        s += ")";
    }
    return s + ")";
}

std::expected<TOperatorPtr, NQumir::TError>
MakeAggregate(NQumir::NAst::TTypeFactory& types, TOperatorPtr input, std::vector<std::string> groupKeys,
    std::vector<std::tuple<std::string, std::string, std::string>> aggs)
{
    std::vector<TAggregateSpec> specs;
    specs.reserve(aggs.size());
    for (auto& [name, func, exprStr] : aggs) {
        TExprPtr arg;
        if (!exprStr.empty()) {
            std::istringstream ss(exprStr);
            NQumir::NAst::NCore::TTokenStream tokens(ss);
            NQumir::NAst::NCore::TParser parser(types);
            auto parsed = parser.Parse(tokens);
            if (!parsed) {
                return std::unexpected(parsed.error());
            }
            arg = std::move(*parsed);
        }
        specs.push_back({std::move(name), std::move(func), std::move(arg)});
    }
    return NQumir::MakeIntrusive<TAggregateOperator>(types, std::move(input), std::move(groupKeys), std::move(specs));
}

} // namespace NQdb
