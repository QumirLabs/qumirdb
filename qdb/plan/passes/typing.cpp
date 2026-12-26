#include <qdb/plan/passes/typing.h>
#include <qdb/plan/passes/const_fold.h>

#include <qdb/plan/internal_names.h>
#include <qdb/plan/ops/aggregate.h>
#include <qdb/plan/ops/filter.h>
#include <qdb/plan/ops/join.h>
#include <qdb/plan/ops/late_materialize.h>
#include <qdb/plan/ops/limit.h>
#include <qdb/plan/ops/project.h>
#include <qdb/plan/ops/sort.h>
#include <qdb/plan/ops/source.h>
#include <qdb/plan/ops/cte_ref.h>
#include <qdb/plan/ops/union.h>
#include <qdb/plan/ops/window.h>
#include <qdb/plan/ops/hop.h>
#include <qdb/plan/types/date.h>
#include <qdb/plan/types/nullable.h>
#include <qdb/plan/types/decimal.h>
#include <qdb/plan/types/type_text.h>
#include <qdb/kernel/annotate_type.h>

#include <qumir/error.h>
#include <qumir/parser/core/printer.h>
#include <qumir/parser/type.h>

#include <algorithm>
#include <functional>
#include <limits>
#include <optional>
#include <set>
#include <span>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <unordered_set>

namespace NQdb {

using namespace NQumir::NAst;
using namespace NQumir::NAst::NLiterals;

namespace {

bool IsIntType(const TTypePtr& t) {
    return static_cast<bool>(MaybeIntegerType(t));
}
bool IsFloatType(const TTypePtr& t) {
    return static_cast<bool>(TMaybeType<TFloatType>(t));
}

// Narrowest integer type holding both operands, as in DuckDB: the wider of two
// integers of one signedness, and for mixed signedness the signed type wider than
// the unsigned operand (UINTEGER with INTEGER gives BIGINT). nullptr when no
// 128-bit-or-narrower type holds both.
TTypePtr UnifyIntegers(NQumir::NAst::TTypeFactory& types, const TIntegerType& a, const TIntegerType& b) {
    using EKind = TIntegerType::EKind;
    if (a.IsSigned() == b.IsSigned()) {
        return types.MakeInteger(a.BitWidth() >= b.BitWidth() ? a.Width : b.Width);
    }
    const auto& sig = a.IsSigned() ? a : b;
    const auto& uns = a.IsSigned() ? b : a;
    if (sig.BitWidth() > uns.BitWidth()) {
        return types.MakeInteger(sig.Width);
    }
    switch (uns.BitWidth()) {
        case 8: return types.MakeInteger(EKind::I16);
        case 16: return types.MakeInteger(EKind::I32);
        case 32: return types.MakeInteger(EKind::I64);
        case 64: return types.MakeInteger(EKind::I128);
        default: return nullptr;
    }
}

// Common numeric type for a UNION column across branches: any decimal -> decimal
// (scale = max branch scale, precision widened to 38 to avoid overflow when a float/int
// branch is cast in); else two floats -> the wider (REAL with DOUBLE is DOUBLE), a float with
// an integer -> the float, as in PostgreSQL; else the wider integer. Returns nullptr if the
// base types are not a compatible numeric mix (caller reports the mismatch).
TTypePtr UnifyUnionBase(NQumir::NAst::TTypeFactory& types, const TTypePtr& a, const TTypePtr& b) {
    if (!a || !b) {
        return nullptr;
    }
    if (IsTemporalType(a) || IsTemporalType(b)) {
        return TemporalTypesMatch(a, b) ? a : nullptr;
    }
    if (a == b) {
        return a;
    }
    auto da = DecimalSpecOfValueType(a);
    auto db = DecimalSpecOfValueType(b);
    const bool numA = da || IsFloatType(a) || IsIntType(a);
    const bool numB = db || IsFloatType(b) || IsIntType(b);
    if (!numA || !numB) return nullptr;
    if (da || db) {
        int32_t scale = std::max(da ? da->Scale : 0, db ? db->Scale : 0);
        return MakeDecimalType(types, {MaxDecimalPrecision, scale});
    }
    if (IsFloatType(a) && IsFloatType(b)) {
        const int aBits = TMaybeType<TFloatType>(a).Cast()->BitWidth();
        return aBits >= TMaybeType<TFloatType>(b).Cast()->BitWidth() ? a : b;
    }
    if (IsFloatType(a) || IsFloatType(b)) return IsFloatType(a) ? a : b;
    return UnifyIntegers(types, *MaybeIntegerType(a).Cast(), *MaybeIntegerType(b).Cast());
}

// Unify two UNION column types (nullability + numeric base). nullptr -> incompatible.
TTypePtr UnifyUnionColumn(NQumir::NAst::TTypeFactory& types, const TTypePtr& a, const TTypePtr& b) {
    auto base = UnifyUnionBase(types, UnwrapNullableType(a), UnwrapNullableType(b));
    if (!base) return nullptr;
    return (IsNullableType(a) || IsNullableType(b))
        ? MakeNullableType(types, base) : base;
}

// An operator reads only columns its inputs produce. Kernel type inference types
// any other name like a bare NULL, so a misspelled column would silently change
// the result (a comparison over it is NULL, coalesce() picks its fallback) instead
// of failing the query. Checked before the operator itself is typed, so the
// unknown name is reported rather than a type inference failure it causes.
void RequireInputColumns(const TOperatorPtr& op) {
    std::unordered_set<std::string> available;
    std::unordered_map<std::string, size_t> bareNameCounts;
    for (const auto& input : op->Inputs()) {
        for (const auto& [name, _] : input->OutputColumns()->Fields) {
            available.insert(name);
            ++bareNameCounts[BareColumnName(name)];
        }
    }
    for (const auto& reference : op->ColumnReferences()) {
        if (available.contains(reference.Name)) {
            continue;
        }
        // QualifyColumns leaves a bare name unresolved when it matches several
        // qualified columns, as in a self-join.
        const auto bare = bareNameCounts.find(reference.Name);
        const bool ambiguous = reference.Name.find('.') == std::string::npos
            && bare != bareNameCounts.end()
            && bare->second > 1;
        const auto message = (ambiguous)
            ? "ambiguous input column: " + PrintableName(reference.Name)
            : "unknown input column: " + PrintableName(reference.Name);
        // Planner-generated identifiers carry no source location.
        if (reference.Ident && reference.Ident->Location.Line > 0) {
            throw NQumir::TError(reference.Ident->Location, message);
        }
        throw NQumir::TError(message);
    }
}

// A join filter reads the columns of both inputs.
const TStructType* JoinFilterSchema(NQumir::NAst::TTypeFactory& types, const TJoinOperator& join) {
    auto fields = join.Left()->OutputColumns()->Fields;
    const auto& right = join.Right()->OutputColumns()->Fields;
    fields.insert(fields.end(), right.begin(), right.end());
    return types.MakeStruct(std::move(fields));
}

TTypePtr ColumnType(const TOperatorPtr& input, const std::string& column) {
    for (const auto& [name, type] : static_cast<const TStructType*>(input->OutputColumns())->Fields) {
        if (name == column) {
            return type;
        }
    }
    return nullptr;
}

using TVisitedColumns = std::set<std::pair<const IOperator*, std::string>>;

// Calls `visit` with each expression that computes `column` in the rows of `op`, one per
// UNION ALL branch, through the renaming projections and the operators that pass an input
// column on; with null where no projection computes it. Stops, returning false, as soon as
// `visit` does. A column met again, as in a chain of CTEs that each unite the previous one
// with itself, is not walked again: its definitions were visited and passed.
bool VisitDefinitions(
    const TOperatorPtr& op,
    const std::string& column,
    const std::function<bool(const TExprPtr&)>& visit,
    TVisitedColumns& visited)
{
    if (!visited.emplace(op.Get(), column).second) {
        return true;
    }
    if (auto project = TMaybeOp<TProjectOperator>(op)) {
        for (const auto& projection : project.Cast()->Projections()) {
            if (projection.Name != column) {
                continue;
            }
            auto ident = TMaybeNode<TIdentExpr>(projection.Expression);
            return ident
                ? VisitDefinitions(project.Cast()->Input(), ident.Cast()->Name, visit, visited)
                : visit(projection.Expression);
        }
    } else if (TMaybeOp<TUnionAllOperator>(op)) {
        const auto& fields = op->OutputColumns()->Fields;
        const auto position = std::ranges::find(fields, column, [](const auto& field) { return field.first; })
            - fields.begin();
        return std::ranges::all_of(op->Inputs(), [&](const TOperatorPtr& input) {
            return VisitDefinitions(input, input->OutputColumns()->Fields[position].first, visit, visited);
        });
    } else if (auto cte = TMaybeOp<TCteRef>(op)) {
        return VisitDefinitions(cte.Cast()->Def()->Plan, column, visit, visited);
    } else if (auto aggregate = TMaybeOp<TAggregateOperator>(op);
        !aggregate || std::ranges::contains(aggregate.Cast()->GroupKeys(), column))
    {
        // Joins, filters, sorts, limits, windows and group keys keep the name of an input column.
        for (const auto& input : op->Inputs()) {
            if (ColumnType(input, column)) {
                return VisitDefinitions(input, column, visit, visited);
            }
        }
    }
    return visit(nullptr);
}

// The expression that computes `column` in the rows of `op`, or null: also for a column
// of a UNION ALL whose branches compute it apart.
TExprPtr DefiningExpression(const TOperatorPtr& op, const std::string& column) {
    std::vector<TExprPtr> definitions;
    TVisitedColumns visited;
    VisitDefinitions(op, column, [&](const TExprPtr& definition) {
        definitions.push_back(definition);
        return definitions.size() == 1;
    }, visited);
    return definitions.size() == 1 ? definitions.front() : nullptr;
}

// Which output columns of a UNION branch are untyped NULLs: a projected expression that
// derives from bare NULLs only (see NKernel::IsUntypedNullValue).
std::vector<bool> UntypedNullColumns(
    NQumir::NAst::TTypeFactory& types,
    const TOperatorPtr& branch,
    const NKernel::TAnnotationContext& context)
{
    auto schema = branch->OutputColumns();
    std::vector<bool> result(schema ? schema->Fields.size() : 0, false);
    auto proj = TMaybeOp<TProjectOperator>(branch);
    if (!proj || proj.Cast()->Projections().size() != result.size()) {
        return result;
    }
    auto input = proj.Cast()->Input()->OutputColumns();
    for (size_t i = 0; input && i < result.size(); ++i) {
        const auto& expr = proj.Cast()->Projections()[i].Expression;
        result[i] = !TMaybeNode<TIdentExpr>(expr)
            && NKernel::IsUntypedNullValue(types, expr, *input, context);
    }
    return result;
}

// Types the subtree bottom-up and returns whether all of it is typed. A join
// whose sides output the same column name, as two unaliased derived tables can,
// stays untyped: column pruning may still drop the colliding columns, and building
// the execution plan reports the collision otherwise. The operators above such a
// join are typed against incomplete schemas, so their references are not checked
// until then.
bool AnnotateSubtree(
    NQumir::NAst::TTypeFactory& types,
    const TOperatorPtr& root,
    const NKernel::TAnnotationContext& context)
{
    bool typed = true;
    for (const auto& input : root->Inputs()) {
        typed = AnnotateSubtree(types, input, context) && typed;
    }
    if (typed) {
        RequireInputColumns(root);
    }
    AnnotateOperatorType(types, root, context);
    return typed && root->OutputColumns();
}

} // namespace

bool IsNullColumn(const TOperatorPtr& input, const std::string& column) {
    TVisitedColumns visited;
    return VisitDefinitions(input, column, [](const TExprPtr& definition) {
        return definition && NKernel::IsNullOnly(definition);
    }, visited);
}

NKernel::TAnnotationContext InputContext(const NKernel::TAnnotationContext& context, const TOperatorPtr& input) {
    auto result = context;
    result.IsNullColumn = [input](const std::string& column) {
        return IsNullColumn(input, column);
    };
    return result;
}

void AnnotateTypes(
    NQumir::NAst::TTypeFactory& types,
    const TOperatorPtr& root,
    const NKernel::TAnnotationContext& context)
{
    AnnotateSubtree(types, root, context);
}

void AnnotateOperatorType(
    NQumir::NAst::TTypeFactory& types,
    const TOperatorPtr& root,
    const NKernel::TAnnotationContext& context)
{
    if (auto maybe = TMaybeOp<TSourceOperator>(root)) {
        auto src = maybe.Cast();
        // If QualifyColumns has already set a qualified schema, keep it.
        if (!src->GetAlias().empty()) {
            // EnableRowId updates the already-qualified source type eagerly.
            return;
        }
        root->Type = types.MakeFunction(
            std::vector<TTypePtr>{},
            StructTypeFromSchema(types, src->TableSchema()));
        if (src->EmitsRowId()) {
            src->EnableRowId(types);
        }
        return;
    }

    if (auto maybe = TMaybeOp<TCteRef>(root)) {
        // Re-derive from the definition, whose schema may have shifted while it
        // was optimized (e.g. set-op branch coercion).
        root->Type = types.MakeFunction(
            std::vector<TTypePtr>{}, maybe.Cast()->Def()->OutputType);
        return;
    }

    if (auto maybe = TMaybeOp<TFilterOperator>(root)) {
        auto schema = maybe.Cast()->Input()->OutputColumns();
        // Typing the predicate reports its operand type errors before a pass moves it.
        if (schema) {
            NKernel::AnnotateExprType(
                types, maybe.Cast()->Predicate(), *schema, InputContext(context, maybe.Cast()->Input()));
        }
        root->Type = types.MakeFunction(
            std::vector<TTypePtr>{schema},
            schema);
        return;
    }

    if (auto maybe = TMaybeOp<TSortOperator>(root)) {
        auto sort = maybe.Cast();
        auto schema = sort->Input()->OutputColumns();
        root->Type = types.MakeFunction(
            std::vector<TTypePtr>{schema},
            schema);
        return;
    }

    if (auto maybe = TMaybeOp<TTopSortOperator>(root)) {
        auto sort = maybe.Cast();
        auto schema = sort->Input()->OutputColumns();
        root->Type = types.MakeFunction(
            std::vector<TTypePtr>{schema},
            schema);
        return;
    }

    if (auto maybe = TMaybeOp<TLimitOperator>(root)) {
        auto schema = maybe.Cast()->Input()->OutputColumns();
        root->Type = types.MakeFunction(
            std::vector<TTypePtr>{schema},
            schema);
        return;
    }

    if (auto maybe = TMaybeOp<THopOperator>(root)) {
        maybe.Cast()->AnnotateType(types);
        return;
    }

    if (auto maybe = TMaybeOp<TLateMaterializeOperator>(root)) {
        auto late = maybe.Cast();
        std::vector<std::pair<std::string, TTypePtr>> fields;
        fields.reserve(late->Columns().size());
        for (const auto& column : late->Columns()) {
            fields.emplace_back(column.OutputName, column.Type);
        }
        root->Type = types.MakeFunction(
            std::vector<TTypePtr>{late->Input()->OutputColumns()},
            types.MakeStruct(std::move(fields)));
        return;
    }

    if (auto maybe = TMaybeOp<TProjectOperator>(root)) {
        auto proj = maybe.Cast();
        auto&& inputStruct = proj->Input()->OutputColumns();
        std::vector<std::pair<std::string, TTypePtr>> outFields;
        if (inputStruct) {
            const auto inputContext = InputContext(context, proj->Input());
            for (auto& spec : proj->MutableProjections()) {
                TTypePtr fieldType = nullptr;
                if (auto ident = TMaybeNode<TIdentExpr>(spec.Expression)) {
                    for (auto& [name, type] : inputStruct->Fields) {
                        if (name == ident.Cast()->Name) { fieldType = type; break; }
                    }
                } else {
                    // Computed column: rule-based SQL type inference (no rewrite).
                    fieldType = NKernel::AnnotateExprType(
                        types, spec.Expression, *inputStruct, inputContext);
                }
                auto structType = TMaybeType<TStructType>(
                    UnwrapNamedValueType(UnwrapNullableType(fieldType)));
                if (structType && IsNullableType(fieldType)) {
                    throw NQumir::TError(spec.Expression->Location,
                        "nullable struct-return projections are not supported");
                }
                if (structType && spec.RejectUnaliasedStructForDistinct) {
                    throw NQumir::TError(spec.Expression->Location,
                        "SELECT DISTINCT over a struct-return projection requires AS (...)");
                }
                auto nextColName = [&] {
                    return "col" + std::to_string(outFields.size());
                };
                if (!structType) {
                    if (!spec.ColumnAliases.empty()) {
                        throw NQumir::TError(spec.Expression->Location,
                            "a column alias list requires a struct-return projection");
                    }
                    if (spec.ImplicitName) {
                        spec.Name = nextColName();
                    }
                    spec.ImplicitName = false;
                    outFields.emplace_back(spec.Name, fieldType);
                    continue;
                }
                if (spec.ColumnAliases.empty() && !spec.ImplicitName) {
                    throw NQumir::TError(spec.Expression->Location,
                        "a struct-return projection cannot use a scalar alias");
                }
                // Preserve the grouped type after OutputColumns is flattened.
                // Scalar expressions keep their original AST type metadata
                // (notably planner-only DECIMAL casts).
                spec.Expression->Type = fieldType;
                const auto structure = structType.Cast();
                const auto& aliases = spec.ColumnAliases;
                if (!aliases.empty() && aliases.size() != structure->Fields.size()) {
                    throw NQumir::TError(spec.Expression->Location,
                        "struct-return projection has "
                        + std::to_string(structure->Fields.size())
                        + " fields but " + std::to_string(aliases.size())
                        + " column aliases were specified");
                }
                spec.Name = aliases.empty() ? nextColName() : aliases.front();
                const auto offset = outFields.size();
                for (size_t i = 0; i < structure->Fields.size(); ++i) {
                    outFields.emplace_back(
                        aliases.empty() ? nextColName() : aliases[i],
                        structure->Fields[i].second);
                }
                if (spec.ColumnAliases.empty()) {
                    for (size_t i = offset; i < outFields.size(); ++i) {
                        spec.ColumnAliases.push_back(outFields[i].first);
                    }
                }
                spec.ImplicitName = false;
            }
        }
        root->Type = types.MakeFunction(
            std::vector<TTypePtr>{proj->Input()->OutputColumns()},
            types.MakeStruct(std::move(outFields)));
        return;
    }

    if (auto maybe = TMaybeOp<TAggregateOperator>(root)) {
        auto agg = maybe.Cast();
        auto inputSchema = agg->Input()->OutputColumns();
        root->Type = types.MakeFunction(
            std::vector<TTypePtr>{inputSchema},
            ComputeAggregateOutputType(types, inputSchema, agg->GroupKeys(), agg->Aggs(),
                !agg->GroupingSets().empty(), !agg->EmptyInputGroups().empty()));
        return;
    }

    if (auto maybe = TMaybeOp<TWindowOperator>(root)) {
        auto window = maybe.Cast();
        auto inputSchema = window->Input()->OutputColumns();
        root->Type = types.MakeFunction(
            std::vector<TTypePtr>{inputSchema},
            ComputeWindowOutputType(types, inputSchema, window->Functions()));
        return;
    }

    if (auto maybe = TMaybeOp<TJoinOperator>(root)) {
        auto join = maybe.Cast();
        auto leftSchema = join->Left()->OutputColumns();
        auto rightSchema = join->Right()->OutputColumns();
        if (join->Filter() && leftSchema && rightSchema) {
            NKernel::AnnotateExprType(
                types, join->Filter(), *JoinFilterSchema(types, *join), InputContext(context, root));
        }
        auto output = ComputeJoinOutputType(types, leftSchema, rightSchema, join->JoinType());
        root->Type = types.MakeFunction(
            std::vector<TTypePtr>{leftSchema, rightSchema},
            output ? *output : nullptr);
        return;
    }

    if (auto maybe = TMaybeOp<TUnionAllOperator>(root)) {
        auto un = maybe.Cast();
        const auto& inputs = un->Inputs();
        std::vector<TTypePtr> paramTypes;
        paramTypes.reserve(inputs.size());
        for (const auto& input : inputs) {
            paramTypes.push_back(input->OutputColumns());
        }
        auto* first = static_cast<const TStructType*>(paramTypes[0]);
        // Unified per-column types (names from the first branch). Numeric branches are
        // promoted to a common type (any decimal -> decimal), and a column is nullable if
        // any branch's is. CoerceSetOpBranches then inserts casts so every branch
        // physically produces this layout (the union just routes branch rowsets).
        // A branch column that is an untyped NULL (`SELECT NULL AS x`) takes its type from the
        // other branches and only makes the column nullable; a column NULL in every branch
        // keeps the first branch's NULL[INTEGER].
        std::vector<std::pair<std::string, TTypePtr>> unified;
        if (first && !first->Fields.empty()) {
            unified = first->Fields;
            std::vector<bool> typed(unified.size(), false);
            std::vector<bool> sawNull(unified.size(), false);
            for (size_t b = 0; b < inputs.size(); ++b) {
                auto* other = static_cast<const TStructType*>(paramTypes[b]);
                // A branch with no resolved schema means an upstream typing failure;
                // let that surface on its own rather than reporting a count mismatch.
                if (!other || other->Fields.empty()) {
                    continue;
                }
                if (first->Fields.size() != other->Fields.size()) {
                    throw NQumir::TError("UNION ALL branches must have the same number of columns");
                }
                const auto nulls = UntypedNullColumns(types, inputs[b], context);
                for (size_t i = 0; i < first->Fields.size(); ++i) {
                    if (nulls[i]) {
                        sawNull[i] = true;
                    } else if (!typed[i]) {
                        unified[i].second = other->Fields[i].second;
                        typed[i] = true;
                    } else if (auto merged = UnifyUnionColumn(types, unified[i].second, other->Fields[i].second)) {
                        unified[i].second = merged;
                    } else {
                        throw NQumir::TError("UNION ALL branch " + std::to_string(b) + " column " + std::to_string(i)
                            + ": types " + SqlTypeName(unified[i].second) + " and " + SqlTypeName(other->Fields[i].second)
                            + " cannot be matched; CAST one of them");
                    }
                }
            }
            for (size_t i = 0; i < unified.size(); ++i) {
                if (typed[i] && sawNull[i] && !IsNullableType(unified[i].second)) {
                    unified[i].second = MakeNullableType(types, unified[i].second);
                }
            }
        }
        auto output = (first && !first->Fields.empty())
            ? types.MakeStruct(std::move(unified))
            : inputs[0]->OutputColumns();
        root->Type = types.MakeFunction(std::move(paramTypes), std::move(output));
        return;
    }
}

// After types are known, wrap each UNION ALL branch whose column types differ from the
// unified output in a projection that casts them, so every branch physically emits the
// same layout (the union operator only routes branch rowsets, it does not coerce).
void CoerceSetOpBranches(NQumir::NAst::TTypeFactory& types, const TOperatorPtr& root, const NKernel::TAnnotationContext& context) {
    for (const auto& input : root->Inputs()) {
        CoerceSetOpBranches(types, input, context);
    }
    auto un = TMaybeOp<TUnionAllOperator>(root);
    if (!un) return;
    auto* fun = static_cast<const TFunctionType*>(root->Type);
    if (!fun) return;
    auto* unified = static_cast<const TStructType*>(fun->ReturnType);
    if (!unified || unified->Fields.empty()) return;

    for (auto& branch : un.Cast()->MutableInputs()) {
        auto branchSchema = branch->OutputColumns();
        auto* bs = static_cast<const TStructType*>(branchSchema);
        if (!bs || bs->Fields.size() != unified->Fields.size()) continue;

        // An untyped-NULL column is cast in the branch's own projection, where the cast
        // makes it the NULL of the unified type; the branch schema still says NULL[INTEGER].
        const auto nulls = UntypedNullColumns(types, branch, context);
        bool needs = false;
        for (size_t i = 0; i < bs->Fields.size(); ++i) {
            const auto& bt = bs->Fields[i].second;
            const auto& ut = unified->Fields[i].second;
            if (!bt || !ut || bt == ut) continue;
            if (nulls[i]) {
                auto& expr = TMaybeOp<TProjectOperator>(branch).Cast()->MutableProjections()[i].Expression;
                expr = NQumir::MakeIntrusive<TCastExpr>(NQumir::TLocation{}, expr, ut);
            } else {
                needs = true;
            }
        }
        if (!needs) continue;

        std::vector<TProjectionSpec> projs;
        projs.reserve(bs->Fields.size());
        for (size_t i = 0; i < bs->Fields.size(); ++i) {
            const std::string& colName = bs->Fields[i].first;
            TExprPtr expr = NQumir::MakeIntrusive<TIdentExpr>(NQumir::TLocation{}, colName);
            const auto& bt = bs->Fields[i].second;
            const auto& ut = unified->Fields[i].second;
            if (!nulls[i] && bt && ut && bt != ut) {
                expr = NQumir::MakeIntrusive<TCastExpr>(NQumir::TLocation{}, expr, ut);
            }
            projs.push_back({.Name = colName, .Expression = std::move(expr)});
        }
        branch = NQumir::MakeIntrusive<TProjectOperator>(types, branch, std::move(projs));
    }
}

namespace {

// Wraps `input` in a projection that passes every column through and adds
// `alias` = CAST(`column` AS `target`), keeping the original column's type for
// the operators above the join.
TOperatorPtr AddCastedKey(
    NQumir::NAst::TTypeFactory& types,
    const TOperatorPtr& input, TExprPtr value, const TTypePtr& target, const std::string& alias)
{
    auto projections = PassThroughProjections(*input->OutputColumns());
    projections.push_back({
        .Name = alias,
        .Expression = NQumir::MakeIntrusive<TCastExpr>(NQumir::TLocation{}, std::move(value), target),
    });
    return NQumir::MakeIntrusive<TProjectOperator>(types, input, std::move(projections));
}

// Decimal digits an integer type needs, so that it fits DECIMAL(digits, 0).
int32_t IntegerDecimalDigits(const TIntegerType& type) {
    switch (type.BitWidth()) {
        case 8: return 3;
        case 16: return 5;
        case 32: return 10;
        case 64: return type.IsSigned() ? 19 : 20;
        default: return MaxDecimalPrecision;
    }
}

// Type both join key sides are cast to so that equal values have equal bytes:
// DOUBLE for a float key against any other number, as PostgreSQL's `=` compares REAL only
// with REAL; the common integer type; or for a decimal key (against a decimal or an
// integer) the decimal with the larger scale and the larger integer part. nullptr when the
// sides already share a type or no common key type exists; throws when the common
// decimal would need more than 38 digits, as a wrapping cast would equate unequal keys.
TTypePtr CommonKeyType(NQumir::NAst::TTypeFactory& types, const TTypePtr& left, const TTypePtr& right) {
    if (left == right) {
        return nullptr;
    }
    const auto isNumber = [](const TTypePtr& type) {
        return IsIntType(type) || IsFloatType(type) || DecimalSpecOfValueType(type);
    };
    if ((IsFloatType(left) || IsFloatType(right)) && isNumber(left) && isNumber(right)) {
        return types.MakeFloat(TFloatType::F64);
    }
    auto leftInt = MaybeIntegerType(left);
    auto rightInt = MaybeIntegerType(right);
    if (leftInt && rightInt) {
        return UnifyIntegers(types, *leftInt.Cast(), *rightInt.Cast());
    }
    const auto asDecimal = [](const TTypePtr& type) -> std::optional<TDecimalSpec> {
        if (auto integer = MaybeIntegerType(type)) {
            return TDecimalSpec{.Precision = IntegerDecimalDigits(*integer.Cast()), .Scale = 0};
        }
        return DecimalSpecOfValueType(type);
    };
    const auto leftSpec = asDecimal(left);
    const auto rightSpec = asDecimal(right);
    if (!leftSpec || !rightSpec) {
        return nullptr;
    }
    const int32_t scale = std::max(leftSpec->Scale, rightSpec->Scale);
    const int32_t integerDigits = std::max(
        leftSpec->Precision - leftSpec->Scale, rightSpec->Precision - rightSpec->Scale);
    if (integerDigits + scale > MaxDecimalPrecision) {
        throw NQumir::TError("join key types " + SqlTypeName(left) + " and " + SqlTypeName(right) +
            " have no common DECIMAL type within " + std::to_string(MaxDecimalPrecision) + " digits");
    }
    return MakeDecimalType(types, {integerDigits + scale, scale});
}

// Both sides of a DATE or TIMESTAMP key take the finer type: a DATE equals a TIMESTAMP
// at that day's midnight UTC, and a DATE key of either width the wider DATE. nullptr when
// the sides share a type or no common type exists (no DATE = INTEGER).
TTypePtr CommonTemporalKeyType(NQumir::NAst::TTypeFactory& types, const TTypePtr& left, const TTypePtr& right) {
    if (left == right) {
        return nullptr;
    }
    const bool leftDate = IsDateType(left);
    const bool rightDate = IsDateType(right);
    if (leftDate && rightDate) {
        const auto* leftDays = DateStorageType(left);
        const auto* rightDays = DateStorageType(right);
        return MakeDateType(types, leftDays->BitWidth() >= rightDays->BitWidth() ? leftDays->Width : rightDays->Width);
    }
    if ((leftDate || IsTimestampType(left)) && (rightDate || IsTimestampType(right))) {
        return MakeTimestampType(types);
    }
    return nullptr;
}

// Key types without a common type, named as the query writes them: a computed key
// column has an internal name.
[[noreturn]] void ThrowIncomparableKeys(
    const TJoinKey& key,
    const TExprPtr& leftDefinition, const TTypePtr& leftType,
    const TExprPtr& rightDefinition, const TTypePtr& rightType)
{
    auto side = [](const TExprPtr& definition, const std::string& column, const TTypePtr& type) {
        return (definition ? NQumir::NAst::NCore::PrintAst(definition) : "'" + column + "'")
            + " is " + SqlTypeName(type);
    };
    const auto message = "join key types incompatible: left " + side(leftDefinition, key.Left, leftType)
        + ", right " + side(rightDefinition, key.Right, rightType);
    const auto& located = leftDefinition ? leftDefinition : rightDefinition;
    if (located) {
        throw NQumir::TError(located->Location, message);
    }
    throw NQumir::TError(message);
}

// `aliasCounter` spans the whole plan: the types of the joins below are stale
// until re-annotation, so an alias cannot be checked against their schemas.
void CoerceJoinKeys(NQumir::NAst::TTypeFactory& types, TOperatorPtr& root, size_t& aliasCounter) {
    for (auto& input : root->MutableInputs()) {
        CoerceJoinKeys(types, input, aliasCounter);
    }
    auto join = TMaybeOp<TJoinOperator>(root);
    if (!join) {
        return;
    }
    bool coerced = false;
    // A semi or anti join outputs one input as is, so nothing above it drops a key
    // alias added to that input (INTERSECT, EXCEPT); project the original columns back.
    auto restored = PassThroughProjections(*root->OutputColumns());
    for (auto& key : join.Cast()->MutableKeys()) {
        const auto leftType = ColumnType(join.Cast()->Left(), key.Left);
        const auto rightType = ColumnType(join.Cast()->Right(), key.Right);
        if (!leftType || !rightType) {
            continue;
        }
        const auto leftValue = UnwrapNullableType(leftType);
        const auto rightValue = UnwrapNullableType(rightType);
        const auto leftDefinition = DefiningExpression(join.Cast()->Left(), key.Left);
        const auto rightDefinition = DefiningExpression(join.Cast()->Right(), key.Right);
        // An untyped NULL key (`INTERSECT SELECT NULL`, `IN (SELECT NULL)`) takes the type of
        // the other side, as in UNION, and is cast as a NULL: no cast from INTEGER is needed.
        const bool leftNull = IsNullColumn(join.Cast()->Left(), key.Left);
        const bool rightNull = IsNullColumn(join.Cast()->Right(), key.Right);
        const auto common = leftNull != rightNull ? (leftNull ? rightValue : leftValue)
            : IsTemporalType(leftValue) || IsTemporalType(rightValue)
            ? CommonTemporalKeyType(types, leftValue, rightValue)
            : CommonKeyType(types, leftValue, rightValue);
        if (!common) {
            if (leftValue != rightValue) {
                ThrowIncomparableKeys(key, leftDefinition, leftValue, rightDefinition, rightValue);
            }
            continue;
        }
        // A side that already has the common type is left alone; the other side is cast.
        for (const bool isLeft : {true, false}) {
            const auto& sideType = isLeft ? leftType : rightType;
            if (UnwrapNullableType(sideType) == common) {
                continue;
            }
            auto& column = isLeft ? key.Left : key.Right;
            auto& side = isLeft ? join.Cast()->MutableLeft() : join.Cast()->MutableRight();
            const auto target = IsNullableType(sideType)
                ? MakeNullableType(types, common) : common;
            const auto alias = InternalName("join_key_" + std::to_string(aliasCounter++));
            coerced = true;
            const NQumir::TLocation loc{};
            TExprPtr value = NQumir::MakeIntrusive<TIdentExpr>(loc, column);
            if (isLeft ? leftNull : rightNull) {
                value = NQumir::MakeIntrusive<TCallExpr>(loc, NQumir::MakeIntrusive<TIdentExpr>(loc, "qdb_sql_null"),
                    std::vector<TExprPtr>{});
            }
            side = AddCastedKey(types, side, std::move(value), target, alias);
            column = alias;
        }
    }
    if (!coerced) {
        return;
    }
    switch (join.Cast()->JoinType()) {
        case EJoinType::LeftSemi:
        case EJoinType::RightSemi:
        case EJoinType::LeftAnti:
        case EJoinType::RightAnti:
            root = NQumir::MakeIntrusive<TProjectOperator>(types, root, std::move(restored));
            break;
        default:
            break;
    }
}

// AnnotateTypes has checked the text of every literal read as a constant.
void ReplaceWithConstant(TExprPtr& expr, std::expected<TExprPtr, std::string> constant) {
    if (!constant) {
        throw std::logic_error("unchecked literal: " + constant.error());
    }
    expr = std::move(*constant);
}

void CoerceQuotedLiteral(
    NQumir::NAst::TTypeFactory& types,
    TExprPtr& operand,
    const TExprPtr& other,
    const TStructType& schema,
    const NKernel::TAnnotationContext& context)
{
    const auto* literal = QuotedLiteral(operand);
    if (!literal) {
        return;
    }
    const auto type = UnwrapNullableType(NKernel::AnnotateExprType(types, other, schema, context));
    if (IsDateType(type)) {
        ReplaceWithConstant(operand, ParseDateLiteral(types, operand->Location, literal->Value));
    } else if (IsTimestampType(type)) {
        ReplaceWithConstant(operand, ParseTimestampLiteral(types, operand->Location, literal->Value));
    } else if (TMaybeType<TBoolType>(type)) {
        ReplaceWithConstant(operand, ParseBoolLiteral(types, operand->Location, literal->Value));
    }
}

// A DATE compared with a TIMESTAMP is the TIMESTAMP of its midnight UTC: the DATE operands
// of a comparison or an IN list with a TIMESTAMP operand are cast to TIMESTAMP.
void PromoteDates(
    NQumir::NAst::TTypeFactory& types,
    std::span<TExprPtr> operands,
    const TStructType& schema,
    const NKernel::TAnnotationContext& context)
{
    std::vector<TTypePtr> operandTypes;
    for (const auto& operand : operands) {
        operandTypes.push_back(NKernel::AnnotateExprType(types, operand, schema, context));
    }
    if (std::ranges::none_of(operandTypes, [](const TTypePtr& type) { return IsTimestampType(type); })) {
        return;
    }
    for (size_t i = 0; i < operands.size(); ++i) {
        if (IsDateType(operandTypes[i])) {
            operands[i] = NQumir::MakeIntrusive<TCastExpr>(operands[i]->Location, operands[i], MakeTimestampType(types));
        }
    }
}

// DATE +- INTERVAL is the DATE arithmetic on a day count, so estimates and row-group pruning
// see days: the INTERVAL must fold to whole days (TConstFolder, the kernels' checked arithmetic).
void CoerceDayInterval(
    NQumir::NAst::TTypeFactory& types,
    TExprPtr& interval,
    const TExprPtr& other,
    const TStructType& schema,
    const NKernel::TAnnotationContext& context,
    TConstFolder& folder)
{
    if (!IsIntervalType(NKernel::AnnotateExprType(types, interval, schema, context))
        || !IsDayCountType(NKernel::AnnotateExprType(types, other, schema, context)))
    {
        return;
    }
    // A literal needs no VM compilation.
    const TExprPtr constant = TMaybeNode<TNumberExpr>(interval) ? interval : folder.Fold(interval);
    auto folded = TMaybeNode<TNumberExpr>(constant);
    const int64_t micros = folded ? folded.Cast()->IntValue : 0;
    if (!folded || micros % MicrosPerDay != 0 || micros / MicrosPerDay < std::numeric_limits<int32_t>::min()
        || micros / MicrosPerDay > std::numeric_limits<int32_t>::max())
    {
        throw NQumir::TError(interval->Location, "a DATE takes only a constant INTERVAL of whole days; "
            "add an INTEGER number of days, or CAST the DATE AS TIMESTAMP");
    }
    auto count = NQumir::MakeIntrusive<TNumberExpr>(interval->Location, micros / MicrosPerDay, types);
    count->Type = types.MakeInteger(TIntegerType::I32);
    interval = count;
}

void CoerceStringLiterals(
    NQumir::NAst::TTypeFactory& types,
    TExprPtr& expr,
    const TStructType& schema,
    const NKernel::TAnnotationContext& context,
    TConstFolder& folder)
{
    if (!expr) {
        return;
    }
    for (auto& child : expr->MutableChildren()) {
        CoerceStringLiterals(types, child, schema, context, folder);
    }
    if (auto cast = TMaybeNode<TCastExpr>(expr)) {
        auto target = TMaybeType<TNamedType>(cast.Cast()->Type);
        const auto* literal = QuotedLiteral(cast.Cast()->Operand);
        if (target && target.Cast()->Name == "DATE" && literal) {
            ReplaceWithConstant(expr, ParseDateLiteral(types, expr->Location, literal->Value));
        } else if (IsTimestampType(cast.Cast()->Type) && literal) {
            ReplaceWithConstant(expr, ParseTimestampLiteral(types, expr->Location, literal->Value));
        }
        return;
    }
    if (auto maybeBinary = TMaybeNode<TBinaryExpr>(expr)) {
        auto binary = maybeBinary.Cast();
        const TOperator op = binary->Operator;
        if (op == "=="_op || op == "!="_op || op == "<"_op || op == "<="_op || op == ">"_op || op == ">="_op) {
            CoerceQuotedLiteral(types, binary->Left(), binary->Right(), schema, context);
            CoerceQuotedLiteral(types, binary->Right(), binary->Left(), schema, context);
            TExprPtr operands[] = {binary->Left(), binary->Right()};
            PromoteDates(types, operands, schema, context);
            binary->Left() = operands[0];
            binary->Right() = operands[1];
        } else if (op == "+"_op || op == "-"_op) {
            CoerceDayInterval(types, binary->Right(), binary->Left(), schema, context, folder);
            if (op == "+"_op) {
                CoerceDayInterval(types, binary->Left(), binary->Right(), schema, context, folder);
            }
        }
        return;
    }
    auto call = TMaybeNode<TCallExpr>(expr);
    if (!call) {
        return;
    }
    auto callee = TMaybeNode<TIdentExpr>(call.Cast()->Callee());
    if (callee && callee.Cast()->Name == "qdb_in_list") {
        auto args = call.Cast()->Args();
        for (size_t i = 1; i < args.size(); ++i) {
            CoerceQuotedLiteral(types, args[i], args[0], schema, context);
        }
        PromoteDates(types, args, schema, context);
    }
}

} // namespace

void CoerceJoinKeys(NQumir::NAst::TTypeFactory& types, TOperatorPtr& root) {
    size_t aliasCounter = 0;
    CoerceJoinKeys(types, root, aliasCounter);
}

void CoerceStringLiterals(
    NQumir::NAst::TTypeFactory& types,
    const TOperatorPtr& root,
    const NKernel::TAnnotationContext& context,
    TConstFolder& folder)
{
    for (const auto& input : root->Inputs()) {
        CoerceStringLiterals(types, input, context, folder);
    }
    if (auto filter = TMaybeOp<TFilterOperator>(root)) {
        CoerceStringLiterals(types, filter.Cast()->MutablePredicate(), *filter.Cast()->Input()->OutputColumns(), context,
            folder);
    } else if (auto project = TMaybeOp<TProjectOperator>(root)) {
        for (auto& spec : project.Cast()->MutableProjections()) {
            CoerceStringLiterals(types, spec.Expression, *project.Cast()->Input()->OutputColumns(), context, folder);
        }
    } else if (auto aggregate = TMaybeOp<TAggregateOperator>(root)) {
        for (auto& spec : aggregate.Cast()->MutableAggs()) {
            CoerceStringLiterals(types, spec.Arg, *aggregate.Cast()->Input()->OutputColumns(), context, folder);
        }
    } else if (auto window = TMaybeOp<TWindowOperator>(root)) {
        for (auto& func : window.Cast()->MutableFunctions()) {
            CoerceStringLiterals(types, func.Arg, *window.Cast()->Input()->OutputColumns(), context, folder);
        }
    } else if (auto join = TMaybeOp<TJoinOperator>(root)) {
        CoerceStringLiterals(types, join.Cast()->MutableFilter(), *JoinFilterSchema(types, *join.Cast()), context,
            folder);
    }
}

} // namespace NQdb
