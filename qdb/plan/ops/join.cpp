#include <qdb/plan/ops/join.h>

#include <qdb/plan/passes/unbound_vars.h>
#include <qdb/plan/types/nullable.h>

#include <qumir/parser/core/lexer.h>
#include <qumir/parser/core/parser.h>
#include <qumir/parser/core/printer.h>
#include <qumir/parser/type.h>

#include <sstream>
#include <unordered_set>

namespace NQdb {

using namespace NQumir::NAst;

namespace {

using TFields = std::vector<std::pair<std::string, TTypePtr>>;

TFields CopyFields(const TStructType* s) {
    TFields out;
    if (s) {
        out.assign(s->Fields.begin(), s->Fields.end());
    }
    return out;
}

TFields NullableFields(NQumir::NAst::TTypeFactory& types, const TStructType* s) {
    TFields out;
    if (s) {
        for (const auto& [name, type] : s->Fields) {
            out.emplace_back(name,
                IsNullableType(type) ? type : MakeNullableType(types, type));
        }
    }
    return out;
}

} // namespace

std::string_view JoinTypeName(EJoinType type) {
    switch (type) {
        case EJoinType::Inner: return "inner";
        case EJoinType::Left: return "left";
        case EJoinType::Right: return "right";
        case EJoinType::Full: return "full";
        case EJoinType::LeftSemi: return "left_semi";
        case EJoinType::RightSemi: return "right_semi";
        case EJoinType::LeftAnti: return "left_anti";
        case EJoinType::RightAnti: return "right_anti";
        case EJoinType::LeftMark: return "left_mark";
    }
    return "inner";
}

std::string_view JoinFilterSideName(EJoinFilterSide side) {
    switch (side) {
        case EJoinFilterSide::Left: return "left";
        case EJoinFilterSide::Right: return "right";
    }
    return "right";
}

std::optional<EJoinFilterSide> ParseJoinFilterSide(std::string_view name) {
    if (name == "left")  return EJoinFilterSide::Left;
    if (name == "right") return EJoinFilterSide::Right;
    return std::nullopt;
}

std::optional<EJoinType> ParseJoinType(std::string_view name) {
    if (name == "inner") return EJoinType::Inner;
    if (name == "left") return EJoinType::Left;
    if (name == "right") return EJoinType::Right;
    if (name == "full") return EJoinType::Full;
    if (name == "left_semi") return EJoinType::LeftSemi;
    if (name == "right_semi") return EJoinType::RightSemi;
    if (name == "left_anti") return EJoinType::LeftAnti;
    if (name == "right_anti") return EJoinType::RightAnti;
    if (name == "left_mark") return EJoinType::LeftMark;
    return std::nullopt;
}

bool PreservesLeftInput(EJoinType type) {
    return type == EJoinType::Inner || type == EJoinType::Left
        || type == EJoinType::LeftSemi || type == EJoinType::LeftAnti;
}

bool PreservesRightInput(EJoinType type) {
    return type == EJoinType::Inner || type == EJoinType::Right
        || type == EJoinType::RightSemi || type == EJoinType::RightAnti;
}

std::expected<TTypePtr, NQumir::TError> ComputeJoinOutputType(
    NQumir::NAst::TTypeFactory& types,
    const TTypePtr& left, const TTypePtr& right, EJoinType type)
{
    auto* leftStruct = static_cast<const TStructType*>(left);
    auto* rightStruct = static_cast<const TStructType*>(right);

    // SEMI / ANTI keep only the preserved side's columns (nullability intact).
    switch (type) {
        case EJoinType::LeftSemi:
        case EJoinType::LeftAnti:
            return types.MakeStruct(CopyFields(leftStruct));
        case EJoinType::RightSemi:
        case EJoinType::RightAnti:
            return types.MakeStruct(CopyFields(rightStruct));
        case EJoinType::LeftMark:
            return std::unexpected(NQumir::TError(
                "left_mark join output is not supported in plans yet"));
        default:
            break;
    }

    // INNER/OUTER: both sides contribute. NULL-padded side becomes nullable.
    TFields leftFields = (type == EJoinType::Right || type == EJoinType::Full)
        ? NullableFields(types, leftStruct)
        : CopyFields(leftStruct);
    TFields rightFields = (type == EJoinType::Left || type == EJoinType::Full)
        ? NullableFields(types, rightStruct)
        : CopyFields(rightStruct);

    std::unordered_set<std::string> seen;
    TFields out;
    out.reserve(leftFields.size() + rightFields.size());
    for (auto& field : leftFields) {
        seen.insert(field.first);
        out.push_back(std::move(field));
    }
    for (auto& field : rightFields) {
        if (seen.contains(field.first)) {
            return std::unexpected(NQumir::TError(
                "join output column name '" + field.first +
                "' appears on both sides; aliasing is not supported"));
        }
        out.push_back(std::move(field));
    }
    return types.MakeStruct(std::move(out));
}

TJoinOperator::TJoinOperator(NQumir::NAst::TTypeFactory& types, TOperatorPtr left, TOperatorPtr right,
    std::vector<TJoinKey> keys, EJoinType type, TExprPtr filter)
    : TOperatorBase({std::move(left), std::move(right)})
    , Keys_(std::move(keys))
    , Type_(type)
    , Filter_(std::move(filter))
{
    auto leftSchema = Left()->OutputColumns();
    auto rightSchema = Right()->OutputColumns();
    auto output = ComputeJoinOutputType(types, leftSchema, rightSchema, Type_);
    // Callers go through MakeJoin, which validates before construction; on the
    // unvalidated path leave the output type null rather than throwing.
    Type = types.MakeFunction(
        std::vector<TTypePtr>{leftSchema, rightSchema},
        output ? *output : nullptr);
}

std::vector<TColumnReference> TJoinOperator::ColumnReferences() const {
    std::vector<TColumnReference> references;
    // Both sides' key columns are referenced regardless of which columns the
    // join emits (matching always needs both keys).
    for (const auto& key : Keys_) {
        references.push_back({.Name = key.Left});
        references.push_back({.Name = key.Right});
    }
    AppendColumnReferences(references, Filter_);
    return references;
}

std::unordered_set<std::string> TJoinOperator::RequiredColumnsForChild(
    size_t childIdx, const std::unordered_set<std::string>& needed) const
{
    const auto& side = (childIdx == 0) ? Left() : Right();
    auto&& sideStruct = side->OutputColumns();
    std::unordered_set<std::string> sideCols;
    if (sideStruct) {
        for (const auto& [name, _] : sideStruct->Fields) {
            sideCols.insert(name);
        }
    }

    std::unordered_set<std::string> required;
    // This side's key columns are always needed for matching.
    for (const auto& key : Keys_) {
        required.insert(childIdx == 0 ? key.Left : key.Right);
    }
    // Residual filter vars that belong to this side.
    if (Filter_) {
        for (const auto& var : FindUnboundVars(Filter_)) {
            if (sideCols.contains(var)) {
                required.insert(var);
            }
        }
    }
    // Parent-required columns that belong to this side.
    for (const auto& var : needed) {
        if (sideCols.contains(var)) {
            required.insert(var);
        }
    }
    return required;
}

const std::string TJoinOperator::ToString() const {
    using namespace NQumir::NAst::NCore;
    std::string s = "(rel join " + Left()->ToString() + " " + Right()->ToString() + " (";
    for (size_t i = 0; i < Keys_.size(); ++i) {
        if (i != 0) {
            s += " ";
        }
        s += "(" + Keys_[i].Left + " " + Keys_[i].Right;
        if (Keys_[i].NullsEqual) {
            s += " nulls_equal";
        }
        s += ")";
    }
    s += ")";
    s += " (" + std::string(JoinTypeName(Type_)) + ")";
    if (Filter_) {
        s += " (residual " + PrintAst(Filter_) + ")";
    }
    if (RuntimeFilter_) {
        s += " (emit-filter " + std::to_string(RuntimeFilter_->Id) + " "
            + std::string(JoinFilterSideName(RuntimeFilter_->BuildSide)) + ")";
    }
    return s + ")";
}

std::expected<TOperatorPtr, NQumir::TError>
MakeJoin(NQumir::NAst::TTypeFactory& types, TOperatorPtr left, TOperatorPtr right,
    std::vector<TJoinKey> keys, EJoinType type, TExprPtr filter)
{
    if (keys.empty() && type != EJoinType::Inner) {
        return std::unexpected(NQumir::TError("cross join (empty keys) only supports inner type"));
    }

    // Validate the output schema (duplicate column names) before constructing.
    auto output = ComputeJoinOutputType(
        types, left->OutputColumns(), right->OutputColumns(), type);
    if (!output) {
        return std::unexpected(output.error());
    }

    return NQumir::MakeIntrusive<TJoinOperator>(types, std::move(left), std::move(right),
        std::move(keys), type, std::move(filter));
}

std::expected<TOperatorPtr, NQumir::TError>
MakeJoin(NQumir::NAst::TTypeFactory& types, TOperatorPtr left, TOperatorPtr right,
    std::vector<std::pair<std::string, std::string>> keys,
    EJoinType type, const std::string& filter)
{
    std::vector<TJoinKey> joinKeys;
    joinKeys.reserve(keys.size());
    for (auto& [l, r] : keys) {
        joinKeys.push_back({std::move(l), std::move(r)});
    }

    TExprPtr filterExpr;
    if (!filter.empty()) {
        std::istringstream ss(filter);
        NQumir::NAst::NCore::TTokenStream tokens(ss);
        NQumir::NAst::NCore::TParser parser(types);
        auto parsed = parser.Parse(tokens);
        if (!parsed) {
            return std::unexpected(parsed.error());
        }
        filterExpr = std::move(*parsed);
    }

    return MakeJoin(types, std::move(left), std::move(right),
        std::move(joinKeys), type, std::move(filterExpr));
}

} // namespace NQdb
