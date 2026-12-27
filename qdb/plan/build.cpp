#include <qdb/plan/build.h>

#include <qdb/plan/ops/aggregate.h>
#include <qdb/plan/ops/filter.h>
#include <qdb/plan/ops/hop.h>
#include <qdb/plan/ops/join.h>
#include <qdb/plan/ops/limit.h>
#include <qdb/plan/ops/one_row.h>
#include <qdb/plan/ops/project.h>
#include <qdb/plan/ops/sort.h>
#include <qdb/plan/ops/source.h>
#include <qdb/plan/ops/union.h>
#include <qdb/plan/ops/cte_ref.h>
#include <qdb/plan/ops/window.h>

#include <qdb/plan/clone_expr.h>
#include <qdb/plan/internal_names.h>
#include <qdb/plan/sql_lowering.h>
#include <qdb/plan/passes/const_fold.h>
#include <qdb/plan/passes/flatten_conjuncts.h>
#include <qdb/plan/passes/flatten_disjuncts.h>
#include <qdb/plan/passes/hop_windows.h>
#include <qdb/plan/passes/typing.h>
#include <qdb/plan/passes/unbound_vars.h>
#include <qdb/plan/types/date.h>
#include <qdb/plan/types/nullable.h>
#include <qdb/plan/types/type_text.h>

#include <qumir/parser/ast.h>
#include <qumir/parser/core/printer.h>
#include <qumir/parser/type.h>

#include <algorithm>
#include <initializer_list>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <unordered_map>
#include <functional>
#include <unordered_set>
#include <utility>
#include <vector>

namespace NQdb {

namespace {

namespace NAst = NQumir::NAst;
namespace NSql = NQdb::NSql;
using namespace NAst::NLiterals;
using NQumir::TError;
using NQumir::TLocation;
using namespace NQumir::NAst::NLiterals;

// The first subquery in `expr`, or null.
NAst::TExprPtr FindSubquery(const NAst::TExprPtr& expr) {
    if (!expr || NAst::TMaybeNode<NSql::TSubqueryExpr>(expr)) {
        return expr;
    }
    for (const auto& child : expr->Children()) {
        if (auto subquery = FindSubquery(child)) {
            return subquery;
        }
    }
    return nullptr;
}

bool HasSubquery(const NAst::TExprPtr& expr) {
    return FindSubquery(expr) != nullptr;
}

bool HasWindowExprLocal(const NAst::TExprPtr& expr);
NAst::TExprPtr FindWindowExprLocal(const NAst::TExprPtr& expr);

std::string ItemName(const NSql::TSqlSelectItem& item, size_t index) {
    if (!item.ColumnAliases.empty()) {
        return item.ColumnAliases.front();
    }
    if (item.Alias) {
        return *item.Alias;
    }
    if (auto ident = NAst::TMaybeNode<NAst::TIdentExpr>(item.Expr())) {
        // `SELECT t.col` (no alias) yields a column named `col` (unqualified), per SQL.
        // Keeping the `t.` prefix breaks later references to the bare name - notably CTE
        // columns referenced as `<cte>.col` / bare `col`, whose equi-joins then fail to
        // extract keys (keyless cross joins).
        const std::string& name = ident.Cast()->Name;
        auto dot = name.rfind('.');
        return dot == std::string::npos ? name : name.substr(dot + 1);
    }
    return "col" + std::to_string(index);
}

std::string TableName(const std::vector<std::string>& parts) {
    std::string name;
    for (size_t i = 0; i < parts.size(); ++i) {
        if (i > 0) {
            name += '.';
        }
        name += parts[i];
    }
    return name;
}

// The qualifier a FROM item answers to: its alias, or a table's own name.
std::optional<std::string> ItemQualifier(NSql::TSqlTableRef* ref) {
    if (auto table = NSql::TMaybeNode<NSql::TSqlTableName>(ref); table && !table.Cast()->Alias) {
        return table.Cast()->Name.back();
    }
    return ref->Alias;
}

// A WITH clause's CTEs by lower-cased name, the key table references look them up by.
std::map<std::string, NSql::TSqlCte*> CteMap(const NSql::TSqlWithClause& with) {
    std::map<std::string, NSql::TSqlCte*> ctes;
    for (auto* cte : with.Ctes()) {
        ctes[ToLower(cte->Name)] = cte;
    }
    return ctes;
}

// A bare integer in GROUP BY or ORDER BY is the 1-based position of a SELECT
// output. A negated one is a position too, which is out of range. TRUE and FALSE
// are numbers of another type and stay constants, as are DATE, TIMESTAMP and INTERVAL
// constants and any other expression, such as 1 + 0.
std::optional<int64_t> SelectPosition(const NAst::TExprPtr& expr) {
    auto operand = expr;
    int64_t sign = 1;
    if (auto unary = NAst::TMaybeNode<NAst::TUnaryExpr>(expr);
        unary && unary.Cast()->Operator == NAst::TOperator("-"))
    {
        operand = unary.Cast()->Operand;
        sign = -1;
    }
    auto number = NAst::TMaybeNode<NAst::TNumberExpr>(operand);
    if (!number || !MaybeIntegerType(number.Cast()->Type) || IsTemporalType(number.Cast()->Type)) {
        return std::nullopt;
    }
    return sign * number.Cast()->IntValue;
}

// All distinct group keys (G) plus the grouping sets as index lists into them.
struct TGroupingParse {
    std::vector<TGroupKey> Keys;
    std::vector<std::vector<size_t>> Sets;
    bool HasGroupingSyntax = false;
};

bool IsGroupingSyntax(NSql::TSqlNode* element) {
    return NSql::TMaybeNode<NSql::TSqlRollUp>(element)
        || NSql::TMaybeNode<NSql::TSqlCube>(element)
        || NSql::TMaybeNode<NSql::TSqlGroupingSet>(element);
}

std::vector<NAst::TExprPtr> UnpackExprs(const NAst::TExprPtr& exprs) {
    std::vector<NAst::TExprPtr> out;
    if (auto block = NAst::TMaybeNode<NAst::TBlockExpr>(exprs)) {
        out = block.Cast()->Stmts;
    } else if (exprs) {
        out.push_back(exprs);
    }
    return out;
}

// One grouping element expands to a list of column-sets (a set = list of exprs).
std::expected<std::vector<std::vector<NAst::TExprPtr>>, TError>
ExpandGroupingElement(NSql::TSqlNode* element) {
    if (auto e = NSql::TMaybeNode<NSql::TSqlGroupingExprOrList>(element)) {
        return std::vector<std::vector<NAst::TExprPtr>>{ UnpackExprs(e.Cast()->List()) };
    }
    if (auto r = NSql::TMaybeNode<NSql::TSqlRollUp>(element)) {
        auto cols = UnpackExprs(r.Cast()->List());
        std::vector<std::vector<NAst::TExprPtr>> sets;
        for (size_t k = cols.size() + 1; k-- > 0;) {
            sets.emplace_back(cols.begin(), cols.begin() + k);
        }
        return sets;
    }
    if (auto c = NSql::TMaybeNode<NSql::TSqlCube>(element)) {
        auto cols = UnpackExprs(c.Cast()->List());
        if (cols.size() > 12) {
            return std::unexpected(TError("CUBE with more than 12 columns is not supported"));
        }
        std::vector<std::vector<NAst::TExprPtr>> sets;
        for (size_t mask = (size_t{1} << cols.size()); mask-- > 0;) {
            std::vector<NAst::TExprPtr> s;
            for (size_t i = 0; i < cols.size(); ++i) {
                if (mask & (size_t{1} << i)) s.push_back(cols[i]);
            }
            sets.push_back(std::move(s));
        }
        return sets;
    }
    if (auto gs = NSql::TMaybeNode<NSql::TSqlGroupingSet>(element)) {
        std::vector<std::vector<NAst::TExprPtr>> sets;
        for (auto* item : gs.Cast()->Items()) {
            auto sub = ExpandGroupingElement(item);
            if (!sub) return std::unexpected(sub.error());
            for (auto& s : *sub) sets.push_back(std::move(s));
        }
        return sets;
    }
    return std::unexpected(TError("unsupported grouping element"));
}

std::expected<TGroupingParse, TError> ParseGrouping(
    const NSql::TSqlGroupBy& groupBy,
    TFreshNames& names)
{
    // Multiple grouping elements combine as a cross product of their set-lists.
    std::vector<std::vector<NAst::TExprPtr>> combos = {{}};
    for (auto* item : groupBy.Items()) {
        auto elementSets = ExpandGroupingElement(item);
        if (!elementSets) {
            return std::unexpected(elementSets.error());
        }
        std::vector<std::vector<NAst::TExprPtr>> next;
        for (const auto& base : combos) {
            for (const auto& choice : *elementSets) {
                auto merged = base;
                merged.insert(merged.end(), choice.begin(), choice.end());
                next.push_back(std::move(merged));
            }
        }
        combos = std::move(next);
    }

    TGroupingParse result;
    for (auto* item : groupBy.Items()) {
        if (IsGroupingSyntax(item)) {
            result.HasGroupingSyntax = true;
            break;
        }
    }
    std::unordered_map<std::string, size_t> keyIndex; // PrintAst -> index in Keys
    auto keyFor = [&](const NAst::TExprPtr& expr) -> std::expected<size_t, TError> {
        // Rejected before printing: the core printer prints neither SQL node.
        if (HasSubquery(expr)) {
            return std::unexpected(TError(expr->Location, "GROUP BY on a subquery is not supported"));
        }
        if (HasWindowExprLocal(expr)) {
            return std::unexpected(TError(expr->Location, "window functions are not allowed in GROUP BY"));
        }
        std::string k = NAst::NCore::PrintAst(expr);
        if (auto it = keyIndex.find(k); it != keyIndex.end()) {
            return it->second;
        }
        TGroupKey gk;
        if (auto ident = NAst::TMaybeNode<NAst::TIdentExpr>(expr)) {
            gk = { .Name = ident.Cast()->Name, .Expression = Ident(expr->Location, ident.Cast()->Name) };
        } else {
            gk = { .Name = names.Next("gb"), .Expression = expr, .Computed = true };
        }
        size_t idx = result.Keys.size();
        result.Keys.push_back(std::move(gk));
        keyIndex[k] = idx;
        return idx;
    };
    for (const auto& combo : combos) {
        std::vector<size_t> set;
        for (const auto& expr : combo) {
            auto idx = keyFor(expr);
            if (!idx) return std::unexpected(idx.error());
            if (std::find(set.begin(), set.end(), *idx) == set.end()) {
                set.push_back(*idx);
            }
        }
        result.Sets.push_back(std::move(set));
    }
    return result;
}

// Bound GROUP BY keys that read the same input column, e.g. a position and the
// column's name, are one key, listed once by each grouping set, as ParseGrouping
// does for keys of equal text. Computed keys stay apart: HAVING and GROUPING()
// may refer to each by its own name.
void MergeColumnKeys(std::vector<TGroupKey>& keys, std::vector<std::vector<size_t>>& sets) {
    std::vector<TGroupKey> merged;
    std::vector<size_t> index;
    std::unordered_map<std::string, size_t> columns;
    for (auto& key : keys) {
        if (!key.Computed) {
            if (auto [column, inserted] = columns.emplace(key.Name, merged.size()); !inserted) {
                index.push_back(column->second);
                continue;
            }
        }
        index.push_back(merged.size());
        merged.push_back(std::move(key));
    }
    for (auto& set : sets) {
        std::vector<size_t> remapped;
        for (const auto key : set) {
            if (std::ranges::find(remapped, index[key]) == remapped.end()) {
                remapped.push_back(index[key]);
            }
        }
        set = std::move(remapped);
    }
    keys = std::move(merged);
}

EJoinType MapJoinType(NSql::ESqlJoinType type) {
    switch (type) {
        case NSql::ESqlJoinType::Inner: return EJoinType::Inner;
        case NSql::ESqlJoinType::Left: return EJoinType::Left;
        case NSql::ESqlJoinType::Right: return EJoinType::Right;
        case NSql::ESqlJoinType::Full: return EJoinType::Full;
        case NSql::ESqlJoinType::LeftSemi: return EJoinType::LeftSemi;
        case NSql::ESqlJoinType::RightSemi: return EJoinType::RightSemi;
        case NSql::ESqlJoinType::Cross: return EJoinType::Inner;
    }
    return EJoinType::Inner;
}

bool HasWindowExpr(const NSql::TSqlNode& node);

bool HasWindowExpr(const NAst::TExprPtr& expr) {
    if (!expr) {
        return false;
    }
    if (NAst::TMaybeNode<NSql::TWindowExpr>(expr)) {
        return true;
    }
    if (auto sub = NAst::TMaybeNode<NSql::TSubqueryExpr>(expr)) {
        if (sub.Cast()->Query && HasWindowExpr(*sub.Cast()->Query)) {
            return true;
        }
    }
    for (const auto& child : expr->Children()) {
        if (HasWindowExpr(child)) {
            return true;
        }
    }
    return false;
}

// True if `expr` contains a window function in its OWN scope - not descending
// into nested subqueries, whose windows belong to that subquery. Used to reject
// windows in WHERE/GROUP BY/HAVING and in ORDER BY over an independent scalar
// subquery.
NAst::TExprPtr FindWindowExprLocal(const NAst::TExprPtr& expr) {
    if (!expr) {
        return nullptr;
    }
    if (NAst::TMaybeNode<NSql::TWindowExpr>(expr)) {
        return expr;
    }
    if (NAst::TMaybeNode<NSql::TSubqueryExpr>(expr)) {
        return nullptr;
    }
    for (const auto& child : expr->Children()) {
        if (auto found = FindWindowExprLocal(child)) {
            return found;
        }
    }
    return nullptr;
}

bool HasWindowExprLocal(const NAst::TExprPtr& expr) {
    return FindWindowExprLocal(expr) != nullptr;
}

bool HasWindowExpr(const NSql::TSqlNode& node) {
    for (const auto& clause : node.Clauses()) {
        if (clause && HasWindowExpr(*clause)) {
            return true;
        }
    }
    for (const auto& expr : node.Exprs()) {
        if (HasWindowExpr(expr)) {
            return true;
        }
    }
    return false;
}

// The SELECT outputs that GROUP BY positions count: the projections after the
// leading helper ones, and the output columns each of them has.
struct TPositionedOutputs {
    size_t Helpers = 0;
    std::vector<size_t> Widths;
};

// GROUP BY resolves its positions before the aggregate that the SELECT
// projections read exists, so it types them over the input columns and the
// aggregate columns. A projection that also reads a window, subquery, GROUPING()
// or GROUP BY alias result is typed only above the aggregate. Those results are
// single values, so it counts as one column, which BuildSelect checks once it is
// typed.
std::expected<TPositionedOutputs, TError> PositionedOutputs(
    NQumir::NAst::TTypeFactory& types,
    const std::vector<TProjectionSpec>& projections,
    size_t helpers,
    const TAggCollector& collector,
    const NAst::TStructType* inputSchema,
    const NKernel::TAnnotationContext& annotation)
{
    auto slots = collector.SlotTypes(types);
    if (!slots) {
        return std::unexpected(slots.error());
    }
    std::vector<std::pair<std::string, NAst::TTypePtr>> fields;
    if (inputSchema) {
        fields = inputSchema->Fields;
    }
    fields.insert(fields.end(), slots->begin(), slots->end());
    std::unordered_set<std::string> columns;
    for (const auto& [name, _] : fields) {
        columns.insert(name);
    }
    const NAst::TStructType& schema = *types.MakeStruct(std::move(fields));

    TPositionedOutputs outputs{.Helpers = helpers};
    for (size_t i = helpers; i < projections.size(); ++i) {
        const auto& projection = projections[i];
        const auto& expression = projection.Expression;
        const bool typedAbove = HasWindowExprLocal(expression) || HasSubquery(expression)
            || HasGroupingCall(expression)
            || !std::ranges::all_of(FindUnboundVars(expression), [&](const auto& name) {
                return columns.contains(name);
            });
        size_t width = std::max<size_t>(projection.ColumnAliases.size(), 1);
        if (projection.ColumnAliases.empty() && !typedAbove) {
            try {
                width = FlattenedArity(NKernel::AnnotateExprType(types, expression, schema, annotation));
            } catch (const TError& error) {
                return std::unexpected(error);
            }
        }
        outputs.Widths.push_back(width);
    }
    return outputs;
}

// The SELECT projection whose output a GROUP BY position names.
std::expected<const TProjectionSpec*, TError> PositionedProjection(
    const std::vector<TProjectionSpec>& projections,
    const TPositionedOutputs& outputs,
    int64_t position,
    const TLocation& location)
{
    const auto reference = "GROUP BY position " + std::to_string(position);
    int64_t first = 1;
    for (size_t i = 0; i < outputs.Widths.size(); ++i) {
        const auto width = static_cast<int64_t>(outputs.Widths[i]);
        if (position >= first && position < first + width) {
            if (width > 1) {
                return std::unexpected(TError(location, reference + " refers to a field of a struct item"));
            }
            return &projections[outputs.Helpers + i];
        }
        first += width;
    }
    return std::unexpected(TError(location, reference + " is not in the select list"));
}

// A built relation: a typed plan and the SQL label of each output column. Labels
// are the names SQL references see, qualified by a FROM alias where one applies;
// an empty label hides a helper column from SQL. Physical names only need to be
// unique where relations meet.
struct TRelation {
    TOperatorPtr Plan;
    std::vector<std::string> Labels;
    // Labels SQL reaches only qualified: the inputs of a USING column, which the
    // join exposes once under its bare name. A bare `*` skips them.
    std::unordered_set<std::string> QualifiedOnly;
};

// Tables by name: base tables, and the CTEs in scope with their labels.
using TRelationSources = std::function<std::expected<TRelation, TError>(std::string_view table)>;

struct TBuildContext {
    TRelationSources Sources;
    const NKernel::TAnnotationContext& Annotation;
    // The query's folder, which the plan passes use after the build.
    TConstFolder& Folder;
    // Source aliases taken in the CTE definition or main query being built.
    std::unordered_set<std::string>& SourceAliases;
};

std::vector<std::string> ColumnNames(const TOperatorPtr& plan) {
    std::vector<std::string> names;
    if (auto&& schema = plan->OutputColumns()) {
        for (const auto& [name, _] : schema->Fields) {
            names.push_back(name);
        }
    }
    return names;
}

TRelation Relation(TOperatorPtr plan) {
    auto labels = ColumnNames(plan);
    return {.Plan = std::move(plan), .Labels = std::move(labels)};
}

// Labels follow the join's output: both inputs, or the preserved side of a
// semi/anti/mark join (the marker belongs to no input relation).
TRelation JoinRelations(
    NQumir::NAst::TTypeFactory& types,
    TRelation left,
    TRelation right,
    std::vector<TJoinKey> keys,
    EJoinType type,
    NAst::TExprPtr residual)
{
    TRelation joined{.Plan = NQumir::MakeIntrusive<TJoinOperator>(
        types, left.Plan, right.Plan, std::move(keys), type, std::move(residual))};
    switch (type) {
        case EJoinType::LeftSemi:
        case EJoinType::LeftAnti:
        case EJoinType::LeftMark:
            joined.Labels = std::move(left.Labels);
            joined.QualifiedOnly = std::move(left.QualifiedOnly);
            break;
        case EJoinType::RightSemi:
        case EJoinType::RightAnti:
            joined.Labels = std::move(right.Labels);
            joined.QualifiedOnly = std::move(right.QualifiedOnly);
            break;
        default:
            joined.Labels = std::move(left.Labels);
            joined.Labels.insert(joined.Labels.end(), right.Labels.begin(), right.Labels.end());
            joined.QualifiedOnly = std::move(left.QualifiedOnly);
            joined.QualifiedOnly.insert(right.QualifiedOnly.begin(), right.QualifiedOnly.end());
            break;
    }
    return joined;
}

// Types an operator built over typed inputs. Kernel type annotation reports
// errors as exceptions; the builder returns them as values.
std::expected<void, TError> Annotate(NQumir::NAst::TTypeFactory& types, const TOperatorPtr& plan, const TBuildContext& context) {
    try {
        AnnotateOperatorType(types, plan, context.Annotation);
    } catch (const TError& error) {
        return std::unexpected(error);
    }
    return {};
}

// Source columns of `plan` that no type models, by output name: the name of the
// source type, e.g. LIST.
void CollectUnsupportedColumns(const TOperatorPtr& plan, std::unordered_map<std::string, std::string>& result) {
    if (auto source = TMaybeOp<TSourceOperator>(plan)) {
        for (const auto& column : source.Cast()->TableSchema().Columns) {
            if (!column.Type) {
                result.emplace(source.Cast()->OutputColumnName(column.Name), column.UnsupportedType);
            }
        }
    }
    for (const auto& input : plan->Inputs()) {
        CollectUnsupportedColumns(input, result);
    }
}

// The output columns of `input` that no type models: the physical name and the
// name of the source type, e.g. LIST.
std::unordered_map<std::string, std::string> UnsupportedColumns(const TRelation& input) {
    std::unordered_map<std::string, std::string> sources;
    CollectUnsupportedColumns(input.Plan, sources);
    std::unordered_map<std::string, std::string> result;
    for (const auto& [name, type] : input.Plan->OutputColumns()->Fields) {
        if (!type && sources.contains(name)) {
            result.emplace(name, sources[name]);
        }
    }
    return result;
}

// The SQL names an expression sees: the labels of its inputs, each by its
// qualified name and, unless it is qualified only, by its bare column part.
class TNameScope {
public:
    // Resolves a reference that no input matches, or returns false to report it.
    using TFallback = std::function<std::expected<bool, TError>(NAst::TExprPtr& reference)>;

    TNameScope(std::initializer_list<std::reference_wrapper<const TRelation>> inputs) {
        for (const TRelation& input : inputs) {
            const auto columns = ColumnNames(input.Plan);
            Unsupported_.merge(UnsupportedColumns(input));
            for (size_t i = 0; i < input.Labels.size(); ++i) {
                const auto& label = input.Labels[i];
                if (label.empty()) {
                    continue;
                }
                Add(label, columns[i]);
                if (label.find('.') != std::string::npos && !input.QualifiedOnly.contains(label)) {
                    Add(BareColumnName(label), columns[i]);
                }
            }
        }
    }

    // The physical column of `name`, or nullopt when no input has it.
    std::expected<std::optional<std::string>, TError> Find(
        const std::string& name,
        const TLocation& location) const
    {
        auto found = Columns_.find(name);
        if (found == Columns_.end()) {
            return std::nullopt;
        }
        if (!found->second) {
            return std::unexpected(TError(location, "ambiguous input column: " + name));
        }
        if (auto unsupported = RejectUnsupported(*found->second, name, location); !unsupported) {
            return std::unexpected(unsupported.error());
        }
        return found->second;
    }

    // Every lookup of a column by name goes through Find, which rejects a source
    // column of unsupported type here; `*` expansion has no name to look up.
    std::expected<void, TError> RejectUnsupported(
        const std::string& column,
        const std::string& name,
        const TLocation& location) const
    {
        if (auto unsupported = Unsupported_.find(column); unsupported != Unsupported_.end()) {
            return std::unexpected(TError(location,
                "column \"" + name + "\" has unsupported type " + unsupported->second));
        }
        return {};
    }

    // Rewrites an identifier to its physical column; false when no input has it.
    std::expected<bool, TError> Resolve(NAst::TExprPtr& reference) const {
        auto ident = NAst::TMaybeNode<NAst::TIdentExpr>(reference).Cast();
        auto column = Find(ident->Name, reference->Location);
        if (!column) {
            return std::unexpected(column.error());
        }
        if (*column) {
            ident->Name = **column;
        }
        return column->has_value();
    }

    // Rewrites the column references of `expression` to physical columns, in
    // place. A name no input has is an error unless `fallback` resolves it.
    std::expected<void, TError> Bind(NAst::TExprPtr& expression, const TFallback& fallback = {}) const {
        TSharedNodes bound;
        return BindOnce(expression, fallback, bound);
    }

private:
    // The parser shares subtrees, e.g. the operand of BETWEEN or of a simple CASE.
    // Each binds once, and its other slots get what the first got: the fallback may
    // replace a reference with another node.
    std::expected<void, TError> BindOnce(NAst::TExprPtr& node, const TFallback& fallback, TSharedNodes& bound) const {
        if (!node) {
            return {};
        }
        auto* result = bound.Result(node);
        if (result && *result) {
            node = *result;
            return {};
        }
        if (auto ok = BindNode(node, fallback, bound); !ok) {
            return ok;
        }
        if (result) {
            *result = node;
        }
        return {};
    }

    std::expected<void, TError> BindNode(NAst::TExprPtr& node, const TFallback& fallback, TSharedNodes& bound) const {
        if (auto ident = NAst::TMaybeNode<NAst::TIdentExpr>(node)) {
            const auto name = ident.Cast()->Name;
            // count(*) takes a synthetic `*` argument.
            if (name == "*") {
                return {};
            }
            auto resolved = Resolve(node);
            if (resolved && !*resolved && fallback) {
                resolved = fallback(node);
            }
            if (!resolved) {
                return std::unexpected(resolved.error());
            }
            if (!*resolved) {
                return std::unexpected(TError(node->Location, "unknown input column: " + name));
            }
            return {};
        }
        // A call's callee names a function, not a column.
        if (auto call = NAst::TMaybeNode<NAst::TCallExpr>(node)) {
            for (auto& argument : call.Cast()->Args()) {
                if (auto result = BindOnce(argument, fallback, bound); !result) {
                    return result;
                }
            }
            return {};
        }
        for (auto& child : node->MutableChildren()) {
            if (auto result = BindOnce(child, fallback, bound); !result) {
                return result;
            }
        }
        return {};
    }

    void Add(const std::string& name, const std::string& column) {
        if (auto [it, inserted] = Columns_.emplace(name, column); !inserted) {
            it->second.reset();
        }
    }

    // Physical columns of unsupported source type, with the type name.
    std::unordered_map<std::string, std::string> Unsupported_;
    // nullopt marks a name that several input columns share.
    std::unordered_map<std::string, std::optional<std::string>> Columns_;
};

// The physical column of a name that must exist in `input`.
std::expected<std::string, TError> BindColumn(const std::string& name, const TRelation& input) {
    auto column = TNameScope({input}).Find(name, {});
    if (!column) {
        return std::unexpected(column.error());
    }
    if (!*column) {
        return std::unexpected(TError("unknown input column: " + name));
    }
    return **column;
}

// Renames the output columns of a plan. The top projection belongs to the plan
// being built alone, so it is renamed in place; another plan gets a renaming
// projection.
std::expected<TOperatorPtr, TError> RenameOutputs(
    NQumir::NAst::TTypeFactory& types,
    TOperatorPtr plan,
    const std::vector<std::string>& names,
    const TBuildContext& context)
{
    const auto columns = ColumnNames(plan);
    if (columns == names) {
        return plan;
    }
    if (auto project = TMaybeOp<TProjectOperator>(plan)) {
        size_t offset = 0;
        for (auto& spec : project.Cast()->MutableProjections()) {
            spec.Name = names[offset];
            for (size_t field = 0; field < spec.ColumnAliases.size(); ++field) {
                spec.ColumnAliases[field] = names[offset + field];
            }
            offset += FlattenedProjectionArity(spec);
        }
    } else {
        std::vector<TProjectionSpec> renamed;
        for (size_t i = 0; i < columns.size(); ++i) {
            renamed.push_back({.Name = names[i], .Expression = Ident({}, columns[i])});
        }
        plan = NQumir::MakeIntrusive<TProjectOperator>(types, std::move(plan), std::move(renamed));
    }
    if (auto annotated = Annotate(types, plan, context); !annotated) {
        return std::unexpected(annotated.error());
    }
    return plan;
}

// Gives a relation new labels. Physical names follow them unless labels repeat.
std::expected<TRelation, TError> Relabel(
    NQumir::NAst::TTypeFactory& types,
    TRelation relation,
    std::vector<std::string> labels,
    const TBuildContext& context)
{
    if (labels.size() != ColumnNames(relation.Plan).size()) {
        return std::unexpected(TError("column alias count does not match output columns"));
    }
    auto names = labels;
    if (std::unordered_set<std::string>(names.begin(), names.end()).size() != names.size()) {
        TFreshNames fresh;
        for (auto& name : names) {
            name = fresh.Next("__scope");
        }
    }
    auto plan = RenameOutputs(types, std::move(relation.Plan), names, context);
    if (!plan) {
        return std::unexpected(plan.error());
    }
    return TRelation{.Plan = std::move(*plan), .Labels = std::move(labels)};
}

// Renames a built sub-plan's output columns to the given list (CTE column lists
// and derived-table column aliases).
std::expected<TRelation, TError> ApplyColumnAliases(
    NQumir::NAst::TTypeFactory& types,
    TRelation relation,
    const std::vector<std::string>& aliases,
    const TBuildContext& context)
{
    return Relabel(types, std::move(relation), aliases, context);
}

// Qualifies a subplan's output columns as `alias.col`, so the outer query can
// reference `alias.col` (and equi-join keys on them are extracted).
std::expected<TRelation, TError> AliasSubplan(
    NQumir::NAst::TTypeFactory& types,
    TRelation relation,
    const std::string& alias,
    const TBuildContext& context)
{
    std::vector<std::string> labels;
    for (const auto& label : relation.Labels) {
        labels.push_back(alias + "." + BareColumnName(label));
    }
    return Relabel(types, std::move(relation), std::move(labels), context);
}

// FROM items and subqueries may expose equal physical names, for example two
// unaliased derived tables. The right side gets other names; labels stay.
std::expected<TRelation, TError> SeparateRight(
    NQumir::NAst::TTypeFactory& types,
    const TRelation& left,
    TRelation right,
    const TBuildContext& context)
{
    const auto leftNames = ColumnNames(left.Plan);
    const std::unordered_set<std::string> taken(leftNames.begin(), leftNames.end());
    auto names = ColumnNames(right.Plan);
    if (std::ranges::none_of(names, [&](const auto& name) { return taken.contains(name); })) {
        return right;
    }
    TFreshNames fresh;
    for (const auto& name : leftNames) {
        fresh.Reserve(name);
    }
    for (const auto& name : names) {
        fresh.Reserve(name);
    }
    for (auto& name : names) {
        if (taken.contains(name)) {
            name = fresh.Next("__scope");
        }
    }
    auto plan = RenameOutputs(types, std::move(right.Plan), names, context);
    if (!plan) {
        return std::unexpected(plan.error());
    }
    right.Plan = std::move(*plan);
    return right;
}

// A subquery's outputs under internal names, hidden from SQL, ready to join onto
// `node`.
std::expected<TRelation, TError> SubqueryOutputs(
    NQumir::NAst::TTypeFactory& types,
    const TRelation& node,
    TRelation subquery,
    std::vector<std::string> names,
    const TBuildContext& context)
{
    auto renamed = Relabel(types, std::move(subquery), std::move(names), context);
    if (!renamed) {
        return renamed;
    }
    std::ranges::fill(renamed->Labels, std::string());
    return SeparateRight(types, node, std::move(*renamed), context);
}

// The labels of a plan built over `input`: a column that keeps the name of an
// input column keeps its label, any other column is a hidden helper.
TRelation CarryLabels(const TRelation& input, TOperatorPtr plan) {
    std::unordered_map<std::string, std::string> labels;
    const auto columns = ColumnNames(input.Plan);
    for (size_t i = 0; i < columns.size(); ++i) {
        labels.emplace(columns[i], input.Labels[i]);
    }
    TRelation relation{.Plan = std::move(plan), .QualifiedOnly = input.QualifiedOnly};
    for (const auto& name : ColumnNames(relation.Plan)) {
        auto label = labels.find(name);
        relation.Labels.push_back(label == labels.end() ? std::string() : label->second);
    }
    return relation;
}

// SELECT DISTINCT: dedup by grouping on every output column. ORDER BY extends the
// pass-through project on top with hidden sort columns over the distinct rows.
std::expected<TRelation, TError> ApplyDistinct(
    NQumir::NAst::TTypeFactory& types,
    TRelation projected,
    const std::vector<std::string>& columns,
    const TBuildContext& context)
{
    auto agg = NQumir::MakeIntrusive<TAggregateOperator>(
        types, std::move(projected.Plan), columns, std::vector<TAggregateSpec>{});
    std::vector<TProjectionSpec> passthrough;
    passthrough.reserve(columns.size());
    for (const auto& col : columns) {
        passthrough.push_back({ .Name = col, .Expression = Ident({}, col) });
    }
    projected.Plan = NQumir::MakeIntrusive<TProjectOperator>(types, std::move(agg), std::move(passthrough));
    if (auto annotated = Annotate(types, projected.Plan, context); !annotated) {
        return std::unexpected(annotated.error());
    }
    return projected;
}

// Unaliased sources are named by their table, numbered when the name repeats
// within one CTE definition or the main query.
std::string SourceAlias(const NSql::TSqlTableName& table, std::unordered_set<std::string>& taken) {
    if (table.Alias) {
        taken.insert(*table.Alias);
        return *table.Alias;
    }
    const auto stem = ToLower(table.Name.back());
    auto alias = stem;
    for (size_t i = 1; !taken.insert(alias).second; ++i) {
        alias = stem + "_" + std::to_string(i);
    }
    return alias;
}

std::expected<std::vector<std::string>, TError> OutputColumnNames(
    const TOperatorPtr& op,
    const std::string& context)
{
    auto&& output = op->OutputColumns();
    if (!output) {
        return std::unexpected(TError(context + " output schema must be a struct"));
    }
    std::vector<std::string> names;
    names.reserve(output->Fields.size());
    for (const auto& [name, _] : output->Fields) {
        names.push_back(name);
    }
    return names;
}

struct TSelectOutput;

struct TLimitClause {
    int64_t Limit = 0;
    int64_t Offset = 0;
};

// LIMIT and OFFSET of `query`; nullopt when it has neither.
std::expected<std::optional<TLimitClause>, TError> LimitClause(const NSql::TSqlQuery& query);

// The leading `bindingColumns` outputs of a correlated subquery body identify
// the outer binding of each row; ORDER BY and LIMIT then apply per binding.
std::expected<TRelation, TError> BuildQuery(
    NQumir::NAst::TTypeFactory& types,
    const NSql::TSqlQuery& query,
    TBuildContext& context,
    std::optional<TSelectOutput>* output = nullptr,
    size_t bindingColumns = 0);

// A USING column is one column of the join: the left input of an inner or left
// join, the right input of a right join, or the COALESCE of both for a full join.
// As in DuckDB, it takes the place of the left input. The inputs stay reachable
// by their qualified labels only, as `t.c` and `u.c`.
std::expected<TRelation, TError> ShareUsingColumns(
    NQumir::NAst::TTypeFactory& types,
    TRelation joined,
    const std::vector<TJoinKey>& keys,
    EJoinType type,
    const TBuildContext& context)
{
    const auto columns = ColumnNames(joined.Plan);
    auto labelOf = [&](const std::string& column) -> std::string& {
        return joined.Labels[std::ranges::find(columns, column) - columns.begin()];
    };
    // An unqualified input, such as the shared column of a nested USING join, has
    // no other name, so it is hidden.
    auto qualifyOnly = [&](std::string& label) {
        if (label.find('.') == std::string::npos) {
            label.clear();
        } else {
            joined.QualifiedOnly.insert(label);
        }
    };
    switch (type) {
        case EJoinType::Inner:
        case EJoinType::Left:
            for (const auto& key : keys) {
                qualifyOnly(labelOf(key.Right));
            }
            return joined;
        case EJoinType::Right:
        case EJoinType::Full:
            break;
        default:
            // A semi join outputs one input only.
            return joined;
    }
    // Left input -> the SQL name of its shared column.
    std::unordered_map<std::string, std::string> sharedNames;
    std::unordered_set<std::string> names;
    for (const auto& key : keys) {
        auto name = BareColumnName(labelOf(key.Left));
        names.insert(name);
        sharedNames.emplace(key.Left, std::move(name));
    }
    for (const auto& key : keys) {
        qualifyOnly(labelOf(key.Left));
        qualifyOnly(labelOf(key.Right));
    }
    // A shared column is named by its SQL name, which is then its output name. An
    // input of that name, a hidden shared column of a nested join, is renamed.
    TFreshNames fresh;
    for (const auto& column : columns) {
        fresh.Reserve(column);
    }
    for (const auto& name : names) {
        fresh.Reserve(name);
    }
    std::vector<TProjectionSpec> projections;
    std::vector<std::string> labels;
    for (size_t i = 0; i < columns.size(); ++i) {
        if (auto shared = sharedNames.find(columns[i]); shared != sharedNames.end()) {
            const auto& right = std::ranges::find(keys, columns[i], &TJoinKey::Left)->Right;
            auto value = type == EJoinType::Right
                ? Ident({}, right)
                : Call({}, "coalesce", {Ident({}, columns[i]), Ident({}, right)});
            projections.push_back({.Name = shared->second, .Expression = std::move(value)});
            labels.push_back(shared->second);
        }
        const auto name = names.contains(columns[i])
            ? fresh.Next("__scope")
            : columns[i];
        projections.push_back({.Name = name, .Expression = Ident({}, columns[i])});
        labels.push_back(joined.Labels[i]);
    }
    joined.Plan = NQumir::MakeIntrusive<TProjectOperator>(types, std::move(joined.Plan), std::move(projections));
    joined.Labels = std::move(labels);
    if (auto annotated = Annotate(types, joined.Plan, context); !annotated) {
        return std::unexpected(annotated.error());
    }
    return joined;
}

// The column names both inputs expose to SQL, in the order of `left`: the
// USING columns of a NATURAL JOIN.
std::vector<std::string> CommonColumns(const TRelation& left, const TRelation& right) {
    auto visibleNames = [](const TRelation& relation) {
        std::vector<std::string> names;
        for (const auto& label : relation.Labels) {
            if (label.empty()) {
                continue;
            }
            if (label.find('.') == std::string::npos) {
                names.push_back(label);
            } else if (!relation.QualifiedOnly.contains(label)) {
                names.push_back(BareColumnName(label));
            }
        }
        return names;
    };
    const auto rightNames = visibleNames(right);
    std::vector<std::string> common;
    for (auto& name : visibleNames(left)) {
        if (std::ranges::find(rightNames, name) != rightNames.end() &&
            std::ranges::find(common, name) == common.end())
        {
            common.push_back(std::move(name));
        }
    }
    return common;
}

std::expected<TRelation, TError> BuildTableRef(
    NQumir::NAst::TTypeFactory& types,
    NSql::TSqlTableRef* ref,
    TBuildContext& context);

// A HOP row is repeated once per window, so the number of windows per row is bounded.
constexpr uint64_t MaxHopWindowsPerRow = 1000;

// Support over streams and HOP windows grows step by step; the rest is refused
// (wiki HOP-windows).
TError NotSupportedOver(std::string_view construct, EWindowing windowing) {
    const auto* over = windowing == EWindowing::Stream ? "a stream"
        : windowing == EWindowing::AggregatedStream ? "a windowed aggregate of a stream"
        : "HOP";
    return TError(std::string(construct) + " over " + over + " is not supported");
}

// The relation of an expression subquery over `outer`, which may not read a stream or HOP yet.
// Only filters and projections may read the windows of an aggregate of a stream.
std::expected<TRelation, TError> SubqueryRelation(const TRelation& outer, std::expected<TRelation, TError> relation) {
    if (!relation) {
        return relation;
    }
    if (Windowing(outer.Plan) == EWindowing::AggregatedStream) {
        return std::unexpected(NotSupportedOver("a subquery", EWindowing::AggregatedStream));
    }
    if (const auto windowing = Windowing(relation->Plan); windowing != EWindowing::None) {
        return std::unexpected(NotSupportedOver("a subquery", windowing));
    }
    return relation;
}

// A HOP slide, size or offset: a constant (TConstFolder) in the units of `time`, the time
// column's type. An integer time takes an integer, a DATE an integer or an INTERVAL of whole
// days, a TIMESTAMP an INTERVAL, in microseconds. A month or year INTERVAL fails to type (#622).
std::expected<uint64_t, TError> HopConstant(
    TConstFolder& folder, const NAst::TExprPtr& expr, std::string_view name, const NAst::TTypePtr& time)
{
    const auto fail = [&](std::string_view what) {
        return std::unexpected(TError(expr->Location, "HOP " + std::string(name) + " " + std::string(what)));
    };
    // A closed expression that fails to type or evaluate fails as it would in SELECT.
    auto constant = folder.TryFold(expr);
    if (!constant) {
        return std::unexpected(TError(expr->Location, "HOP " + std::string(name) + ": " + constant.error().what()));
    }
    auto number = NAst::TMaybeNode<NAst::TNumberExpr>(*constant);
    const auto type = number ? number.Cast()->Type : nullptr;
    const bool interval = IsIntervalType(type);
    if (!number || number.Cast()->IsFloat() || (type && !interval && !NAst::TMaybeType<NAst::TIntegerType>(type))) {
        return fail("must be a constant integer or INTERVAL");
    }
    int64_t value = number.Cast()->IntValue;
    if (interval && !IsDateType(time) && !IsTimestampType(time)) {
        return fail("INTERVAL needs a DATE or TIMESTAMP time column");
    }
    if (!interval && IsTimestampType(time)) {
        return fail("over a TIMESTAMP time column must be an INTERVAL");
    }
    if (interval && IsDateType(time)) {
        if (value % MicrosPerDay != 0) {
            return fail("INTERVAL over a DATE time column must be whole days");
        }
        value /= MicrosPerDay;
    }
    if (value < 0) {
        return fail("must be non-negative");
    }
    return static_cast<uint64_t>(value);
}

std::expected<TRelation, TError> BuildHop(
    NQumir::NAst::TTypeFactory& types,
    NSql::TSqlHop& hop,
    TBuildContext& context)
{
    auto input = BuildTableRef(types, hop.Input(), context);
    if (!input) {
        return input;
    }
    if (const auto windowing = Windowing(input->Plan);
        windowing != EWindowing::None && windowing != EWindowing::Stream)
    {
        return std::unexpected(NotSupportedOver("HOP", windowing));
    }

    const auto timeName = TableName(hop.TimeColumn);
    auto physical = TNameScope({std::cref(*input)}).Find(timeName, TLocation{});
    if (!physical) {
        return std::unexpected(physical.error());
    }
    if (!*physical) {
        return std::unexpected(TError("HOP time column not found: " + timeName));
    }
    const auto timeType = FieldType(input->Plan->OutputColumns(), **physical);
    const auto bare = timeType ? UnwrapNullableType(timeType) : timeType;
    if (!bare || (bare->Kind != NAst::TIntegerType::TypeId && !IsDateType(bare) && !IsTimestampType(bare))) {
        return std::unexpected(TError("HOP time column " + timeName + " must be an integer, a DATE or a TIMESTAMP"));
    }

    auto slide = HopConstant(context.Folder, hop.Slide(), "slide", bare);
    if (!slide) {
        return std::unexpected(slide.error());
    }
    auto size = HopConstant(context.Folder, hop.Size(), "size", bare);
    if (!size) {
        return std::unexpected(size.error());
    }
    if (*slide == 0) {
        return std::unexpected(TError(hop.Slide()->Location, "HOP slide must be positive"));
    }
    if (*size < *slide) {
        return std::unexpected(TError(hop.Size()->Location, "HOP size must not be less than the slide"));
    }
    if ((*size + *slide - 1) / *slide > MaxHopWindowsPerRow) {
        return std::unexpected(TError(hop.Size()->Location,
            "HOP puts a row into more than " + std::to_string(MaxHopWindowsPerRow) + " windows"));
    }
    std::optional<uint64_t> offset;
    if (hop.Offset()) {
        auto value = HopConstant(context.Folder, hop.Offset(), "offset", bare);
        if (!value) {
            return std::unexpected(value.error());
        }
        if (*value >= *slide) {
            return std::unexpected(TError(hop.Offset()->Location, "HOP offset must be less than the slide"));
        }
        offset = *value;
    }

    auto labels = std::move(input->Labels);
    for (const auto& label : labels) {
        if (const auto bare = BareColumnName(label); bare == "window_start" || bare == "window_end") {
            return std::unexpected(TError("HOP input column " + bare + " clashes with the window column " + bare));
        }
    }
    auto qualifiedOnly = std::move(input->QualifiedOnly);
    auto windows = NQumir::MakeIntrusive<THopOperator>(
        types, std::move(input->Plan), **physical, *slide, *size, offset);
    // The window columns belong to the HOP relation, named `hop` without an alias, as a
    // table function in FROM is in PostgreSQL.
    const auto qualifier = hop.Alias.value_or("hop");
    if (hop.Alias) {
        for (auto& label : labels) {
            if (!label.empty()) {
                label = *hop.Alias + "." + BareColumnName(label);
            }
        }
        qualifiedOnly.clear();
    }
    labels.push_back(qualifier + ".window_start");
    labels.push_back(qualifier + ".window_end");
    auto projections = PassThroughProjections(*windows->OutputColumns());
    // The size literal takes the time type, which it fits for every window THopTask makes; beside a
    // TIMESTAMP it is an INTERVAL.
    auto sizeLiteral = IsTimestampType(bare)
        ? MakeIntervalLiteral(types, TLocation{}, static_cast<int64_t>(*size))
        : NQumir::MakeIntrusive<NAst::TNumberExpr>(TLocation{}, static_cast<int64_t>(*size), types);
    projections.push_back({
        .Name = THopOperator::WindowEndColumn,
        .Expression = NQumir::MakeIntrusive<NAst::TBinaryExpr>(TLocation{}, "+"_op,
            Ident({}, THopOperator::WindowStartColumn), std::move(sizeLiteral)),
    });
    TOperatorPtr plan = NQumir::MakeIntrusive<TProjectOperator>(types, std::move(windows), std::move(projections));
    if (auto annotated = Annotate(types, plan, context); !annotated) {
        return std::unexpected(annotated.error());
    }
    return TRelation{.Plan = std::move(plan), .Labels = std::move(labels), .QualifiedOnly = std::move(qualifiedOnly)};
}

std::expected<TRelation, TError> BuildTableRef(
    NQumir::NAst::TTypeFactory& types,
    NSql::TSqlTableRef* ref,
    TBuildContext& context)
{
    if (auto table = NSql::TMaybeNode<NSql::TSqlTableName>(ref)) {
        auto node = table.Cast();
        auto source = context.Sources(TableName(node->Name));
        if (!source) {
            return std::unexpected(source.error());
        }
        const auto qualifier = *ItemQualifier(ref);
        if (auto maybeSourceOp = TMaybeOp<TSourceOperator>(source->Plan)) {
            auto sourceOp = maybeSourceOp.Cast();
            sourceOp->SetAlias(types, SourceAlias(*node, context.SourceAliases));
            source->Labels.clear();
            for (const auto& column : sourceOp->TableSchema().Columns) {
                source->Labels.push_back(qualifier + "." + std::string(column.Name));
            }
            return source;
        }
        // A CTE inlined as a subplan: qualify its columns by the reference alias, or -
        // when referenced bare - by the CTE name, so `<cte>.col` references resolve
        // (otherwise the inlined columns stay bare and equi-joins over them drop their
        // keys, producing keyless cross joins).
        return AliasSubplan(types, std::move(*source), qualifier, context);
    }

    if (auto sub = NSql::TMaybeNode<NSql::TSqlSubqueryTable>(ref)) {
        auto node = sub.Cast();
        auto plan = BuildQuery(types, *node->Query(), context);
        if (!plan) {
            return plan;
        }
        if (node->ColumnAliases()) {
            plan = ApplyColumnAliases(types, std::move(*plan), node->ColumnAliases()->Items, context);
            if (!plan) {
                return plan;
            }
        }
        if (node->Alias) {
            return AliasSubplan(types, std::move(*plan), *node->Alias, context);
        }
        return plan;
    }

    if (auto hop = NSql::TMaybeNode<NSql::TSqlHop>(ref)) {
        return BuildHop(types, *hop.Cast(), context);
    }

    if (auto maybeJoin = NSql::TMaybeNode<NSql::TSqlJoin>(ref)) {
        auto join = maybeJoin.Cast();
        auto left = BuildTableRef(types, join->Left(), context);
        if (!left) {
            return std::unexpected(left.error());
        }
        auto right = BuildTableRef(types, join->Right(), context);
        if (!right) {
            return std::unexpected(right.error());
        }
        right = SeparateRight(types, *left, std::move(*right), context);
        if (!right) {
            return std::unexpected(right.error());
        }

        // The builder does not extract equi-keys from ON; the whole predicate
        // becomes a residual that the optimizer later turns into join keys.
        std::vector<TJoinKey> keys;
        NAst::TExprPtr residual;
        NSql::TSqlPtr<NSql::TJoinCondition> condition(join->Condition());
        if (join->Natural) {
            condition = NSql::MakeSql<NSql::TJoinCondition>();
            condition->UsingColumns() = NSql::MakeSql<NSql::TIdentList>();
            condition->UsingColumns()->Items = CommonColumns(*left, *right);
            if (condition->UsingColumns()->Items.empty()) {
                return std::unexpected(TError(join->NaturalLocation,
                    "No columns found to join on in NATURAL JOIN"));
            }
        }
        if (condition) {
            if (condition->On()) {
                if (auto window = FindWindowExprLocal(condition->On())) {
                    return std::unexpected(TError(window->Location,
                        "window functions are not allowed in JOIN conditions"));
                }
                if (HasSubquery(condition->On())) {
                    return std::unexpected(TError("subqueries are not supported yet"));
                }
                residual = condition->On();
                if (auto bound = TNameScope({*left, *right}).Bind(residual); !bound) {
                    return std::unexpected(bound.error());
                }
            } else if (condition->UsingColumns()) {
                for (const auto& column : condition->UsingColumns()->Items) {
                    auto leftKey = BindColumn(column, *left);
                    if (!leftKey) {
                        return std::unexpected(leftKey.error());
                    }
                    auto rightKey = BindColumn(column, *right);
                    if (!rightKey) {
                        return std::unexpected(rightKey.error());
                    }
                    keys.push_back({ .Left = *leftKey, .Right = *rightKey });
                }
            }
        }
        auto joined = JoinRelations(types, std::move(*left), std::move(*right), keys,
            MapJoinType(join->Type), std::move(residual));
        if (condition && condition->UsingColumns()) {
            return ShareUsingColumns(types, std::move(joined), keys, MapJoinType(join->Type), context);
        }
        return joined;
    }

    return std::unexpected(TError("unsupported table reference"));
}

std::expected<TRelation, TError> BuildFrom(
    NQumir::NAst::TTypeFactory& types,
    const NSql::TSqlFrom& from,
    TBuildContext& context)
{
    const auto items = from.Items();
    if (items.empty()) {
        return std::unexpected(TError("empty FROM"));
    }
    auto node = BuildTableRef(types, items[0], context);
    if (!node) {
        return std::unexpected(node.error());
    }
    TRelation result = std::move(*node);

    // Comma-separated tables become a left-deep cross-join tree; the WHERE
    // predicate stays a single top-level filter (equi-join extraction is an
    // optimizer pass).
    for (size_t i = 1; i < items.size(); ++i) {
        auto right = BuildTableRef(types, items[i], context);
        if (!right) {
            return std::unexpected(right.error());
        }
        right = SeparateRight(types, result, std::move(*right), context);
        if (!right) {
            return std::unexpected(right.error());
        }
        result = JoinRelations(types, std::move(result), std::move(*right), {}, EJoinType::Inner, nullptr);
    }
    return result;
}

NAst::TExprPtr Conjoin(const std::vector<NAst::TExprPtr>& parts) {
    NAst::TExprPtr result;
    for (const auto& part : parts) {
        result = result
            ? NQumir::MakeIntrusive<NAst::TBinaryExpr>(part->Location, NAst::TOperator("&&"), result, part)
            : part;
    }
    return result;
}

struct TDecorrelation {
    EJoinType Type;
    bool IsIn;
    NQumir::TIntrusivePtr<NSql::TSubqueryExpr> Subquery;
};

// Recognizes a WHERE conjunct that decorrelates into a semi/anti join:
// EXISTS / IN -> semi, NOT EXISTS / NOT IN -> anti.
std::optional<TDecorrelation> AsDecorrelation(const NAst::TExprPtr& conjunct) {
    NAst::TExprPtr inner = conjunct;
    bool negated = false;
    if (auto unary = NAst::TMaybeNode<NAst::TUnaryExpr>(inner); unary && unary.Cast()->Operator == "!") {
        negated = true;
        inner = unary.Cast()->Operand;
    }
    auto sub = NAst::TMaybeNode<NSql::TSubqueryExpr>(inner);
    if (!sub) {
        return std::nullopt;
    }
    using EKind = NSql::TSubqueryExpr::EKind;
    EKind kind = sub.Cast()->Form;
    if (kind != EKind::Exists && kind != EKind::In) {
        return std::nullopt;
    }
    return TDecorrelation{
        .Type = negated ? EJoinType::LeftAnti : EJoinType::LeftSemi,
        .IsIn = kind == EKind::In,
        .Subquery = NQumir::TIntrusivePtr<NSql::TSubqueryExpr>(sub.Cast()),
    };
}

// The FROM of an EXISTS subquery as the right input of `left`, its column names kept
// apart from those of `left`.
std::expected<TRelation, TError> BuildExistsFrom(
    NQumir::NAst::TTypeFactory& types,
    const NSql::TSqlSelect& select,
    const TRelation& left,
    TBuildContext& context)
{
    auto right = SubqueryRelation(left, BuildFrom(types, *select.From(), context));
    if (!right) {
        return std::unexpected(right.error());
    }
    return SeparateRight(types, left, std::move(*right), context);
}

// Binds an expression of an EXISTS subquery: its own columns shadow those of `outer`.
std::expected<void, TError> BindExistsExpr(NAst::TExprPtr& expr, const TRelation& right, const TRelation& outer) {
    const TNameScope outerScope({outer});
    return TNameScope({right}).Bind(expr, [&](NAst::TExprPtr& reference) {
        return outerScope.Resolve(reference);
    });
}

// EXISTS: the subquery's FROM becomes the right side and its WHERE (correlation
// plus local predicates) becomes the join residual.
std::expected<TRelation, TError> DecorrelateExists(
    NQumir::NAst::TTypeFactory& types,
    TRelation left,
    const NSql::TSubqueryExpr& subquery,
    EJoinType type,
    TBuildContext& context)
{
    auto maybeSelect = NSql::TMaybeNode<NSql::TSqlSelect>(subquery.Query->Body());
    if (!maybeSelect) {
        return std::unexpected(TError("expected a SELECT in EXISTS subquery"));
    }
    auto select = maybeSelect.Cast();
    if (subquery.Query->WithClause() || select->GroupBy() || select->Having()) {
        return std::unexpected(TError("aggregated/CTE EXISTS subquery is not supported yet"));
    }
    if (!select->From()) {
        return std::unexpected(TError("EXISTS subquery requires FROM"));
    }
    if (select->Where() && HasSubquery(select->Where())) {
        return std::unexpected(TError("nested subqueries are not supported yet"));
    }
    auto right = BuildExistsFrom(types, *select, left, context);
    if (!right) {
        return std::unexpected(right.error());
    }
    NAst::TExprPtr residual = select->Where();
    if (residual) {
        if (auto bound = BindExistsExpr(residual, *right, left); !bound) {
            return std::unexpected(bound.error());
        }
    }
    return JoinRelations(types, std::move(left), std::move(*right), {}, type, std::move(residual));
}

// When `operand IN (list)` can be NULL, the operand or the list column being
// nullable, `list` becomes one of two references to its plan, which the optimizer
// inlines or spools like a CTE referenced twice; the other one is returned for the
// counts. Otherwise IN is TRUE or FALSE, a match decides it, and none is returned.
std::expected<std::optional<TRelation>, TError> ShareNullableInList(
    NQumir::NAst::TTypeFactory& types,
    const NAst::TExprPtr& operand,
    const TRelation& node,
    TRelation& list,
    const TBuildContext& context)
{
    bool nullable = IsNullableType(list.Plan->OutputColumns()->Fields.front().second);
    if (!nullable) {
        try {
            nullable = IsNullableType(NKernel::AnnotateExprType(
                types, operand, *node.Plan->OutputColumns(), context.Annotation));
        } catch (const TError& error) {
            return std::unexpected(error);
        }
    }
    if (!nullable) {
        return std::nullopt;
    }
    auto definition = std::make_shared<TCteDefinition>();
    definition->OutputType = list.Plan->OutputColumns();
    definition->Plan = std::move(list.Plan);
    list.Plan = NQumir::MakeIntrusive<TCteRef>(types, definition);
    return TRelation{.Plan = NQumir::MakeIntrusive<TCteRef>(types, definition), .Labels = list.Labels};
}

// Joins the row and non-NULL counts of a one-column `list` onto `node` (a global
// aggregate, one row even for an empty list). Returns when an unmatched operand is
// NOT IN the list: the list is empty, or no NULL on either side; else IN is NULL.
std::expected<NAst::TExprPtr, TError> AttachInListFacts(
    NQumir::NAst::TTypeFactory& types,
    TRelation& node,
    TRelation list,
    const NAst::TExprPtr& operand,
    const TBuildContext& context)
{
    const auto value = ColumnNames(list.Plan).front();
    const std::vector<std::string> names{InternalName("in_list_rows"), InternalName("in_list_values")};
    auto counts = NQumir::MakeIntrusive<TAggregateOperator>(types, std::move(list.Plan),
        std::vector<std::string>{},
        std::vector<TAggregateSpec>{
            {.Name = names[0], .Func = "count"},
            {.Name = names[1], .Func = "count", .Arg = Ident({}, value)},
        },
        true);
    auto facts = SubqueryOutputs(types, node, Relation(std::move(counts)), names, context);
    if (!facts) {
        return std::unexpected(facts.error());
    }
    const auto columns = ColumnNames(facts->Plan);
    node = JoinRelations(types, std::move(node), std::move(*facts), {}, EJoinType::Left, nullptr);

    const auto location = operand->Location;
    auto binary = [&](const char* op, NAst::TExprPtr lhs, NAst::TExprPtr rhs) -> NAst::TExprPtr {
        return NQumir::MakeIntrusive<NAst::TBinaryExpr>(location, NAst::TOperator(op), std::move(lhs), std::move(rhs));
    };
    auto empty = binary("==", Ident(location, columns[0]),
        NQumir::MakeIntrusive<NAst::TNumberExpr>(location, static_cast<int64_t>(0), types));
    auto operandValid = NQumir::MakeIntrusive<NAst::TUnaryExpr>(
        location, NAst::TOperator("!"), Call(location, "qdb_is_null", {CloneExpr(operand)}));
    auto noNullValue = binary("==", Ident(location, columns[0]), Ident(location, columns[1]));
    return binary("||", std::move(empty), binary("&&", std::move(operandValid), std::move(noNullValue)));
}

// IN: build the subquery as a full plan and join on `operand == <its only column>`.
std::expected<TRelation, TError> DecorrelateIn(
    NQumir::NAst::TTypeFactory& types,
    TRelation left,
    const NSql::TSubqueryExpr& subquery,
    EJoinType type,
    TBuildContext& context)
{
    if (!subquery.Operand || HasSubquery(subquery.Operand)) {
        return std::unexpected(TError("unsupported IN operand"));
    }
    auto right = SubqueryRelation(left, BuildQuery(types, *subquery.Query, context));
    if (!right) {
        return std::unexpected(right.error());
    }
    const auto columns = ColumnNames(right->Plan);
    if (columns.size() != 1) {
        return std::unexpected(TError("IN subquery must return exactly one column"));
    }
    // The anti join keeps every unmatched row, but NOT IN is NULL for one whose
    // operand or list holds a NULL, unless the list is empty.
    std::optional<TRelation> counted;
    if (type == EJoinType::LeftAnti) {
        auto shared = ShareNullableInList(types, subquery.Operand, left, *right, context);
        if (!shared) {
            return std::unexpected(shared.error());
        }
        counted = std::move(*shared);
    }
    // Rename the subquery's output to a synthetic name so the residual's two sides
    // never share a name: otherwise `x IN (SELECT x ...)` yields `x == x`, which
    // key extraction drops entirely, leaving a keyless (unschedulable,
    // condition-less) semi-join. The name is internal - a semi/anti join exposes
    // only its left side.
    right = SubqueryOutputs(types, left, std::move(*right), {InternalName("in_" + columns.front())}, context);
    if (!right) {
        return std::unexpected(right.error());
    }
    // The operand was bound with the rest of the WHERE clause.
    auto column = Ident(subquery.Operand->Location, ColumnNames(right->Plan).front());
    auto residual = NQumir::MakeIntrusive<NAst::TBinaryExpr>(
        subquery.Operand->Location, NAst::TOperator("=="), subquery.Operand, std::move(column));
    auto joined = JoinRelations(types, std::move(left), std::move(*right), {}, type, std::move(residual));
    if (!counted) {
        return joined;
    }
    // The counts and their filter go above the anti join, so its left input stays
    // the FROM tree and the anti join can still sink below inner joins.
    auto decided = AttachInListFacts(types, joined, std::move(*counted), subquery.Operand, context);
    if (!decided) {
        return std::unexpected(decided.error());
    }
    joined.Plan = NQumir::MakeIntrusive<TFilterOperator>(types, std::move(joined.Plan), std::move(*decided));
    return joined;
}

// The names a subquery's FROM makes visible. A qualified reference is local iff its
// qualifier names a FROM item, whatever the item's columns are; a bare one iff a
// FROM item has a column of that name, so inner names shadow outer ones. Every
// other reference is outer.
struct TLocalSqlScope {
    std::unordered_set<std::string> Qualifiers;
    std::unordered_set<std::string> BareColumns;

    bool IsLocal(const std::string& name) const {
        const auto dot = name.rfind('.');
        return dot != std::string::npos
            ? Qualifiers.contains(name.substr(0, dot))
            : BareColumns.contains(name);
    }
};

// Table names visible to a FROM, scoped as BuildQuery scopes them: the CTEs of a
// query's own WITH shadow those of enclosing queries, which shadow `Sources`.
struct TSqlTableScope {
    const TRelationSources& Sources;
    const TSqlTableScope* Parent = nullptr;
    std::map<std::string, NSql::TSqlCte*> Ctes; // by lower-cased name
};

TSqlTableScope WithCtes(const TSqlTableScope& parent, const NSql::TSqlWithClause& with) {
    return {.Sources = parent.Sources, .Parent = &parent, .Ctes = CteMap(with)};
}

std::expected<void, TError> CollectLocalColumns(
    NSql::TSqlTableRef* ref,
    const TSqlTableScope& tables,
    TLocalSqlScope& out);

// The columns `qualifier.*` expands to: those of the FROM items it names.
std::expected<void, TError> CollectQualifiedColumns(
    NSql::TSqlTableRef* ref,
    const std::string& qualifier,
    const TSqlTableScope& tables,
    TLocalSqlScope& out)
{
    if (auto join = NSql::TMaybeNode<NSql::TSqlJoin>(ref)) {
        auto left = CollectQualifiedColumns(join.Cast()->Left(), qualifier, tables, out);
        if (!left) {
            return left;
        }
        return CollectQualifiedColumns(join.Cast()->Right(), qualifier, tables, out);
    }
    if (ItemQualifier(ref) == qualifier) {
        return CollectLocalColumns(ref, tables, out);
    }
    return {};
}

// Output names of a FROM subquery as the builder assigns them (ItemName). A star
// exposes the bare columns of the FROM items it expands.
std::expected<void, TError> CollectOutputNames(
    NSql::TSqlNode* body,
    const TSqlTableScope& tables,
    TLocalSqlScope& out)
{
    if (auto query = NSql::TMaybeNode<NSql::TSqlQuery>(body)) {
        if (const NSql::TSqlWithClause* with = query.Cast()->WithClause()) {
            return CollectOutputNames(query.Cast()->Body(), WithCtes(tables, *with), out);
        }
        return CollectOutputNames(query.Cast()->Body(), tables, out);
    }
    if (auto set = NSql::TMaybeNode<NSql::TSqlSetOp>(body)) {
        // A set operation is named by its first input.
        return CollectOutputNames(set.Cast()->Left(), tables, out);
    }
    if (auto select = NSql::TMaybeNode<NSql::TSqlSelect>(body)) {
        const auto items = select.Cast()->SelectList()->Items();
        for (size_t i = 0; i < items.size(); ++i) {
            const auto& item = *items[i];
            if (!item.Star) {
                if (item.ColumnAliases.empty()) {
                    out.BareColumns.insert(ItemName(item, i));
                } else {
                    out.BareColumns.insert(item.ColumnAliases.begin(), item.ColumnAliases.end());
                }
                continue;
            }
            if (!select.Cast()->From()) {
                continue; // BuildSelect rejects a star without FROM.
            }
            TLocalSqlScope expanded;
            for (auto* ref : select.Cast()->From()->Items()) {
                auto collected = item.StarPrefix.empty()
                    ? CollectLocalColumns(ref, tables, expanded)
                    : CollectQualifiedColumns(ref, TableName(item.StarPrefix), tables, expanded);
                if (!collected) {
                    return collected;
                }
            }
            out.BareColumns.insert(expanded.BareColumns.begin(), expanded.BareColumns.end());
        }
    }
    return {};
}

// The scope of a subquery's FROM item: base tables, CTEs and derived tables,
// recursing into joins. Used to tell a subquery's local columns from outer
// (correlated) ones.
std::expected<void, TError> CollectLocalColumns(
    NSql::TSqlTableRef* ref,
    const TSqlTableScope& tables,
    TLocalSqlScope& out)
{
    if (auto join = NSql::TMaybeNode<NSql::TSqlJoin>(ref)) {
        auto left = CollectLocalColumns(join.Cast()->Left(), tables, out);
        if (!left) {
            return left;
        }
        return CollectLocalColumns(join.Cast()->Right(), tables, out);
    }
    // The alias (or the name) distinguishes a local column of `item j`
    // (`j.i_category`) from an outer column of another alias of the same table.
    if (auto qualifier = ItemQualifier(ref)) {
        out.Qualifiers.insert(*qualifier);
    }
    if (auto table = NSql::TMaybeNode<NSql::TSqlTableName>(ref)) {
        const std::string name = TableName(table.Cast()->Name);
        const std::string key = ToLower(name);
        for (const auto* scope = &tables; scope; scope = scope->Parent) {
            if (auto cte = scope->Ctes.find(key); cte != scope->Ctes.end()) {
                if (const NSql::TIdentList* columns = cte->second->Columns()) {
                    out.BareColumns.insert(columns->Items.begin(), columns->Items.end());
                    return {};
                }
                // As in BuildQuery, a CTE body sees the WITH that declares it.
                return CollectOutputNames(cte->second->Query(), *scope, out);
            }
        }
        auto src = tables.Sources(name);
        if (!src) {
            return std::unexpected(src.error());
        }
        if (!src->Plan->OutputColumns()) {
            return std::unexpected(TError("subquery source '" + name + "' has unresolved columns"));
        }
        // A CTE of an enclosing query exposes its labels, not its physical names.
        for (const auto& label : src->Labels) {
            out.BareColumns.insert(BareColumnName(label));
        }
    } else if (auto derived = NSql::TMaybeNode<NSql::TSqlSubqueryTable>(ref)) {
        if (derived.Cast()->ColumnAliases()) {
            const auto& columns = derived.Cast()->ColumnAliases()->Items;
            out.BareColumns.insert(columns.begin(), columns.end());
        } else {
            return CollectOutputNames(derived.Cast()->Query(), tables, out);
        }
    }
    return {};
}

// The scope of the FROM of a subquery, with the subquery's own WITH in effect.
std::expected<TLocalSqlScope, TError> CollectSubqueryScope(
    const NSql::TSqlQuery& query,
    const NSql::TSqlFrom& from,
    const TRelationSources& sources)
{
    const TSqlTableScope enclosing{.Sources = sources};
    const auto tables = query.WithClause()
        ? WithCtes(enclosing, *query.WithClause())
        : enclosing;
    TLocalSqlScope local;
    for (auto* item : from.Items()) {
        if (auto collected = CollectLocalColumns(item, tables, local); !collected) {
            return std::unexpected(collected.error());
        }
    }
    return local;
}

using TCorrelation = std::pair<std::string, std::string>; // (outer, local)

// `expr` as a correlation equality: `outer_col == local_col` in either order.
std::optional<TCorrelation> AsCorrelation(
    const NAst::TExprPtr& expr,
    const TLocalSqlScope& local)
{
    auto binary = NAst::TMaybeNode<NAst::TBinaryExpr>(expr);
    if (!binary || binary.Cast()->Operator != "==") {
        return std::nullopt;
    }
    auto left = NAst::TMaybeNode<NAst::TIdentExpr>(binary.Cast()->Left());
    auto right = NAst::TMaybeNode<NAst::TIdentExpr>(binary.Cast()->Right());
    if (!left || !right) {
        return std::nullopt;
    }
    const std::string& ln = left.Cast()->Name;
    const std::string& rn = right.Cast()->Name;
    const bool lLocal = local.IsLocal(ln);
    const bool rLocal = local.IsLocal(rn);
    if (lLocal && !rLocal) {
        return TCorrelation{rn, ln};
    }
    if (rLocal && !lLocal) {
        return TCorrelation{ln, rn};
    }
    return std::nullopt;
}

// Collects correlation equalities (outer_col == local_col) anywhere in a subquery
// predicate, including inside OR and NOT.
void CollectCorrelations(
    const NAst::TExprPtr& expr,
    const TLocalSqlScope& local,
    std::vector<TCorrelation>& out)
{
    if (!expr) {
        return;
    }
    if (auto correlation = AsCorrelation(expr, local)) {
        out.push_back(std::move(*correlation));
        return;
    }
    if (auto call = NAst::TMaybeNode<NAst::TCallExpr>(expr)) {
        for (const auto& arg : call.Cast()->Args()) {
            CollectCorrelations(arg, local, out);
        }
        return;
    }
    for (auto& child : expr->MutableChildren()) {
        CollectCorrelations(child, local, out);
    }
}

// The correlation equalities that every row satisfying `expr` satisfies, in order
// of appearance and without repeats: those among its conjuncts, and those common to
// both branches of an OR. Only these may become grouping and join keys. An equality
// in one branch of an OR, as in `local = outer OR local2 = 1`, holds just for the
// rows of that branch.
std::vector<TCorrelation> RequiredCorrelations(
    const NAst::TExprPtr& expr,
    const TLocalSqlScope& local)
{
    if (auto correlation = AsCorrelation(expr, local)) {
        return {std::move(*correlation)};
    }
    auto binary = NAst::TMaybeNode<NAst::TBinaryExpr>(expr);
    if (!binary || (binary.Cast()->Operator != "&&" && binary.Cast()->Operator != "||")) {
        return {};
    }
    auto result = RequiredCorrelations(binary.Cast()->Left(), local);
    const auto right = RequiredCorrelations(binary.Cast()->Right(), local);
    if (binary.Cast()->Operator == "||") {
        std::erase_if(result, [&](const TCorrelation& correlation) {
            return std::ranges::find(right, correlation) == right.end();
        });
        return result;
    }
    for (const auto& correlation : right) {
        if (std::ranges::find(result, correlation) == result.end()) {
            result.push_back(correlation);
        }
    }
    return result;
}

// True if `expr` has a correlation equality that only some of its rows satisfy, one
// inside OR or NOT that RequiredCorrelations does not return.
bool HasConditionalCorrelation(const NAst::TExprPtr& expr, const TLocalSqlScope& local) {
    std::vector<TCorrelation> found;
    CollectCorrelations(expr, local, found);
    const auto required = RequiredCorrelations(expr, local);
    return std::ranges::any_of(found, [&](const TCorrelation& correlation) {
        return std::ranges::find(required, correlation) == required.end();
    });
}

// True if `query` returns exactly one row whatever its input and outer row: an
// aggregate without GROUP BY or HAVING, unless LIMIT 0 or OFFSET drop the row.
bool ReturnsOneRow(const NSql::TSqlQuery& query) {
    auto maybeSelect = NSql::TMaybeNode<NSql::TSqlSelect>(query.Body());
    if (!maybeSelect) {
        return false;
    }
    auto* select = maybeSelect.Cast();
    auto limit = LimitClause(query);
    if (select->GroupBy() || select->Having() || !select->SelectList()
        || !limit || (*limit && ((*limit)->Limit == 0 || (*limit)->Offset > 0)))
    {
        return false;
    }
    return std::ranges::any_of(select->SelectList()->Items(), [](const auto* item) {
        return HasAggregateCall(item->Expr());
    });
}

// A DATE key equals a DATE or a TIMESTAMP only, as in PostgreSQL. Typing accepts DATE
// against INTEGER, and the join whose key CoerceJoinKeys would check is not built.
void CheckDateKeys(
    NQumir::NAst::TTypeFactory& types,
    const NAst::TExprPtr& where,
    const NAst::TStructType& outer,
    const NAst::TStructType& inner,
    const TOperatorPtr& joined,
    const NKernel::TAnnotationContext& annotation)
{
    auto readsOnly = [](const NAst::TExprPtr& expr, const NAst::TStructType& input) {
        const auto names = FindUnboundVars(expr);
        return !names.empty() && std::ranges::all_of(names, [&](const std::string& name) {
            return std::ranges::any_of(input.Fields, [&](const auto& field) {
                return field.first == name;
            });
        });
    };
    std::vector<NAst::TExprPtr> conjuncts;
    FlattenConjuncts(where, conjuncts);
    for (const auto& conjunct : conjuncts) {
        auto maybeEquality = NAst::TMaybeNode<NAst::TBinaryExpr>(conjunct);
        if (!maybeEquality || maybeEquality.Cast()->Operator != "=="_op) {
            continue;
        }
        const auto& left = maybeEquality.Cast()->Left();
        const auto& right = maybeEquality.Cast()->Right();
        const bool key = (readsOnly(left, outer) && readsOnly(right, inner))
            || (readsOnly(left, inner) && readsOnly(right, outer));
        if (!key) {
            continue;
        }
        const auto leftType = NKernel::AnnotateExprType(types, left, *joined->OutputColumns(), annotation);
        const auto rightType = NKernel::AnnotateExprType(types, right, *joined->OutputColumns(), annotation);
        const auto dayOrInstant = [](const NAst::TTypePtr& type) {
            return IsDateType(type) || IsTimestampType(type);
        };
        if (IsDateType(leftType) != IsDateType(rightType) && !(dayOrInstant(leftType) && dayOrInstant(rightType))) {
            throw TError(left->Location,
                "operator does not exist: " + SqlTypeName(leftType) + " = " + SqlTypeName(rightType));
        }
    }
}

// The aggregate calls of the query level of `expr`, as HasAggregateCall finds them.
void CollectAggregateCalls(const NAst::TExprPtr& expr, std::vector<NAst::TExprPtr>& calls) {
    if (!expr) {
        return;
    }
    if (auto window = NAst::TMaybeNode<NSql::TWindowExpr>(expr)) {
        for (auto* input : WindowInputs(*window.Cast())) {
            CollectAggregateCalls(*input, calls);
        }
        return;
    }
    if (IsAggregateCall(expr)) {
        calls.push_back(expr);
        return;
    }
    for (const auto& child : expr->Children()) {
        CollectAggregateCalls(child, calls);
    }
}

// Types the bound select list of a one-row subquery as BuildSelect types a SELECT over
// its aggregate: TAggCollector replaces each aggregate call with its result column, typed
// from `schema`, and each item is typed over the results. A column of `right` left over
// is neither grouped nor aggregated.
std::expected<void, TError> TypeOneRowSelectList(
    NQumir::NAst::TTypeFactory& types,
    std::vector<NAst::TExprPtr>& items,
    const TRelation& right,
    const NAst::TStructType& schema,
    const NKernel::TAnnotationContext& annotation)
{
    TFreshNames names;
    for (const auto& [name, _] : schema.Fields) {
        names.Reserve(name);
    }
    TAggCollector collector(&schema, true, names, annotation);
    for (auto& item : items) {
        auto rewritten = collector.Rewrite(types, item);
        if (!rewritten) {
            return std::unexpected(rewritten.error());
        }
        item = std::move(*rewritten);
    }
    auto slots = collector.SlotTypes(types);
    if (!slots) {
        return std::unexpected(slots.error());
    }
    auto fields = schema.Fields;
    fields.insert(fields.end(), slots->begin(), slots->end());
    const auto* results = types.MakeStruct(std::move(fields));
    const auto rightColumns = ColumnNames(right.Plan);
    for (const auto& item : items) {
        // Typed first: var_samp(v), an unknown function, fails as one, not as an ungrouped v.
        if (!HasWindowExprLocal(item)) {
            try {
                NKernel::AnnotateExprType(types, item, *results, annotation);
            } catch (const TError& error) {
                return std::unexpected(error);
            }
        }
        for (const auto& ident : FindUnboundIdents(item)) {
            auto column = std::ranges::find(rightColumns, ident->Name);
            if (column == rightColumns.end()) {
                continue;
            }
            const auto& label = right.Labels[column - rightColumns.begin()];
            return std::unexpected(TError(ident->Location, "column " + (label.empty() ? ident->Name : label)
                + " must appear in GROUP BY or be used in an aggregate function"));
        }
    }
    return {};
}

// True if EXISTS over `query` folds: it returns one row whatever its outer row. Not for
// another shape, an aggregate of outer columns only, which belongs to the outer query,
// or a subquery that reads columns of a grouped outer query. Decided on names before
// anything is built, since building binds the FROM in place and the existing path
// builds it again.
std::expected<bool, TError> FoldsToTrue(
    const NSql::TSqlQuery& query,
    const TRelation& outer,
    bool outerGrouped,
    const TBuildContext& context)
{
    if (!ReturnsOneRow(query) || query.WithClause()) {
        return false;
    }
    auto* select = NSql::TMaybeNode<NSql::TSqlSelect>(query.Body()).Cast();
    const auto items = select->SelectList()->Items();
    const bool nested = HasSubquery(select->Where()) || std::ranges::any_of(items, [](const auto* item) {
        return item->Star || HasSubquery(item->Expr());
    });
    if (!select->From() || nested) {
        return false;
    }
    auto local = CollectSubqueryScope(query, *select->From(), context.Sources);
    if (!local) {
        return std::unexpected(local.error());
    }
    // count(*) reads no column, and a name of neither input is left for binding to report.
    const TNameScope outerScope({outer});
    auto isLocal = [&](const std::string& name) {
        return name != "*" && local->IsLocal(name);
    };
    auto isOuter = [&](const std::string& name) {
        if (name == "*" || isLocal(name)) {
            return false;
        }
        auto found = outerScope.Find(name, {});
        return !found || found->has_value();
    };
    auto readsOuter = [&](const NAst::TExprPtr& expr) {
        return std::ranges::any_of(FindUnboundVars(expr), isOuter);
    };
    std::vector<NAst::TExprPtr> calls;
    for (const auto* item : items) {
        CollectAggregateCalls(item->Expr(), calls);
    }
    const bool outerAggregate = std::ranges::any_of(calls, [&](const NAst::TExprPtr& call) {
        const auto names = FindUnboundVars(call);
        return std::ranges::any_of(names, isOuter) && std::ranges::none_of(names, isLocal);
    });
    const bool readsGrouped = outerGrouped && (readsOuter(select->Where())
        || std::ranges::any_of(items, [&](const auto* item) { return readsOuter(item->Expr()); }));
    return !outerAggregate && !readsGrouped;
}

// Binds and types a subquery that FoldsToTrue over `outer`, on copies of its WHERE and
// select list, so that its errors stay when it is folded.
std::expected<void, TError> BindOneRowSubquery(
    NQumir::NAst::TTypeFactory& types,
    const NSql::TSqlQuery& query,
    const TRelation& outer,
    TBuildContext& context)
{
    auto* select = NSql::TMaybeNode<NSql::TSqlSelect>(query.Body()).Cast();
    auto aliases = context.SourceAliases;
    auto right = BuildExistsFrom(types, *select, outer, context);
    // The plan built here is dropped, and so are the source aliases it took.
    context.SourceAliases = std::move(aliases);
    if (!right) {
        return std::unexpected(right.error());
    }
    std::vector<NAst::TExprPtr> list;
    for (const auto* item : select->SelectList()->Items()) {
        list.push_back(CloneExpr(item->Expr()));
        if (auto bound = BindExistsExpr(list.back(), *right, outer); !bound) {
            return bound;
        }
    }
    auto where = select->Where() ? CloneExpr(select->Where()) : nullptr;
    if (where) {
        if (auto bound = BindExistsExpr(where, *right, outer); !bound) {
            return bound;
        }
    }
    const auto joined = JoinRelations(types, outer, *right, {}, EJoinType::Inner, nullptr);
    const auto annotation = InputContext(context.Annotation, joined.Plan);
    if (where) {
        try {
            NKernel::AnnotateExprType(types, where, *joined.Plan->OutputColumns(), annotation);
            CheckDateKeys(types, where, *outer.Plan->OutputColumns(), *right->Plan->OutputColumns(), joined.Plan,
                annotation);
        } catch (const TError& error) {
            return std::unexpected(error);
        }
    }
    return TypeOneRowSelectList(types, list, *right, *joined.Plan->OutputColumns(), annotation);
}

// The slots of `expr` that hold a subquery, outside nested subqueries.
void CollectSubquerySlots(NAst::TExprPtr& expr, std::vector<NAst::TExprPtr*>& slots) {
    if (!expr) {
        return;
    }
    if (NAst::TMaybeNode<NSql::TSubqueryExpr>(expr)) {
        slots.push_back(&expr);
        return;
    }
    for (auto& child : expr->MutableChildren()) {
        CollectSubquerySlots(child, slots);
    }
}

// EXISTS over a subquery that returns one row is TRUE for any correlation. Folded
// after binding, so the subquery's errors stay, and before decorrelation, which
// plans only its FROM and WHERE. A conjunct folds all its subqueries or none: a TRUE
// beside a subquery that stays would change the shape the existing path plans, as in
// EXISTS OR EXISTS. General unnesting can drop this fold.
std::expected<NAst::TExprPtr, TError> FoldOneRowExists(
    NQumir::NAst::TTypeFactory& types,
    NAst::TExprPtr expr,
    const TRelation& outer,
    bool outerGrouped,
    TBuildContext& context)
{
    if (!expr) {
        return expr;
    }
    if (auto conjunction = NAst::TMaybeNode<NAst::TBinaryExpr>(expr);
        conjunction && conjunction.Cast()->Operator == "&&"_op)
    {
        for (auto& child : expr->MutableChildren()) {
            auto folded = FoldOneRowExists(types, child, outer, outerGrouped, context);
            if (!folded) {
                return folded;
            }
            child = std::move(*folded);
        }
        return expr;
    }
    std::vector<NAst::TExprPtr*> slots;
    CollectSubquerySlots(expr, slots);
    // The parser shares some subtrees, so a subquery may fill several slots.
    std::vector<const NSql::TSubqueryExpr*> subqueries;
    for (const auto* slot : slots) {
        const auto* subquery = NAst::TMaybeNode<NSql::TSubqueryExpr>(*slot).Cast();
        if (subquery->Form != NSql::TSubqueryExpr::EKind::Exists) {
            return expr;
        }
        if (std::ranges::contains(subqueries, subquery)) {
            continue;
        }
        auto folds = FoldsToTrue(*subquery->Query, outer, outerGrouped, context);
        if (!folds) {
            return std::unexpected(folds.error());
        }
        if (!*folds) {
            return expr;
        }
        subqueries.push_back(subquery);
    }
    for (const auto* subquery : subqueries) {
        if (auto bound = BindOneRowSubquery(types, *subquery->Query, outer, context); !bound) {
            return std::unexpected(bound.error());
        }
    }
    for (auto* slot : slots) {
        *slot = NQumir::MakeIntrusive<NAst::TNumberExpr>((*slot)->Location, true, types);
    }
    return expr;
}

// Replaces identifier leaves named in `replacements` with a copy of their
// expression, placed at the identifier's location. A call's callee names a
// function, not a column, so it is left alone.
void ReplaceIdents(
    NAst::TExprPtr& expr,
    const std::unordered_map<std::string, NAst::TExprPtr>& replacements)
{
    if (!expr) {
        return;
    }
    if (auto ident = NAst::TMaybeNode<NAst::TIdentExpr>(expr)) {
        if (auto it = replacements.find(ident.Cast()->Name); it != replacements.end()) {
            const auto location = expr->Location;
            expr = CloneExpr(it->second);
            expr->Location = location;
        }
        return;
    }
    if (auto call = NAst::TMaybeNode<NAst::TCallExpr>(expr)) {
        for (auto& arg : call.Cast()->Args()) {
            ReplaceIdents(arg, replacements);
        }
        return;
    }
    for (auto& child : expr->MutableChildren()) {
        ReplaceIdents(child, replacements);
    }
}

// A conjunct that is a disjunction of positive EXISTS subqueries (`exists(A) OR
// exists(B) [OR ...]`). Returns the EXISTS subqueries, or empty if the shape doesn't match.
std::vector<NQumir::TIntrusivePtr<NSql::TSubqueryExpr>> AsExistsOrDisjunction(
    const NAst::TExprPtr& conjunct)
{
    std::vector<NAst::TExprPtr> disjuncts;
    FlattenDisjuncts(conjunct, disjuncts);
    if (disjuncts.size() < 2) {
        return {};
    }
    std::vector<NQumir::TIntrusivePtr<NSql::TSubqueryExpr>> existsList;
    for (const auto& d : disjuncts) {
        auto sub = NAst::TMaybeNode<NSql::TSubqueryExpr>(d);
        if (!sub || sub.Cast()->Form != NSql::TSubqueryExpr::EKind::Exists) {
            return {};
        }
        existsList.emplace_back(sub.Cast());
    }
    return existsList;
}

// `exists(A) OR exists(B) OR ...`, where every EXISTS is correlated to the SAME outer
// column by a single equality, is equivalent to `outer IN (A_key UNION ALL B_key ...)`:
// a row satisfies the OR iff its outer key matches any branch. Each branch's correlation
// is neutralized and its inner key projected under a common name; the union feeds one
// left-semi join. Returns nullopt when the shape isn't supported (caller falls back).
std::expected<std::optional<TRelation>, TError> DecorrelateExistsOr(
    NQumir::NAst::TTypeFactory& types,
    const TRelation& left,
    const std::vector<NQumir::TIntrusivePtr<NSql::TSubqueryExpr>>& existsList,
    TBuildContext& context)
{
    std::optional<std::string> outerKey;
    std::vector<TOperatorPtr> branches;
    for (const auto& sub : existsList) {
        auto maybeSelect = NSql::TMaybeNode<NSql::TSqlSelect>(sub->Query->Body());
        if (!maybeSelect) {
            return std::optional<TRelation>{};
        }
        auto select = maybeSelect.Cast();
        // A branch is built from its FROM alone, as in DecorrelateExists, so it cannot
        // carry its own WITH.
        if (sub->Query->WithClause() || select->GroupBy() || select->Having() || !select->From()
            || !select->Where() || HasSubquery(select->Where()))
        {
            return std::optional<TRelation>{};
        }
        auto local = CollectSubqueryScope(*sub->Query, *select->From(), context.Sources);
        if (!local) {
            return std::unexpected(local.error());
        }
        // The branch's correlation must hold for all its rows to become the key.
        if (HasConditionalCorrelation(select->Where(), *local)) {
            return std::unexpected(TError(
                sub->Location, "correlated equality inside OR or NOT is not supported"));
        }
        const auto corrs = RequiredCorrelations(select->Where(), *local);
        if (corrs.size() != 1) {
            return std::optional<TRelation>{}; // need exactly one correlation
        }
        const auto& [outer, inner] = corrs.front();
        if (!outerKey) {
            outerKey = outer;
        } else if (*outerKey != outer) {
            return std::optional<TRelation>{}; // branches must share the outer key
        }
        auto body = SubqueryRelation(left, BuildFrom(types, *select->From(), context));
        if (!body) {
            return std::unexpected(body.error());
        }
        auto where = CloneExpr(select->Where());
        ReplaceIdents(where, {{outer, Ident({}, inner)}}); // correlation -> inner=inner (tautology)
        NAst::TExprPtr key = Ident(sub->Location, inner);
        const TNameScope scope({*body});
        for (auto* expression : {&where, &key}) {
            if (auto bound = scope.Bind(*expression); !bound) {
                return std::unexpected(bound.error());
            }
        }
        TOperatorPtr filtered = NQumir::MakeIntrusive<TFilterOperator>(types, std::move(body->Plan), std::move(where));
        std::vector<TProjectionSpec> projs{
            { .Name = InternalName("exists_key"), .Expression = std::move(key) }};
        branches.push_back(NQumir::MakeIntrusive<TProjectOperator>(
            types, std::move(filtered), std::move(projs)));
        if (auto annotated = Annotate(types, branches.back(), context); !annotated) {
            return std::unexpected(annotated.error());
        }
    }
    auto un = Relation(NQumir::MakeIntrusive<TUnionAllOperator>(types, std::move(branches)));
    if (auto annotated = Annotate(types, un.Plan, context); !annotated) {
        return std::unexpected(annotated.error());
    }
    auto outer = BindColumn(*outerKey, left);
    if (!outer) {
        return std::unexpected(outer.error());
    }
    auto right = SeparateRight(types, left, std::move(un), context);
    if (!right) {
        return std::unexpected(right.error());
    }
    // Keyed left-semi (not a residual) so cost-based join reordering, which runs before
    // equi-key extraction, sees this as an equi-join and does not cross-join around it.
    std::vector<TJoinKey> keys{ TJoinKey{ *outer, ColumnNames(right->Plan).front() } };
    return std::optional<TRelation>{
        JoinRelations(types, left, std::move(*right), std::move(keys), EJoinType::LeftSemi, nullptr)};
}

// True if any identifier leaf is not a local column (a leftover outer reference not
// covered by a correlation equality - that shape we cannot decorrelate).
bool HasUnmappedOuter(
    const NAst::TExprPtr& expr,
    const TLocalSqlScope& local)
{
    for (const auto& name : FindUnboundVars(expr)) {
        if (!local.IsLocal(name)) {
            return true;
        }
    }
    return false;
}

// True if `expr` reads only constants and the local columns of `correlation`,
// so it has one value per outer binding.
bool ReadsOnlyCorrelation(
    const NAst::TExprPtr& expr,
    const std::vector<TCorrelation>& correlation,
    const TLocalSqlScope& local)
{
    if (!expr || HasSubquery(expr) || HasWindowExprLocal(expr)) {
        return false;
    }
    // A bare local name and a qualified one reach the same column.
    auto sameColumn = [](const std::string& a, const std::string& b) {
        return a == b
            || ((!a.contains('.') || !b.contains('.')) && BareColumnName(a) == BareColumnName(b));
    };
    return std::ranges::all_of(FindUnboundVars(expr), [&](const std::string& name) {
        return local.IsLocal(name) && std::ranges::any_of(correlation, [&](const TCorrelation& pair) {
            return sameColumn(name, pair.second);
        });
    });
}

// The grouped rewrite must recover COUNT's identity before evaluating the
// scalar expression or HAVING; a missing group is not a NULL COUNT value.
NAst::TExprPtr RestoreCorrelatedCountDefaults(
    NAst::TExprPtr expr,
    const std::unordered_map<std::string, NAst::TExprPtr>& replacements)
{
    if (!expr) {
        return expr;
    }
    if (auto ident = NAst::TMaybeNode<NAst::TIdentExpr>(expr)) {
        if (auto it = replacements.find(ident.Cast()->Name); it != replacements.end()) {
            return CloneExpr(it->second);
        }
    }
    for (auto& child : expr->MutableChildren()) {
        child = RestoreCorrelatedCountDefaults(child, replacements);
    }
    return expr;
}

// A correlated ungrouped aggregate subquery whose COUNT identity is recovered
// above the join: the grouped plan is cut below its projection and HAVING, they
// are evaluated on the aggregate states after the LEFT join.
struct TCorrelatedCount {
    TOperatorPtr States;                 // correlation keys, then one state per aggregate
    std::vector<std::string> Aggregates; // aggregate output names
    std::vector<bool> EmptyIsZero;
    NAst::TExprPtr Value;                // over the aggregate output names
    NAst::TExprPtr Having;               // over the aggregate output names, may be null
};

std::optional<TCorrelatedCount> SplitCorrelatedCount(
    NQumir::NAst::TTypeFactory& types,
    const TOperatorPtr& plan,
    size_t correlationCount)
{
    auto project = TMaybeOp<TProjectOperator>(plan);
    if (!project) {
        return std::nullopt;
    }
    auto input = project.Cast()->Input();
    auto having = TMaybeOp<TFilterOperator>(input);
    auto aggregate = TMaybeOp<TAggregateOperator>(having ? having.Cast()->Input() : input);
    if (!aggregate || !std::ranges::any_of(aggregate.Cast()->Aggs(), [](const auto& agg) {
        return agg.Func == "count" || agg.EmptyIsZero;
    })) {
        return std::nullopt;
    }

    TCorrelatedCount split;
    std::vector<TProjectionSpec> states(
        project.Cast()->Projections().begin(),
        project.Cast()->Projections().begin() + correlationCount);
    for (const auto& agg : aggregate.Cast()->Aggs()) {
        states.push_back({.Name = agg.Name, .Expression = Ident({}, agg.Name)});
        split.Aggregates.push_back(agg.Name);
        split.EmptyIsZero.push_back(agg.Func == "count" || agg.EmptyIsZero);
    }
    split.Value = CloneExpr(project.Cast()->Projections().back().Expression);
    if (having) {
        split.Having = CloneExpr(having.Cast()->Predicate());
    }
    split.States = NQumir::MakeIntrusive<TProjectOperator>(types, aggregate.Cast(), std::move(states));
    return split;
}

// The scalar value over the joined state columns `states`, in the order of
// `split.Aggregates`.
NAst::TExprPtr RestoreCorrelatedCount(
    NQumir::NAst::TTypeFactory& types,
    const TCorrelatedCount& split,
    const std::vector<std::string>& states)
{
    std::unordered_map<std::string, NAst::TExprPtr> replacements;
    for (size_t i = 0; i < states.size(); ++i) {
        NAst::TExprPtr value = Ident({}, states[i]);
        if (split.EmptyIsZero[i]) {
            value = Call({}, "coalesce", {
                std::move(value),
                NQumir::MakeIntrusive<NAst::TNumberExpr>(TLocation{}, static_cast<int64_t>(0), types),
            });
        }
        replacements.emplace(split.Aggregates[i], std::move(value));
    }
    auto value = RestoreCorrelatedCountDefaults(CloneExpr(split.Value), replacements);
    if (split.Having) {
        // Evaluate HAVING on the recovered aggregate values. A rejected group
        // means an empty scalar subquery, whose result is NULL, even for COUNT.
        auto condition = RestoreCorrelatedCountDefaults(CloneExpr(split.Having), replacements);
        const auto location = value->Location;
        value = NQumir::MakeIntrusive<NAst::TIfExpr>(
            location,
            Call({}, "qdb_is_true", {std::move(condition)}),
            std::move(value), Call({}, "qdb_sql_null", {}));
    }
    return value;
}

// The scalar and IN subqueries extracted from the expressions of one SELECT, whose
// columns are numbered apart. The parser shares the operand of BETWEEN or of a
// simple CASE between its comparisons, so each subquery is extracted once and
// referenced by all of them.
struct TExtractedSubqueries {
    int Counter = 0;
    // Keyed by the node alone: a shared node sits only under comparisons, which read
    // its value, so a truth-only marker is never reused where the value is read.
    std::unordered_map<const NSql::TSubqueryExpr*, NAst::TExprPtr> Columns;
};

// Replaces each scalar subquery in a bound expression with a reference to a fresh
// column. An uncorrelated subquery is broadcast onto `node` by a keyless join: a
// LEFT join, so that a subquery with no row yields NULL. Correlated subqueries are
// decorrelated: the subquery returns its correlation columns, grouped by them when
// it aggregates, and is LEFT-joined onto `node` on them (Apply elimination). Where
// a filter above rejects the NULL value, outer-join simplification turns either
// join into an inner one. `truthOnly`: only whether `expr` is TRUE matters, as for
// a WHERE or HAVING conjunct and a CASE WHEN condition.
std::expected<NAst::TExprPtr, TError> ExtractScalarSubqueries(
    NQumir::NAst::TTypeFactory& types,
    NAst::TExprPtr expr,
    TRelation& node,
    TBuildContext& context,
    TExtractedSubqueries& extracted,
    bool truthOnly)
{
    if (!expr) {
        return expr;
    }
    if (auto sub = NAst::TMaybeNode<NSql::TSubqueryExpr>(expr)) {
        auto scalar = sub.Cast();
        if (auto found = extracted.Columns.find(scalar); found != extracted.Columns.end()) {
            return CloneExpr(found->second);
        }
        auto extract = [&](NAst::TExprPtr replacement) {
            extracted.Columns.emplace(scalar, CloneExpr(replacement));
            return replacement;
        };
        if (scalar->Form == NSql::TSubqueryExpr::EKind::In) {
            // An uncorrelated IN-subquery nested inside a boolean expression (e.g. one
            // side of an OR) cannot be a semi-join - that would drop rows the OR keeps.
            // Rewrite it as a mark join: LEFT-join `node` to the DISTINCT subquery on
            // the IN key, then replace `x IN (subquery)` with `marker IS NOT NULL`.
            if (!scalar->Operand || HasSubquery(scalar->Operand)) {
                return std::unexpected(TError("unsupported IN operand"));
            }
            // Only uncorrelated IN is supported here: a correlated body would leave
            // outer columns unbound in the standalone subquery plan.
            if (auto sel = NSql::TMaybeNode<NSql::TSqlSelect>(scalar->Query->Body());
                sel && sel.Cast()->From() && sel.Cast()->Where())
            {
                auto local = CollectSubqueryScope(*scalar->Query, *sel.Cast()->From(), context.Sources);
                if (!local) {
                    return std::unexpected(local.error());
                }
                if (HasUnmappedOuter(sel.Cast()->Where(), *local)) {
                    return std::unexpected(TError(expr->Location,
                        "correlated IN subquery in a boolean expression is not supported"));
                }
            }
            auto plan = SubqueryRelation(node, BuildQuery(types, *scalar->Query, context));
            if (!plan) {
                return std::unexpected(plan.error());
            }
            if (ColumnNames(plan->Plan).size() != 1) {
                return std::unexpected(TError("IN subquery must return exactly one column"));
            }
            // The marker gives FALSE for every miss, but IN is NULL for a miss whose
            // operand or list holds a NULL, unless the list is empty. Where only TRUE
            // matters, the marker is exact.
            std::optional<TRelation> counted;
            if (!truthOnly) {
                auto shared = ShareNullableInList(types, scalar->Operand, node, *plan, context);
                if (!shared) {
                    return std::unexpected(shared.error());
                }
                counted = std::move(*shared);
            }
            auto right = SubqueryOutputs(
                types, node, std::move(*plan), {InternalName("in_mark_" + std::to_string(extracted.Counter++))}, context);
            if (!right) {
                return std::unexpected(right.error());
            }
            const auto markName = ColumnNames(right->Plan).front();
            // Dedup so each outer row matches at most one right row (no duplication).
            auto distinct = ApplyDistinct(types, std::move(*right), { markName }, context);
            if (!distinct) {
                return std::unexpected(distinct.error());
            }
            // Left join null-extends `markName` to NULL on non-match - the marker.
            std::vector<TJoinKey> keys;
            NAst::TExprPtr residual;
            if (auto ident = NAst::TMaybeNode<NAst::TIdentExpr>(scalar->Operand)) {
                keys.push_back(TJoinKey{ ident.Cast()->Name, markName });
            } else {
                residual = NQumir::MakeIntrusive<NAst::TBinaryExpr>(
                    scalar->Operand->Location, NAst::TOperator("=="),
                    scalar->Operand, Ident(scalar->Operand->Location, markName));
            }
            node = JoinRelations(types, std::move(node), std::move(*distinct), std::move(keys),
                EJoinType::Left, std::move(residual));
            // `!(qdb_is_null(marker))` is TRUE exactly where IN is TRUE.
            NAst::TExprPtr matched = NQumir::MakeIntrusive<NAst::TUnaryExpr>(
                expr->Location, NAst::TOperator("!"),
                Call(expr->Location, "qdb_is_null", { Ident(expr->Location, markName) }));
            if (!counted) {
                return extract(std::move(matched));
            }
            auto decided = AttachInListFacts(types, node, std::move(*counted), scalar->Operand, context);
            if (!decided) {
                return std::unexpected(decided.error());
            }
            // CASE WHEN matched THEN TRUE WHEN the counts decide a miss THEN FALSE END.
            auto miss = NQumir::MakeIntrusive<NAst::TIfExpr>(expr->Location,
                Call(expr->Location, "qdb_is_true", { std::move(*decided) }),
                NQumir::MakeIntrusive<NAst::TNumberExpr>(expr->Location, false, types),
                Call(expr->Location, "qdb_sql_null", {}));
            return extract(NQumir::MakeIntrusive<NAst::TIfExpr>(expr->Location, std::move(matched),
                NQumir::MakeIntrusive<NAst::TNumberExpr>(expr->Location, true, types), std::move(miss)));
        }
        if (scalar->Form != NSql::TSubqueryExpr::EKind::Scalar) {
            return std::unexpected(TError(expr->Location,
                "subquery is not supported in this position"));
        }

        auto maybeSelect = NSql::TMaybeNode<NSql::TSqlSelect>(scalar->Query->Body());
        if (maybeSelect && maybeSelect.Cast()->From() && maybeSelect.Cast()->Where()) {
            auto sel = maybeSelect.Cast();
            auto scope = CollectSubqueryScope(*scalar->Query, *sel->From(), context.Sources);
            if (!scope) {
                return std::unexpected(scope.error());
            }
            const auto& local = *scope;

            // Correlation = an equality with one local and one outer column that the
            // whole predicate requires; it becomes a grouping and a join key.
            const auto correlation = RequiredCorrelations(sel->Where(), local);
            // An outer column left after the rewrite cannot be bound in the subquery.
            // When it is in an equality inside OR or NOT, that correlation holds only
            // for some rows, and lifting it as a key would drop the rows of the other
            // branch.
            // TODO: general unnesting (#158) decorrelates such predicates.
            auto unsupported = [&](const char* message) {
                return HasConditionalCorrelation(sel->Where(), local)
                    ? TError(expr->Location, "correlated equality inside OR or NOT is not supported")
                    : TError(message);
            };

            if (!correlation.empty()) {
                int id = extracted.Counter++;
                // The correlation columns identify the rows of one outer binding:
                // an aggregate body is grouped by them, a plain one returns them.
                const bool aggregated = sel->GroupBy() || sel->Having()
                    || std::ranges::any_of(sel->SelectList()->Items(), [](const auto* item) {
                        return HasAggregateCall(item->Expr());
                    });
                // DISTINCT over values of the binding is its grouping by them:
                // at most one row per binding.
                const bool distinctBinding = !aggregated
                    && sel->Quantifier == NSql::ESetQuantifier::Distinct
                    && std::ranges::all_of(sel->SelectList()->Items(), [&](const auto* item) {
                        return ReadsOnlyCorrelation(item->Expr(), correlation, local);
                    });
                const bool grouped = aggregated || distinctBinding;
                const bool ungrouped = aggregated && !sel->GroupBy();
                auto limit = LimitClause(*scalar->Query);
                if (!limit) {
                    return std::unexpected(limit.error());
                }
                // An ungrouped aggregate has one row per binding, which LIMIT and
                // OFFSET keep or drop.
                bool empty = false;
                if (ungrouped) {
                    empty = *limit && ((*limit)->Limit == 0 || (*limit)->Offset > 0);
                    scalar->Query->Limit() = nullptr;
                    scalar->Query->Offset() = nullptr;
                } else if (!distinctBinding && (*limit ? (*limit)->Limit > 1 : !grouped)) {
                    // TODO: a run-time check for more than one row per binding (#156);
                    // a grouped body without LIMIT is not checked yet either.
                    return std::unexpected(TError(expr->Location,
                        "correlated scalar subquery that may return more than one row is not supported"));
                } else if (!aggregated && std::ranges::any_of(sel->SelectList()->Items(), [](const auto* item) {
                    return HasWindowExprLocal(item->Expr());
                })) {
                    // TODO: windows of a correlated body need per-binding partitions (#689).
                    return std::unexpected(TError(expr->Location,
                        "window function in a correlated scalar subquery is not supported"));
                }
                if (grouped && !sel->GroupBy()) {
                    sel->GroupBy() = NSql::MakeSql<NSql::TSqlGroupBy>();
                }
                std::vector<NSql::TSqlNodePtr> prepend;
                std::vector<std::string> outputs;
                std::vector<std::string> outerColumns;
                std::unordered_map<std::string, NAst::TExprPtr> outerToLocal;
                for (size_t k = 0; k < correlation.size(); ++k) {
                    const auto& [outerCol, localCol] = correlation[k];
                    std::string corrName =
                        InternalName("corr_" + std::to_string(id) + "_" + std::to_string(k));
                    auto item = NSql::MakeSql<NSql::TSqlSelectItem>();
                    item->Expr() = Ident({}, localCol);
                    item->Alias = corrName;
                    prepend.push_back(std::move(item));
                    if (grouped) {
                        sel->GroupBy()->ClauseChildren.push_back(
                            NSql::MakeSql<NSql::TSqlGroupingExprOrList>(Ident({}, localCol)));
                    }
                    auto outer = BindColumn(outerCol, node);
                    if (!outer) {
                        return std::unexpected(outer.error());
                    }
                    outerColumns.push_back(std::move(*outer));
                    outputs.push_back(std::move(corrName));
                    outerToLocal[outerCol] = Ident({}, localCol);
                }
                auto& items = sel->SelectList()->ClauseChildren;
                items.insert(items.begin(), prepend.begin(), prepend.end());
                sel->SelectList()->HelperItems += prepend.size();
                // Rewrite outer refs to their correlated local columns: a correlation
                // buried in a disjunction (`a = out AND P1) OR (a = out AND P2)`)
                // becomes fully local; the correlation itself is enforced by the
                // group-by + join keys above.
                ReplaceIdents(sel->Where(), outerToLocal);
                if (HasUnmappedOuter(sel->Where(), local)) {
                    return std::unexpected(
                        unsupported("unsupported correlated subquery (outer column outside an equality)"));
                }

                auto plan = SubqueryRelation(
                    node, BuildQuery(types, *scalar->Query, context, nullptr, correlation.size()));
                if (!plan) {
                    return std::unexpected(plan.error());
                }
                if (ColumnNames(plan->Plan).size() != correlation.size() + 1) {
                    return std::unexpected(
                        TError("correlated scalar subquery must return one value"));
                }
                if (empty) {
                    plan->Plan = NQumir::MakeIntrusive<TLimitOperator>(types, std::move(plan->Plan), 0);
                }
                std::optional<TCorrelatedCount> counts;
                if (ungrouped && !empty) {
                    counts = SplitCorrelatedCount(types, plan->Plan, correlation.size());
                }
                if (counts) {
                    // The states replace the scalar column; the COUNT identity,
                    // the projection and HAVING are evaluated above the join.
                    auto states = Relation(std::move(counts->States));
                    if (auto annotated = Annotate(types, states.Plan, context); !annotated) {
                        return std::unexpected(annotated.error());
                    }
                    for (size_t i = 0; i < counts->Aggregates.size(); ++i) {
                        outputs.push_back(InternalName(
                            "scalar_" + std::to_string(id) + "_state_" + std::to_string(i)));
                    }
                    plan = std::move(states);
                } else {
                    outputs.push_back(InternalName("scalar_" + std::to_string(id)));
                }
                auto right = SubqueryOutputs(types, node, std::move(*plan), std::move(outputs), context);
                if (!right) {
                    return std::unexpected(right.error());
                }
                const auto columns = ColumnNames(right->Plan);
                std::vector<TJoinKey> joinKeys;
                for (size_t k = 0; k < outerColumns.size(); ++k) {
                    joinKeys.push_back({ .Left = outerColumns[k], .Right = columns[k] });
                }
                // LEFT join preserves outer rows; a missing match yields NULL, so
                // the surrounding comparison filters the row out (SQL semantics).
                node = JoinRelations(
                    types, std::move(node), std::move(*right), std::move(joinKeys), EJoinType::Left, nullptr);
                if (counts) {
                    return extract(RestoreCorrelatedCount(types, *counts,
                        {columns.begin() + correlation.size(), columns.end()}));
                }
                return extract(Ident(expr->Location, columns.back()));
            }

            // Correlation present but not liftable to an equi-key (a non-equality
            // correlation, or an equality that isn't ident==ident): the outer column
            // would be left unbound in the subquery. Fail loudly rather than silently
            // cross-joining and dropping rows.
            if (HasUnmappedOuter(sel->Where(), local)) {
                return std::unexpected(unsupported(
                    "unsupported correlated scalar subquery "
                    "(correlation must be an equality between subquery and outer columns)"));
            }
        }

        // Uncorrelated: the subquery's row is broadcast to every row of `node`.
        auto plan = SubqueryRelation(node, BuildQuery(types, *scalar->Query, context));
        if (!plan) {
            return std::unexpected(plan.error());
        }
        if (ColumnNames(plan->Plan).size() != 1) {
            return std::unexpected(TError("scalar subquery must return exactly one column"));
        }
        auto right = SubqueryOutputs(
            types, node, std::move(*plan), {InternalName("scalar_" + std::to_string(extracted.Counter++))}, context);
        if (!right) {
            return std::unexpected(right.error());
        }
        const auto column = ColumnNames(right->Plan).front();
        right->Plan->AtMostOneRow = true;
        node = JoinRelations(types, std::move(node), std::move(*right), {}, EJoinType::Left, nullptr);
        return extract(Ident(expr->Location, column));
    }
    // Only TRUE matters in an operand of AND or OR at such a place, and in the
    // argument of qdb_is_true (a CASE WHEN condition). `!`, comparisons and other
    // calls tell FALSE from NULL.
    bool childTruthOnly = false;
    if (auto binary = NAst::TMaybeNode<NAst::TBinaryExpr>(expr)) {
        const auto op = binary.Cast()->Operator;
        childTruthOnly = truthOnly && (op == "&&"_op || op == "||"_op);
    } else if (auto call = NAst::TMaybeNode<NAst::TCallExpr>(expr)) {
        auto callee = NAst::TMaybeNode<NAst::TIdentExpr>(call.Cast()->Callee());
        childTruthOnly = callee && callee.Cast()->Name == "qdb_is_true";
    }
    for (auto& child : expr->MutableChildren()) {
        auto rewritten = ExtractScalarSubqueries(types, child, node, context, extracted, childTruthOnly);
        if (!rewritten) {
            return std::unexpected(rewritten.error());
        }
        child = std::move(*rewritten);
    }
    return expr;
}

// Extracts the subqueries in the aggregate arguments of a bound `expr` onto
// `node`, the aggregate input, in place. An aggregate argument is evaluated once
// per input row, and so is a subquery in it; the aggregate then reads the
// extracted column. A subquery outside an aggregate reads the aggregated rows and
// is extracted above the aggregate, with HAVING and the projections. Aggregates
// are found as HasAggregateCall finds them. Any other subquery of a window reads
// the window input, which in an aggregated SELECT is the aggregate output; it is
// not supported yet.
std::expected<void, TError> ExtractAggregateArgumentSubqueries(
    NQumir::NAst::TTypeFactory& types,
    const NAst::TExprPtr& expr,
    TRelation& node,
    TBuildContext& context,
    TExtractedSubqueries& extracted)
{
    if (!expr) {
        return {};
    }
    if (auto window = NAst::TMaybeNode<NSql::TWindowExpr>(expr)) {
        for (auto* input : WindowInputs(*window.Cast())) {
            if (auto done = ExtractAggregateArgumentSubqueries(types, *input, node, context, extracted); !done) {
                return done;
            }
        }
        if (auto subquery = FindSubquery(expr)) {
            return std::unexpected(TError(subquery->Location,
                "subquery in a window function is not supported"));
        }
        return {};
    }
    if (IsAggregateCall(expr)) {
        for (auto& arg : NAst::TMaybeNode<NAst::TCallExpr>(expr).Cast()->Args()) {
            auto rewritten = ExtractScalarSubqueries(types, arg, node, context, extracted, false);
            if (!rewritten) {
                return std::unexpected(rewritten.error());
            }
            arg = std::move(*rewritten);
        }
        return {};
    }
    for (const auto& child : expr->Children()) {
        if (auto done = ExtractAggregateArgumentSubqueries(types, child, node, context, extracted); !done) {
            return done;
        }
    }
    return {};
}

// Builds the aggregate of an aggregated SELECT over its input `node`: binds the
// GROUP BY keys (a name missing from the input falls back to a SELECT alias) and
// realizes the specs taken from `collector`; with no group keys the aggregate is
// global. `collector` must be built over the output schema of `node`, with affine
// rewriting disabled when `grouping` has several sets, and take its slot names from
// `names`, which also names the materialized arguments and partial aggregates.
// `projections` and `having` are bound against `node`, already reference the
// collector's aggregate columns and are rewritten onto computed group keys and
// GROUPING() values. A GROUP BY position names one of the `positioned` outputs
// of `projections`. `windowing` is that of `node`.
std::expected<TRelation, TError> BuildAggregate(
    NQumir::NAst::TTypeFactory& types,
    TRelation node,
    EWindowing windowing,
    TAggCollector& collector,
    TFreshNames& names,
    std::optional<TGroupingParse> grouping,
    const std::unordered_map<std::string, NAst::TExprPtr>& selectAliases,
    const std::unordered_set<std::string>& ambiguousSelectAliases,
    std::vector<TProjectionSpec>& projections,
    const TPositionedOutputs& positioned,
    NAst::TExprPtr& having,
    const TBuildContext& context)
{
    std::vector<TGroupKey> groupKeys;
    std::vector<std::vector<size_t>> groupingSets;
    bool hasGroupingSyntax = false;
    if (grouping) {
        groupKeys = std::move(grouping->Keys);
        groupingSets = std::move(grouping->Sets);
        hasGroupingSyntax = grouping->HasGroupingSyntax;
    }
    // A single set over all keys is a plain aggregate; >1 set needs the kernel's
    // grouping-sets machinery (keys become nullable, masked per set).
    const bool multiSet = groupingSets.size() > 1;
    const TRelation input = node;
    const TNameScope inputNames({input});
    const auto inputColumns = ColumnNames(input.Plan);
    const std::unordered_set<std::string> physicalColumns(inputColumns.begin(), inputColumns.end());
    // A GROUP BY alias or position names a SELECT output, whose bound expression
    // becomes the key. It must be a scalar over input columns: any other name in
    // it is an aggregate slot.
    auto selectedKey = [&](TGroupKey& key, const NAst::TExprPtr& selected, const std::string& reference)
        -> std::expected<void, TError>
    {
        const bool scalar = !HasSubquery(selected) && !HasWindowExprLocal(selected) && !HasGroupingCall(selected)
            && std::ranges::all_of(FindUnboundVars(selected), [&](const auto& ref) {
                return physicalColumns.contains(ref);
            });
        if (!scalar) {
            return std::unexpected(TError(
                key.Expression->Location, reference + " must refer to a scalar input expression"));
        }
        auto ident = NAst::TMaybeNode<NAst::TIdentExpr>(selected);
        if (ident) {
            key.Name = ident.Cast()->Name;
        }
        key.Expression = CloneExpr(selected);
        key.Computed = !ident;
        return {};
    };
    // A GROUP BY alias of an input column names the column's key, which SELECT,
    // HAVING and GROUPING() refer to by the alias.
    std::unordered_map<std::string, std::string> aliasColumns;
    for (auto& key : groupKeys) {
        if (auto position = SelectPosition(key.Expression)) {
            auto projection = PositionedProjection(projections, positioned, *position, key.Expression->Location);
            if (!projection) {
                return std::unexpected(projection.error());
            }
            auto selected = selectedKey(
                key, (*projection)->Expression, "GROUP BY position " + std::to_string(*position));
            if (!selected) {
                return std::unexpected(selected.error());
            }
            continue;
        }
        if (key.Computed) {
            if (auto bound = inputNames.Bind(key.Expression); !bound) {
                return std::unexpected(bound.error());
            }
            continue;
        }
        // PostgreSQL GROUP BY resolves an input-column name before a SELECT alias.
        auto column = inputNames.Find(key.Name, key.Expression->Location);
        if (!column) {
            return std::unexpected(column.error());
        }
        if (*column) {
            key.Name = **column;
            key.Expression = Ident(key.Expression->Location, key.Name);
            continue;
        }
        if (ambiguousSelectAliases.contains(key.Name)) {
            return std::unexpected(TError(
                key.Expression->Location,
                "GROUP BY alias '" + key.Name + "' is ambiguous"));
        }
        auto alias = selectAliases.find(key.Name);
        if (alias == selectAliases.end()) {
            return std::unexpected(TError(
                key.Expression->Location, "unknown input column: " + key.Name));
        }
        if (auto selected = selectedKey(key, alias->second, "GROUP BY alias '" + key.Name + "'"); !selected) {
            return std::unexpected(selected.error());
        }
        if (!key.Computed) {
            aliasColumns.emplace(alias->first, key.Name);
        }
    }
    auto bindAliases = [&](const NAst::TExprPtr& expression) {
        for (const auto& ident : FindUnboundIdents(expression)) {
            if (auto column = aliasColumns.find(ident->Name); column != aliasColumns.end()) {
                ident->Name = column->second;
            }
        }
    };
    for (const auto& projection : projections) {
        bindAliases(projection.Expression);
    }
    bindAliases(having);
    // An aggregate over HOP groups by the window start first (wiki HOP-windows), and
    // GROUP BY window_start names the same key. GroupByHopWindows adds one not shown here.
    if (const auto& start = THopOperator::WindowStartColumn;
        windowing != EWindowing::None && physicalColumns.contains(start))
    {
        groupKeys.insert(groupKeys.begin(), TGroupKey{.Name = start, .Expression = Ident({}, start)});
        for (auto& set : groupingSets) {
            for (auto& key : set) {
                ++key;
            }
            set.insert(set.begin(), 0);
        }
    }
    MergeColumnKeys(groupKeys, groupingSets);

    // GROUPING() reads every GROUP BY key: the keys that narrowing drops below are
    // still keys of the single grouping set of a plain GROUP BY.
    auto groupingInfo = MakeGroupingRewriteInfo(groupKeys, groupingSets);
    for (auto& projection : projections) {
        auto rewritten = RewriteGroupingCalls(types, projection.Expression, groupingInfo);
        if (!rewritten) {
            return std::unexpected(rewritten.error());
        }
        projection.Expression = std::move(*rewritten);
    }
    if (having) {
        auto rewritten = RewriteGroupingCalls(types, having, groupingInfo);
        if (!rewritten) {
            return std::unexpected(rewritten.error());
        }
        having = std::move(*rewritten);
    }

    NarrowPlainGroupKeys(groupKeys, groupingSets, hasGroupingSyntax);
    std::unordered_map<std::string, std::string> computedKeys; // PrintAst -> name
    for (const auto& key : groupKeys) {
        if (key.Computed) {
            computedKeys.emplace(NAst::NCore::PrintAst(key.Expression), key.Name);
        }
    }
    if (!computedKeys.empty()) {
        for (auto& projection : projections) {
            projection.Expression = SubstituteGroupKeys(projection.Expression, computedKeys);
        }
        having = SubstituteGroupKeys(having, computedKeys);
    }

    std::vector<std::string> keys;
    keys.reserve(groupKeys.size());
    for (const auto& key : groupKeys) {
        keys.push_back(key.Name);
    }

    auto specs = collector.TakeSpecs();
    for (const auto& spec : specs) {
        if (HasGroupingCall(spec.Arg)) {
            return std::unexpected(TError(spec.Arg->Location,
                "GROUPING() inside aggregate arguments is not supported"));
        }
    }

    // count(distinct col): dedup with an inner aggregate on (group keys + col),
    // then count over the deduped rows above - the double aggregation the hand
    // plans use.
    if (multiSet && collector.DistinctColumn()) {
        return std::unexpected(
            TError("GROUPING SETS with COUNT(DISTINCT) is not supported yet"));
    }
    // Its inner aggregate would take the watermarks that the outer one needs.
    if (windowing == EWindowing::WindowedStream && collector.DistinctColumn()) {
        return std::unexpected(TError("COUNT(DISTINCT) over a stream is not supported"));
    }

    if (auto distinctColumn = collector.DistinctColumn()) {
        if (!computedKeys.empty()) {
            return std::unexpected(
                TError("GROUP BY on an expression with COUNT(DISTINCT) is not supported yet"));
        }
        // Inner grouping keys: the group keys plus the distinct column, so each distinct
        // value is one inner group (the dedup the hand plans use).
        std::vector<std::string> dedupKeys = keys;
        if (std::find(dedupKeys.begin(), dedupKeys.end(), *distinctColumn) == dedupKeys.end()) {
            dedupKeys.push_back(*distinctColumn);
        }

        if (collector.HasNonDistinct()) {
            // Mixed DISTINCT + non-DISTINCT (single distinct column): one input scan, a
            // double aggregation with partials. The inner (grouped by group keys + col)
            // computes the non-distinct aggregates per (group, distinct value); the outer
            // (grouped by group keys) merges them - sum->sum, count->sum, min/max->min/max -
            // alongside count(col) for the distinct. No join, no input clone.
            std::vector<TAggregateSpec> innerSpecs;
            std::vector<TAggregateSpec> outerSpecs;
            for (auto& spec : specs) {
                if (collector.IsDistinctSpec(spec.Name)) {
                    // col is an inner group key; count(col) in the outer counts distinct
                    // non-null values.
                    outerSpecs.push_back(std::move(spec));
                    continue;
                }
                if (spec.Arg && !NAst::TMaybeNode<NAst::TIdentExpr>(spec.Arg)) {
                    return std::unexpected(TError(
                        "mixing DISTINCT with a computed aggregate argument is not supported"));
                }
                const std::string innerName = names.Next("partial");
                const std::string mergeFunc = spec.Func == "count" ? "sum" : spec.Func;
                innerSpecs.push_back({ .Name = innerName, .Func = spec.Func, .Arg = std::move(spec.Arg) });
                outerSpecs.push_back({
                    .Name = spec.Name, .Func = mergeFunc, .Arg = Ident({}, innerName),
                    .EmptyIsZero = spec.Func == "count" || spec.EmptyIsZero,
                });
            }
            node = Relation(NQumir::MakeIntrusive<TAggregateOperator>(
                types, std::move(node.Plan), std::move(dedupKeys), std::move(innerSpecs)));
            // The normal construction below builds the OUTER aggregate over `node`
            // (the inner result) with these merge specs, grouped by the group keys.
            specs = std::move(outerSpecs);
        } else {
            // Lone count(distinct): dedup, then count over the deduped rows below.
            node = Relation(NQumir::MakeIntrusive<TAggregateOperator>(
                types, std::move(node.Plan), std::move(dedupKeys), std::vector<TAggregateSpec>{}));
        }
    }

    // A global aggregate (no GROUP BY) has no keys: its one group exists over an
    // empty input too.
    const bool global = keys.empty();

    // The aggregate executor requires column-reference arguments, so materialize
    // computed arguments (and pass the group keys through) in a project below.
    // Grouping sets also force it so the input is exactly [keys..., args...], which
    // the masked-batch driver relies on.
    bool needsArgProject = !computedKeys.empty() || multiSet;
    for (const auto& spec : specs) {
        if (spec.Arg && !NAst::TMaybeNode<NAst::TIdentExpr>(spec.Arg)) {
            needsArgProject = true;
            break;
        }
    }
    if (needsArgProject) {
        std::vector<TProjectionSpec> argProjections;
        std::set<std::string> projected;
        auto passthrough = [&](const std::string& name) {
            if (projected.insert(name).second) {
                argProjections.push_back({ .Name = name, .Expression = Ident({}, name) });
            }
        };
        for (const auto& key : groupKeys) {
            if (projected.insert(key.Name).second) {
                argProjections.push_back({ .Name = key.Name, .Expression = key.Expression });
            }
        }
        // Equal computed arguments are materialized once: avg(f(x)) lowers to
        // sum(f(x)) and count(f(x)), and evaluating f per aggregate would double
        // the cost of the project.
        std::unordered_map<std::string, std::string> computedArgs; // PrintAst -> name
        for (auto& spec : specs) {
            if (!spec.Arg) {
                continue;
            }
            // Under grouping sets the executor masks a key column to NULL in the sets
            // that do not group by it, so an argument naming a key reads its own copy.
            auto ident = NAst::TMaybeNode<NAst::TIdentExpr>(spec.Arg);
            const bool readsMaskedKey = multiSet && ident
                && std::find(keys.begin(), keys.end(), ident.Cast()->Name) != keys.end();
            if (ident && !readsMaskedKey) {
                passthrough(ident.Cast()->Name);
            } else {
                auto [it, inserted] = computedArgs.try_emplace(NAst::NCore::PrintAst(spec.Arg));
                if (inserted) {
                    it->second = names.Next("arg");
                    argProjections.push_back({ .Name = it->second, .Expression = spec.Arg });
                }
                spec.Arg = Ident(spec.Arg->Location, it->second);
            }
        }
        node = Relation(NQumir::MakeIntrusive<TProjectOperator>(types, std::move(node.Plan), std::move(argProjections)));
        if (auto annotated = Annotate(types, node.Plan, context); !annotated) {
            return std::unexpected(annotated.error());
        }
    }

    auto aggregate = NQumir::MakeIntrusive<TAggregateOperator>(
        types, std::move(node.Plan), std::move(keys), std::move(specs), global);
    if (multiSet) {
        aggregate->MutableGroupingSets() = std::move(groupingSets);
        auto aggregateInput = aggregate->Input()->OutputColumns();
        aggregate->Type = types.MakeFunction(
            std::vector<NAst::TTypePtr>{aggregateInput},
            ComputeAggregateOutputType(types, aggregateInput, aggregate->GroupKeys(), aggregate->Aggs(),
                !aggregate->GroupingSets().empty()));
    }
    // Plain group keys keep their input labels: correlated subqueries above the
    // aggregate refer to them by SQL name.
    return CarryLabels(input, aggregate);
}

// Above the aggregate, SELECT and HAVING read group keys and aggregate results
// only. A FROM column they still reference is neither grouped nor aggregated.
std::expected<void, TError> RequireGroupedColumns(
    const TRelation& from,
    const TRelation& aggregate,
    const std::vector<TProjectionSpec>& projections,
    const NAst::TExprPtr& having)
{
    const auto fromColumns = ColumnNames(from.Plan);
    const auto aggregateColumns = ColumnNames(aggregate.Plan);
    const std::unordered_set<std::string> available(aggregateColumns.begin(), aggregateColumns.end());
    auto check = [&](const NAst::TExprPtr& expression) -> std::expected<void, TError> {
        for (const auto& ident : FindUnboundIdents(expression)) {
            auto column = std::ranges::find(fromColumns, ident->Name);
            if (available.contains(ident->Name) || column == fromColumns.end()) {
                continue;
            }
            const auto& label = from.Labels[column - fromColumns.begin()];
            return std::unexpected(TError(ident->Location, "column " + (label.empty() ? ident->Name : label)
                + " must appear in GROUP BY or be used in an aggregate function"));
        }
        return {};
    };
    for (const auto& projection : projections) {
        if (auto checked = check(projection.Expression); !checked) {
            return checked;
        }
    }
    return having ? check(having) : std::expected<void, TError>{};
}

// What ORDER BY may refer to besides the output labels of a SELECT, or of a
// UNION whose top projection it can extend.
struct TSelectOutput {
    // The FROM relation SELECT expressions are bound against, and the GROUP BY
    // aliases they may name; ORDER BY expressions bind the same way to match them.
    TRelation From;
    std::unordered_set<std::string> GroupAliases;
    // Bound SELECT expressions, by printed text -> first output column.
    std::unordered_map<std::string, size_t> Expressions;
    // Per output column: equal identities are the same field of the same bound
    // expression; nullopt for an expression that cannot be compared.
    std::vector<std::optional<std::string>> Identities;
    // Output columns with an explicit name (an alias or a plain column item), by
    // that name -> projection; nullopt for a name given to several of them.
    std::unordered_map<std::string, std::optional<size_t>> Aliases;
    // Labels of the input of the top projection, which hidden sort columns extend,
    // and those of them SQL reaches only qualified.
    std::vector<std::string> InputLabels;
    std::unordered_set<std::string> InputQualifiedOnly;
    // Over SELECT DISTINCT, hidden sort columns read only the distinct outputs.
    bool Distinct = false;
};

std::expected<TRelation, TError> BuildSelect(
    NQumir::NAst::TTypeFactory& types,
    const NSql::TSqlSelect& select,
    TBuildContext& context,
    std::optional<TSelectOutput>* output)
{
    // Window functions are only valid in the SELECT list and ORDER BY. Elsewhere
    // they are left as raw TWindowExpr nodes (applyWindows rewrites projections
    // only), so reject them with a clear message instead of crashing later in
    // type annotation. Use the local check so a window inside an independent
    // subquery in WHERE/HAVING (its own scope) is not mistaken for one here.
    if (auto window = FindWindowExprLocal(select.Where())) {
        return std::unexpected(TError(window->Location, "window functions are not allowed in WHERE"));
    }
    if (auto window = FindWindowExprLocal(select.Having())) {
        return std::unexpected(TError(window->Location, "window functions are not allowed in HAVING"));
    }
    TExtractedSubqueries subqueries;
    // Extracts scalar subqueries out of a finished projection list, broadcasting
    // each onto `n` (uncorrelated -> keyless left join; correlated -> decorrelated
    // left join). Shares `subqueries` with the WHERE/HAVING extraction so the
    // $scalar_N names stay unique. Called just before the final project so the
    // broadcast joins attach above any aggregate (matching HAVING).
    auto extractProjectionSubqueries =
        [&](std::vector<TProjectionSpec>& projs, TRelation& n)
        -> std::expected<void, TError> {
        for (auto& p : projs) {
            auto rewritten = ExtractScalarSubqueries(types, p.Expression, n, context, subqueries, false);
            if (!rewritten) {
                return std::unexpected(rewritten.error());
            }
            p.Expression = std::move(*rewritten);
        }
        return {};
    };
    // Builds the pre-aggregate input (FROM + joins + WHERE).
    auto buildInput = [&]() -> std::expected<TRelation, TError> {
        auto base = select.From()
            ? BuildFrom(types, *select.From(), context)
            : Relation(NQumir::MakeIntrusive<TOneRowOperator>(types));
        if (!base) {
            return std::unexpected(base.error());
        }
        TRelation node = std::move(*base);
        if (select.Where()) {
            // WHERE binds as one expression: BETWEEN shares its operand between the
            // two comparisons it becomes.
            auto folded = FoldOneRowExists(types, select.Where(), node, false, context);
            if (!folded) {
                return std::unexpected(folded.error());
            }
            NAst::TExprPtr where = std::move(*folded);
            if (auto bound = TNameScope({node}).Bind(where); !bound) {
                return std::unexpected(bound.error());
            }
            std::vector<NAst::TExprPtr> conjuncts;
            FlattenConjuncts(where, conjuncts);

            std::vector<NAst::TExprPtr> residual;
            for (const auto& conjunct : conjuncts) {
                // TRUE, such as a folded EXISTS, filters nothing.
                if (auto literal = NAst::TMaybeNode<NAst::TNumberExpr>(conjunct);
                    literal && NAst::TMaybeType<NAst::TBoolType>(literal.Cast()->Type) && literal.Cast()->IntValue)
                {
                    continue;
                }
                if (auto decorrelation = AsDecorrelation(conjunct)) {
                    auto joined = decorrelation->IsIn
                        ? DecorrelateIn(types, node, *decorrelation->Subquery, decorrelation->Type, context)
                        : DecorrelateExists(types, node, *decorrelation->Subquery, decorrelation->Type, context);
                    if (!joined) {
                        return std::unexpected(joined.error());
                    }
                    node = std::move(*joined);
                    continue;
                }
                if (auto existsList = AsExistsOrDisjunction(conjunct); !existsList.empty()) {
                    auto joined = DecorrelateExistsOr(types, node, existsList, context);
                    if (!joined) {
                        return std::unexpected(joined.error());
                    }
                    if (*joined) {
                        node = std::move(**joined);
                        continue;
                    }
                    // Unsupported EXISTS-OR shape: fall through to the residual path.
                }
                auto rewritten = ExtractScalarSubqueries(types, conjunct, node, context, subqueries, true);
                if (!rewritten) {
                    return std::unexpected(rewritten.error());
                }
                residual.push_back(std::move(*rewritten));
            }

            if (!residual.empty()) {
                node.Plan = NQumir::MakeIntrusive<TFilterOperator>(types, std::move(node.Plan), Conjoin(residual));
            }
        }
        return node;
    };

    auto base = buildInput();
    if (!base) {
        return std::unexpected(base.error());
    }
    TRelation node = std::move(*base);

    if (!select.SelectList()) {
        return std::unexpected(TError("empty select list"));
    }
    const auto items = select.SelectList()->Items();

    // A GROUP BY alias names its key, which HAVING and GROUPING() refer to, so
    // generated names avoid every SELECT alias as well as the input columns.
    TFreshNames names;
    for (const auto& column : ColumnNames(node.Plan)) {
        names.Reserve(BareColumnName(column));
    }
    for (const auto* item : items) {
        if (item->Alias) {
            names.Reserve(*item->Alias);
        }
    }

    std::optional<TGroupingParse> parsedGrouping;
    if (select.GroupBy()) {
        auto parsed = ParseGrouping(*select.GroupBy(), names);
        if (!parsed) {
            return std::unexpected(parsed.error());
        }
        parsedGrouping = std::move(*parsed);
    }
    const bool multiSet = parsedGrouping && parsedGrouping->Sets.size() > 1;

    const bool distinct = select.Quantifier == NSql::ESetQuantifier::Distinct;
    // SELECT and HAVING bind against the aggregate input. A GROUP BY name that is
    // no input column is a SELECT alias naming its key, which HAVING and GROUPING()
    // refer to by that name (see BuildAggregate).
    const TRelation from = node;
    const TNameScope input({from});
    std::unordered_set<std::string> groupAliases;
    if (parsedGrouping) {
        for (const auto& key : parsedGrouping->Keys) {
            if (auto column = input.Find(key.Name, {}); !key.Computed && column && !*column) {
                groupAliases.insert(key.Name);
            }
        }
    }
    auto groupAlias = [&](NAst::TExprPtr& reference) -> std::expected<bool, TError> {
        return groupAliases.contains(NAst::TMaybeNode<NAst::TIdentExpr>(reference).Cast()->Name);
    };
    // SELECT and HAVING of a grouped query read group keys, which a folded EXISTS does
    // not check.
    const bool grouped = select.GroupBy() || select.Having()
        || std::ranges::any_of(items, [](const auto* item) {
            return HasAggregateCall(item->Expr());
        });
    // Binds every SELECT expression and HAVING first: the subqueries of their
    // aggregate arguments then join the input before the collector reads its
    // schema and turns the arguments into aggregate specs.
    std::vector<NAst::TExprPtr> bound(items.size());
    // The printed text of each projection's bound SELECT expression, for ORDER BY.
    std::vector<std::optional<std::string>> boundTexts(items.size());
    // Output names are SQL names, read before binding rewrites a column item to its
    // physical column.
    std::vector<std::string> itemNames(items.size());
    for (size_t i = 0; i < items.size(); ++i) {
        const auto* item = items[i];
        if (item->Star) {
            continue;
        }
        itemNames[i] = ItemName(*item, i);
        auto folded = FoldOneRowExists(types, item->Expr(), from, grouped, context);
        if (!folded) {
            return std::unexpected(folded.error());
        }
        bound[i] = std::move(*folded);
        if (auto ok = input.Bind(bound[i], groupAlias); !ok) {
            return std::unexpected(ok.error());
        }
        // Window and subquery items cannot be core-printed; ORDER BY refers to them
        // by their aliases.
        if (!HasWindowExpr(item->Expr()) && !HasSubquery(item->Expr())) {
            boundTexts[i] = NAst::NCore::PrintAst(bound[i]);
        }
    }
    auto foldedHaving = FoldOneRowExists(types, select.Having(), from, grouped, context);
    if (!foldedHaving) {
        return std::unexpected(foldedHaving.error());
    }
    NAst::TExprPtr having = std::move(*foldedHaving);
    if (having) {
        if (auto ok = input.Bind(having, groupAlias); !ok) {
            return std::unexpected(ok.error());
        }
    }
    for (const auto& expr : bound) {
        if (auto extracted = ExtractAggregateArgumentSubqueries(types, expr, node, context, subqueries); !extracted) {
            return std::unexpected(extracted.error());
        }
    }
    if (auto extracted = ExtractAggregateArgumentSubqueries(types, having, node, context, subqueries); !extracted) {
        return std::unexpected(extracted.error());
    }

    auto inputSchemaType = node.Plan->OutputColumns();
    auto inputSchema = NAst::TMaybeType<NAst::TStructType>(inputSchemaType);
    // Grouping-sets execution masks key columns for sets that omit them. Keep
    // computed aggregate arguments materialized separately: collapsing `sum(k+1)`
    // to reducers over `k` would make the subtotal consume the masked key.
    TAggCollector collector(
        inputSchema ? inputSchema.Cast() : nullptr,
        !multiSet,
        names,
        context.Annotation);
    std::vector<TProjectionSpec> projections;
    // The printed text of each projection's bound SELECT expression, for ORDER BY.
    std::vector<std::optional<std::string>> texts;
    std::unordered_map<std::string, NAst::TExprPtr> selectAliases;
    std::unordered_set<std::string> ambiguousSelectAliases;
    for (size_t i = 0; i < items.size(); ++i) {
        const auto* item = items[i];
        if (item->Star) {
            if (!select.From() && item->StarPrefix.empty()) {
                return std::unexpected(TError("SELECT * with no tables specified is not valid"));
            }
            auto&& schema = from.Plan->OutputColumns();
            if (!schema) {
                return std::unexpected(TError("'*' over an unresolved input"));
            }
            std::string prefix;
            for (const auto& part : item->StarPrefix) {
                prefix += part + ".";
            }
            const auto expanded = projections.size();
            const TNameScope scope({from});
            for (size_t column = 0; column < schema->Fields.size(); ++column) {
                const auto& label = from.Labels[column];
                if (label.empty() || (!prefix.empty() && label.rfind(prefix, 0) != 0)
                    || (prefix.empty() && from.QualifiedOnly.contains(label)))
                {
                    continue;
                }
                if (auto checked = scope.RejectUnsupported(schema->Fields[column].first, BareColumnName(label), {});
                    !checked)
                {
                    return std::unexpected(checked.error());
                }
                projections.push_back({
                    .Name = BareColumnName(label), .Expression = Ident({}, schema->Fields[column].first) });
                texts.push_back(NAst::NCore::PrintAst(projections.back().Expression));
            }
            if (!prefix.empty() && projections.size() == expanded) {
                return std::unexpected(TError(
                    "'" + prefix + "*' does not name a FROM item"));
            }
            continue;
        }
        std::string name = std::move(itemNames[i]);
        texts.push_back(std::move(boundTexts[i]));
        auto expr = collector.Rewrite(types, std::move(bound[i]));
        if (!expr) {
            return std::unexpected(expr.error());
        }
        if (item->Alias) {
            auto [_, inserted] = selectAliases.emplace(*item->Alias, *expr);
            if (!inserted) {
                ambiguousSelectAliases.insert(*item->Alias);
            }
        }
        projections.push_back({
            .Name = std::move(name),
            .Expression = std::move(*expr),
            .ColumnAliases = item->ColumnAliases,
            .ImplicitName = !item->Alias && item->ColumnAliases.empty()
                && !NAst::TMaybeNode<NAst::TIdentExpr>(item->Expr()),
            .RejectUnaliasedStructForDistinct =
                distinct && item->ColumnAliases.empty(),
        });
    }

    // A scalar subquery in HAVING is left intact by the aggregate collector
    // (it is opaque) and decorrelated below, once the aggregate node exists.
    if (having) {
        auto rewritten = collector.Rewrite(types, std::move(having));
        if (!rewritten) {
            return std::unexpected(rewritten.error());
        }
        having = std::move(*rewritten);
    }

    // Window functions run after aggregation/HAVING and before the final project.
    // Shared by both the aggregated and non-aggregated paths. Their outputs are
    // helper columns.
    auto applyWindows = [&](const TRelation& n) -> std::expected<TRelation, TError> {
        auto windowInput = n.Plan->OutputColumns();
        TWindowCollector windows(names, windowInput, context.Annotation);
        for (auto& projection : projections) {
            auto rewritten = windows.Rewrite(types, projection.Expression);
            if (!rewritten) {
                return std::unexpected(rewritten.error());
            }
            projection.Expression = std::move(*rewritten);
        }
        if (windows.Empty()) {
            return n;
        }
        if (const auto windowing = Windowing(n.Plan); windowing != EWindowing::None) {
            return std::unexpected(NotSupportedOver("a window function", windowing));
        }
        auto windowed = windows.Build(types, n.Plan);
        if (!windowed) {
            return std::unexpected(windowed.error());
        }
        return CarryLabels(n, std::move(*windowed));
    };

    // SQL positions count the projections after those of helper items, which
    // are plain columns. GROUP BY counts them before the projection is typed, up
    // to the greatest position it names.
    const size_t helpers = select.SelectList()->HelperItems;
    std::optional<int64_t> groupPosition;
    if (parsedGrouping) {
        for (const auto& key : parsedGrouping->Keys) {
            if (auto position = SelectPosition(key.Expression)) {
                groupPosition = std::max(*position, groupPosition.value_or(*position));
            }
        }
    }
    TPositionedOutputs positioned{.Helpers = helpers};
    if (groupPosition) {
        auto outputs = PositionedOutputs(
            types, projections,
            helpers,
            collector,
            inputSchema ? inputSchema.Cast() : nullptr,
            context.Annotation);
        if (!outputs) {
            return std::unexpected(outputs.error());
        }
        positioned = std::move(*outputs);
    }

    // The projection is typed as it is built, so its output names, struct fields
    // included, are the labels of the SELECT. Repeated labels get physical names
    // that stay unique where sibling SELECTs meet.
    auto project = [&](const TRelation& n) -> std::expected<TRelation, TError> {
        std::vector<bool> named;
        for (const auto& projection : projections) {
            named.push_back(!projection.ImplicitName && projection.ColumnAliases.empty());
        }
        auto plan = NQumir::MakeIntrusive<TProjectOperator>(types, n.Plan, std::move(projections));
        if (auto annotated = Annotate(types, plan, context); !annotated) {
            return std::unexpected(annotated.error());
        }
        // GROUP BY counted a projection typed only above the aggregate as one
        // column; a struct there would move the positions after it.
        if (groupPosition) {
            int64_t first = 1;
            for (size_t i = 0; i < positioned.Widths.size() && first <= *groupPosition; ++i) {
                const auto& projection = plan->Projections()[positioned.Helpers + i];
                if (FlattenedProjectionArity(projection) != positioned.Widths[i]) {
                    return std::unexpected(TError(projection.Expression->Location,
                        "GROUP BY position " + std::to_string(*groupPosition)
                        + " requires AS (...) on a struct-return projection typed above the aggregate"));
                }
                first += static_cast<int64_t>(positioned.Widths[i]);
            }
        }
        auto labels = ColumnNames(plan);
        auto projected = Relabel(types, TRelation{.Plan = plan}, labels, context);
        if (!projected) {
            return projected;
        }
        std::fill_n(projected->Labels.begin(), helpers, std::string());
        if (output) {
            auto& selected = output->emplace();
            selected.From = from;
            selected.GroupAliases = groupAliases;
            size_t offset = 0;
            for (size_t i = 0; i < texts.size(); ++i) {
                if (texts[i]) {
                    selected.Expressions.emplace(*texts[i], offset);
                }
                const auto arity = FlattenedProjectionArity(plan->Projections()[i]);
                for (size_t field = 0; field < arity; ++field) {
                    selected.Identities.push_back(texts[i]
                        ? std::optional<std::string>(*texts[i] + "#" + std::to_string(field))
                        : std::nullopt);
                }
                // Over DISTINCT, ORDER BY reads the output labels themselves.
                if (named[i] && !distinct) {
                    if (auto [alias, inserted] = selected.Aliases.emplace(labels[offset], i); !inserted) {
                        alias->second.reset();
                    }
                }
                offset += arity;
            }
            selected.InputLabels = distinct ? labels : n.Labels;
            if (!distinct) {
                selected.InputQualifiedOnly = n.QualifiedOnly;
            }
            selected.Distinct = distinct;
        }
        if (!distinct) {
            return projected;
        }
        if (const auto windowing = Windowing(n.Plan); windowing != EWindowing::None) {
            return std::unexpected(NotSupportedOver("SELECT DISTINCT", windowing));
        }
        const auto columns = ColumnNames(projected->Plan);
        return ApplyDistinct(types, std::move(*projected), columns, context);
    };

    bool aggregated = select.GroupBy() != nullptr || !collector.Empty();
    if (!aggregated) {
        for (const auto& projection : projections) {
            if (HasGroupingCall(projection.Expression)) {
                return std::unexpected(TError(projection.Expression->Location,
                    "GROUPING() requires GROUP BY"));
            }
        }
        if (having) {
            return std::unexpected(TError("HAVING requires aggregation"));
        }
        auto windowed = applyWindows(node);
        if (!windowed) {
            return windowed;
        }
        node = std::move(*windowed);
        if (auto ok = extractProjectionSubqueries(projections, node); !ok) {
            return std::unexpected(ok.error());
        }
        return project(node);
    }

    // An aggregate over windowed rows groups per window (GroupByHopWindows); nothing
    // groups its groups yet.
    const auto windowing = Windowing(node.Plan);
    if (windowing == EWindowing::Aggregated) {
        return std::unexpected(NotSupportedOver("an aggregate over an aggregate", windowing));
    }
    if (windowing == EWindowing::AggregatedStream) {
        return std::unexpected(NotSupportedOver("an aggregate", windowing));
    }
    if ((windowing == EWindowing::Windowed || windowing == EWindowing::WindowedStream) && multiSet) {
        return std::unexpected(NotSupportedOver("GROUPING SETS, ROLLUP or CUBE", windowing));
    }
    // Above the aggregate, window_end comes from the window start key.
    if (auto end = WindowEnd(node.Plan)) {
        const std::unordered_map<std::string, NAst::TExprPtr> ends{{THopOperator::WindowEndColumn, end}};
        for (auto& projection : projections) {
            ReplaceIdents(projection.Expression, ends);
        }
        ReplaceIdents(having, ends);
    }
    auto aggregate = BuildAggregate(
        types, std::move(node),
        windowing,
        collector,
        names,
        std::move(parsedGrouping),
        selectAliases,
        ambiguousSelectAliases,
        projections,
        positioned,
        having,
        context);
    if (!aggregate) {
        return std::unexpected(aggregate.error());
    }
    node = std::move(*aggregate);
    if (auto grouped = RequireGroupedColumns(from, node, projections, having); !grouped) {
        return std::unexpected(grouped.error());
    }
    if (having) {
        std::vector<NAst::TExprPtr> conjuncts;
        FlattenConjuncts(having, conjuncts);
        for (auto& conjunct : conjuncts) {
            auto rewritten = ExtractScalarSubqueries(types, conjunct, node, context, subqueries, true);
            if (!rewritten) {
                return std::unexpected(rewritten.error());
            }
            conjunct = std::move(*rewritten);
        }
        node.Plan = NQumir::MakeIntrusive<TFilterOperator>(types, std::move(node.Plan), Conjoin(conjuncts));
    }
    {
        auto windowed = applyWindows(node);
        if (!windowed) {
            return windowed;
        }
        node = std::move(*windowed);
    }
    if (auto ok = extractProjectionSubqueries(projections, node); !ok) {
        return std::unexpected(ok.error());
    }
    return project(node);
}

struct TOrderByKeys {
    std::vector<TSortKey> Keys;
    // Keys that are not output columns, to compute in the top projection.
    std::vector<TProjectionSpec> Hidden;
};

// The sort keys of the ORDER BY of `query` over `relation`.
std::expected<TOrderByKeys, TError> ResolveOrderBy(
    const NSql::TSqlQuery& query,
    const TRelation& relation,
    const TSelectOutput* select)
{
    // BuildSelect always tops the plan with a projection. An ORDER BY item is
    // resolved in order of preference:
    //   1. a SELECT position or a plain output-column identifier -> sort on that
    //      output column directly;
    //   2. an expression already computed in the select list (matched
    //      structurally) -> sort on that output column, so aggregates and other
    //      computed columns are reused rather than re-evaluated;
    //   3. a pure-scalar expression over the projection's input, where a SELECT
    //      alias may stand for a missing input column -> a hidden column of that
    //      projection, which the caller adds and strips after sorting.
    // An aggregate not present in the select list cannot be sorted on (it would
    // be re-applied as a scalar over already-grouped rows), so it is rejected.
    auto topProject = TMaybeOp<TProjectOperator>(relation.Plan);
    const auto columns = ColumnNames(relation.Plan);
    std::optional<TRelation> projectionInput;
    std::optional<TNameScope> input;
    TFreshNames sortNames;
    for (const auto& column : columns) {
        sortNames.Reserve(column);
    }

    // SQL positions count the outputs that have a label; the hidden sort columns
    // are added only below.
    std::vector<size_t> positioned;
    for (size_t i = 0; i < relation.Labels.size(); ++i) {
        if (!relation.Labels[i].empty()) {
            positioned.push_back(i);
        }
    }

    const auto items = query.OrderBy()->Items();
    std::vector<TSortKey> keys;
    keys.reserve(items.size());
    std::vector<TProjectionSpec> hidden;

    for (const auto* item : items) {
        std::optional<size_t> index;
        if (auto position = SelectPosition(item->Expr())) {
            if (*position < 1 || *position > static_cast<int64_t>(positioned.size())) {
                return std::unexpected(TError(item->Expr()->Location,
                    "ORDER BY position " + std::to_string(*position) + " is not in the select list"));
            }
            index = positioned[*position - 1];
        } else if (auto ident = NAst::TMaybeNode<NAst::TIdentExpr>(item->Expr())) {
            for (size_t i = 0; i < relation.Labels.size(); ++i) {
                if (relation.Labels[i] != ident.Cast()->Name) {
                    continue;
                }
                // Output columns sharing a label are one column only when they are
                // the same field of the same expression.
                if (index && (!select || i >= select->Identities.size() || !select->Identities[i]
                    || select->Identities[*index] != select->Identities[i]))
                {
                    return std::unexpected(TError(item->Expr()->Location,
                        "ORDER BY output column is ambiguous: " + ident.Cast()->Name));
                }
                index = i;
            }
        }
        if (!index && HasWindowExprLocal(item->Expr())) {
            return std::unexpected(TError(item->Expr()->Location,
                "ORDER BY on a window expression must reference its select alias"));
        }
        if (!index && select && select->From.Plan && !HasSubquery(item->Expr())) {
            // An expression bound as the SELECT list was matches a SELECT expression
            // written differently, e.g. with a qualified column.
            auto expression = CloneExpr(item->Expr());
            auto bound = TNameScope({select->From}).Bind(expression, [&](NAst::TExprPtr& reference) {
                return std::expected<bool, TError>(select->GroupAliases.contains(
                    NAst::TMaybeNode<NAst::TIdentExpr>(reference).Cast()->Name));
            });
            if (bound) {
                if (auto it = select->Expressions.find(NAst::NCore::PrintAst(expression));
                    it != select->Expressions.end())
                {
                    index = it->second;
                }
            }
        }
        std::string column;
        if (index) {
            column = columns[*index];
        } else {
            if (!topProject || !select) {
                return std::unexpected(TError(item->Expr()->Location,
                    "ORDER BY on an expression is not supported here"));
            }
            if (HasGroupingCall(item->Expr())) {
                return std::unexpected(TError(item->Expr()->Location,
                    "ORDER BY GROUPING() expression must appear in the select list"));
            }
            // An aggregate missing from the select list cannot be materialized in
            // the scalar project above the aggregate.
            if (HasAggregateCall(item->Expr())) {
                return std::unexpected(TError(item->Expr()->Location,
                    "ORDER BY on an aggregate not in the select list is not supported"));
            }
            if (!input) {
                projectionInput = TRelation{
                    .Plan = topProject.Cast()->Input(),
                    .Labels = select->InputLabels,
                    .QualifiedOnly = select->InputQualifiedOnly,
                };
                input.emplace(std::initializer_list<std::reference_wrapper<const TRelation>>{*projectionInput});
            }
            // The expression is materialized in the final projection, so it reads
            // that projection's input: the FROM columns of a plain SELECT, or the
            // group keys and the aggregate and window results of an aggregated one.
            // A name that is not such a column falls back to an output column with
            // an explicit name (an alias or a plain column item); it is replaced by
            // that column's expression, which already reads the aggregate,
            // GROUPING() and window results. An ungrouped FROM column is not
            // readable here, so in an aggregated SELECT its name may resolve to an
            // alias of the same name, where PostgreSQL and DuckDB reject the query.
            // A name given to several output columns is ambiguous. Over SELECT
            // DISTINCT the hidden columns read the distinct outputs alone.
            auto alias = [&](NAst::TExprPtr& reference) -> std::expected<bool, TError> {
                const auto name = NAst::TMaybeNode<NAst::TIdentExpr>(reference).Cast()->Name;
                if (select->Distinct) {
                    return std::unexpected(TError(reference->Location,
                        "ORDER BY expressions must appear in the SELECT DISTINCT output: " + name));
                }
                auto found = select->Aliases.find(name);
                if (found == select->Aliases.end()) {
                    return false;
                }
                if (!found->second) {
                    return std::unexpected(TError(reference->Location,
                        "ORDER BY alias '" + name + "' is ambiguous"));
                }
                const auto location = reference->Location;
                reference = CloneExpr(topProject.Cast()->Projections()[*found->second].Expression);
                reference->Location = location;
                return true;
            };
            NAst::TExprPtr expression = item->Expr();
            if (auto bound = input->Bind(expression, alias); !bound) {
                return std::unexpected(bound.error());
            }
            column = sortNames.Next("__sort");
            hidden.push_back({ .Name = column, .Expression = std::move(expression) });
        }

        keys.push_back({
            .Column = column,
            .Direction = item->Desc ? ESortDirection::Desc : ESortDirection::Asc,
            .Nulls = ConvertSortNulls(item->NullOrder),
        });
    }

    return TOrderByKeys{.Keys = std::move(keys), .Hidden = std::move(hidden)};
}

// Adds the hidden sort keys to the top projection of `relation`.
std::expected<void, TError> AddHiddenKeys(
    NQumir::NAst::TTypeFactory& types,
    TRelation& relation,
    std::vector<TProjectionSpec> hidden,
    const TBuildContext& context)
{
    if (hidden.empty()) {
        return {};
    }
    auto project = TMaybeOp<TProjectOperator>(relation.Plan).Cast();
    for (auto& h : hidden) {
        project->MutableProjections().push_back(std::move(h));
    }
    return Annotate(types, project, context);
}

// Projects `relation` back onto its outputs `columns` when operators added
// columns of their own, such as hidden sort keys.
TRelation KeepColumns(NQumir::NAst::TTypeFactory& types, TRelation relation, const std::vector<std::string>& columns) {
    if (ColumnNames(relation.Plan).size() == columns.size()) {
        return relation;
    }
    std::vector<TProjectionSpec> projections;
    projections.reserve(columns.size());
    for (const auto& name : columns) {
        projections.push_back({ .Name = name, .Expression = Ident({}, name) });
    }
    relation.Plan = NQumir::MakeIntrusive<TProjectOperator>(types, std::move(relation.Plan), std::move(projections));
    return relation;
}

std::expected<TRelation, TError> ApplyOrderBy(
    NQumir::NAst::TTypeFactory& types,
    const NSql::TSqlQuery& query,
    TRelation relation,
    const TSelectOutput* select,
    const TBuildContext& context)
{
    if (!query.OrderBy() || query.OrderBy()->Items().empty()) {
        return relation;
    }
    const auto columns = ColumnNames(relation.Plan);
    auto order = ResolveOrderBy(query, relation, select);
    if (!order) {
        return std::unexpected(order.error());
    }
    if (auto added = AddHiddenKeys(types, relation, std::move(order->Hidden), context); !added) {
        return std::unexpected(added.error());
    }
    relation.Plan = NQumir::MakeIntrusive<TSortOperator>(types, std::move(relation.Plan), std::move(order->Keys));
    return KeepColumns(types, std::move(relation), columns);
}

std::expected<int64_t, TError> ConstNonNegativeI64(
    const NAst::TExprPtr& expr,
    std::string_view clauseName)
{
    if (!expr) {
        return int64_t{0};
    }
    auto number = NAst::TMaybeNode<NAst::TNumberExpr>(expr);
    if (!number || !NAst::TMaybeType<NAst::TIntegerType>(number.Cast()->Type)) {
        return std::unexpected(TError(expr->Location,
            std::string(clauseName) + " currently requires an integer literal"));
    }
    if (number.Cast()->IntValue < 0) {
        return std::unexpected(TError(expr->Location,
            std::string(clauseName) + " must be non-negative"));
    }
    return number.Cast()->IntValue;
}

std::expected<std::optional<TLimitClause>, TError> LimitClause(const NSql::TSqlQuery& query) {
    if (!query.Limit() && !query.Offset()) {
        return std::nullopt;
    }
    if (!query.Limit()) {
        return std::unexpected(TError(query.Offset()->Location,
            "OFFSET without LIMIT is not supported yet"));
    }

    auto limit = ConstNonNegativeI64(query.Limit(), "LIMIT");
    if (!limit) {
        return std::unexpected(limit.error());
    }
    auto offset = ConstNonNegativeI64(query.Offset(), "OFFSET");
    if (!offset) {
        return std::unexpected(offset.error());
    }
    return TLimitClause{.Limit = *limit, .Offset = *offset};
}

std::expected<TRelation, TError> ApplyLimit(
    NQumir::NAst::TTypeFactory& types,
    const NSql::TSqlQuery& query,
    TRelation relation)
{
    auto clause = LimitClause(query);
    if (!clause) {
        return std::unexpected(clause.error());
    }
    if (*clause) {
        relation.Plan = NQumir::MakeIntrusive<TLimitOperator>(
            types, std::move(relation.Plan), (*clause)->Limit, (*clause)->Offset);
    }
    return relation;
}

// ORDER BY and LIMIT of a correlated subquery body pick rows of each outer
// binding: row_number() over the binding columns, in ORDER BY order, keeps the
// rows OFFSET < n <= OFFSET + LIMIT. Without LIMIT the order is moot.
std::expected<TRelation, TError> ApplyBindingLimit(
    NQumir::NAst::TTypeFactory& types,
    const NSql::TSqlQuery& query,
    TRelation relation,
    const TSelectOutput* select,
    const TBuildContext& context,
    size_t bindingColumns)
{
    TOrderByKeys order;
    if (query.OrderBy() && !query.OrderBy()->Items().empty()) {
        auto resolved = ResolveOrderBy(query, relation, select);
        if (!resolved) {
            return std::unexpected(resolved.error());
        }
        order = std::move(*resolved);
    }
    auto clause = LimitClause(query);
    if (!clause) {
        return std::unexpected(clause.error());
    }
    if (!*clause) {
        return relation;
    }
    const auto columns = ColumnNames(relation.Plan);
    if (auto added = AddHiddenKeys(types, relation, std::move(order.Hidden), context); !added) {
        return std::unexpected(added.error());
    }
    TFreshNames names;
    for (const auto& column : ColumnNames(relation.Plan)) {
        names.Reserve(column);
    }
    const auto rowNumber = names.Next("__row_number");
    TOperatorPtr window = NQumir::MakeIntrusive<TWindowOperator>(
        types, std::move(relation.Plan),
        std::vector<std::string>(columns.begin(), columns.begin() + bindingColumns),
        std::move(order.Keys),
        std::nullopt,
        std::vector<TWindowFunc>{{.Name = rowNumber, .Func = "row_number"}});

    const auto [limit, offset] = **clause;
    auto compare = [&](const char* op, int64_t bound) -> NAst::TExprPtr {
        return NQumir::MakeIntrusive<NAst::TBinaryExpr>(TLocation{}, NAst::TOperator(op),
            Ident({}, rowNumber), NQumir::MakeIntrusive<NAst::TNumberExpr>(TLocation{}, bound, types));
    };
    // OFFSET + LIMIT saturates: a bound past every row number keeps them all.
    const int64_t last = limit > std::numeric_limits<int64_t>::max() - offset
        ? std::numeric_limits<int64_t>::max()
        : offset + limit;
    std::vector<NAst::TExprPtr> keep{compare("<=", last)};
    if (offset > 0) {
        keep.push_back(compare(">", offset));
    }
    relation.Plan = NQumir::MakeIntrusive<TFilterOperator>(types, std::move(window), Conjoin(keep));
    return KeepColumns(types, std::move(relation), columns);
}

std::expected<TRelation, TError> BuildSetOp(
    NQumir::NAst::TTypeFactory& types,
    const NSql::TSqlSetOp& setOp,
    TBuildContext& context,
    std::optional<TSelectOutput>* output);

// Builds a query body (a SELECT, a set operation, or a parenthesized query).
std::expected<TRelation, TError> BuildQueryBody(
    NQumir::NAst::TTypeFactory& types,
    NSql::TSqlNode* body,
    TBuildContext& context,
    std::optional<TSelectOutput>* output = nullptr)
{
    if (auto select = NSql::TMaybeNode<NSql::TSqlSelect>(body)) {
        return BuildSelect(types, *select.Cast(), context, output);
    }
    if (auto setOp = NSql::TMaybeNode<NSql::TSqlSetOp>(body)) {
        auto relation = BuildSetOp(types, *setOp.Cast(), context, output);
        if (!relation) {
            return relation;
        }
        if (const auto windowing = Windowing(relation->Plan); windowing != EWindowing::None) {
            return std::unexpected(NotSupportedOver("UNION, INTERSECT or EXCEPT", windowing));
        }
        return relation;
    }
    if (auto sub = NSql::TMaybeNode<NSql::TSqlQuery>(body)) {
        return BuildQuery(types, *sub.Cast(), context, output);
    }
    return std::unexpected(TError("unsupported query body"));
}

std::expected<TRelation, TError> BuildSetOp(
    NQumir::NAst::TTypeFactory& types,
    const NSql::TSqlSetOp& setOp,
    TBuildContext& context,
    std::optional<TSelectOutput>* output)
{
    if (setOp.Op == NSql::TSqlSetOp::EOp::Union) {
        // Flatten only a nested chain of the same UNION quantifier. Mixed chains such
        // as `(a UNION b) UNION ALL c` must keep the inner DISTINCT boundary.
        std::vector<TOperatorPtr> branches;
        std::vector<std::string> labels;
        std::function<std::expected<void, TError>(NSql::TSqlNode*)> collect =
            [&](NSql::TSqlNode* node) -> std::expected<void, TError> {
            auto inner = NSql::TMaybeNode<NSql::TSqlSetOp>(node);
            if (inner
                && inner.Cast()->Op == NSql::TSqlSetOp::EOp::Union
                && inner.Cast()->Quantifier == setOp.Quantifier)
            {
                if (auto l = collect(inner.Cast()->Left()); !l) {
                    return l;
                }
                return collect(inner.Cast()->Right());
            }
            auto branch = BuildQueryBody(types, node, context);
            if (!branch) {
                return std::unexpected(branch.error());
            }
            if (branches.empty()) {
                labels = std::move(branch->Labels);
            }
            branches.push_back(std::move(branch->Plan));
            return {};
        };
        if (auto l = collect(setOp.Left()); !l) {
            return std::unexpected(l.error());
        }
        if (auto r = collect(setOp.Right()); !r) {
            return std::unexpected(r.error());
        }

        // The union takes the column names and labels of its first branch.
        TRelation unionAll{
            .Plan = NQumir::MakeIntrusive<TUnionAllOperator>(types, std::move(branches)), .Labels = std::move(labels)};
        if (auto annotated = Annotate(types, unionAll.Plan, context); !annotated) {
            return std::unexpected(annotated.error());
        }
        if (setOp.Quantifier == NSql::ESetQuantifier::All) {
            return unionAll;
        }

        auto outputNames = OutputColumnNames(unionAll.Plan, "UNION");
        if (!outputNames) {
            return std::unexpected(outputNames.error());
        }
        if (output) {
            output->emplace().InputLabels = unionAll.Labels;
        }
        return ApplyDistinct(types, std::move(unionAll), *outputNames, context);
    }

    if (setOp.Op == NSql::TSqlSetOp::EOp::Intersect
        || setOp.Op == NSql::TSqlSetOp::EOp::Except)
    {
        const bool isIntersect = setOp.Op == NSql::TSqlSetOp::EOp::Intersect;
        const std::string opName = isIntersect ? "INTERSECT" : "EXCEPT";
        if (setOp.Quantifier == NSql::ESetQuantifier::All) {
            return std::unexpected(TError(opName + " ALL is not supported yet"));
        }

        auto left = BuildQueryBody(types, setOp.Left(), context);
        if (!left) {
            return std::unexpected(left.error());
        }
        auto right = BuildQueryBody(types, setOp.Right(), context);
        if (!right) {
            return std::unexpected(right.error());
        }

        auto leftNames = OutputColumnNames(left->Plan, opName + " left branch");
        if (!leftNames) {
            return std::unexpected(leftNames.error());
        }
        auto rightNames = OutputColumnNames(right->Plan, opName + " right branch");
        if (!rightNames) {
            return std::unexpected(rightNames.error());
        }
        if (leftNames->size() != rightNames->size()) {
            return std::unexpected(TError(
                opName + " branches must have the same number of columns"));
        }

        auto leftDistinct = ApplyDistinct(types, std::move(*left), *leftNames, context);
        if (!leftDistinct) {
            return leftDistinct;
        }
        auto rightDistinct = ApplyDistinct(types, std::move(*right), *rightNames, context);
        if (!rightDistinct) {
            return rightDistinct;
        }
        std::vector<std::pair<std::string, std::string>> keys;
        keys.reserve(leftNames->size());
        for (size_t i = 0; i < leftNames->size(); ++i) {
            keys.emplace_back((*leftNames)[i], (*rightNames)[i]);
        }

        auto join = MakeJoin(
            types, leftDistinct->Plan, std::move(rightDistinct->Plan),
            std::move(keys),
            isIntersect ? EJoinType::LeftSemi : EJoinType::LeftAnti);
        if (!join) {
            return std::unexpected(join.error());
        }
        // Set membership uses IS NOT DISTINCT FROM semantics, including NULLs.
        for (auto& key : TMaybeOp<TJoinOperator>(*join).Cast()->MutableKeys()) {
            key.NullsEqual = true;
        }
        return TRelation{.Plan = std::move(*join), .Labels = std::move(leftDistinct->Labels)};
    }

    return std::unexpected(TError("unsupported set operation"));
}

std::expected<TRelation, TError> BuildQuery(
    NQumir::NAst::TTypeFactory& types,
    const NSql::TSqlQuery& query,
    TBuildContext& context,
    std::optional<TSelectOutput>* output,
    size_t bindingColumns)
{
    // A query without ORDER BY or LIMIT ends in the projection of its body, so an
    // enclosing query, e.g. `(SELECT ...) ORDER BY ...`, may extend it.
    auto finish = [&](std::expected<TRelation, TError> plan, std::optional<TSelectOutput>& select,
        const TBuildContext& scope) -> std::expected<TRelation, TError>
    {
        if (!plan) {
            return plan;
        }
        if (output && !query.OrderBy() && !query.Limit() && !query.Offset()) {
            *output = std::move(select);
            return plan;
        }
        if (query.OrderBy() || query.Limit() || query.Offset()) {
            if (const auto windowing = Windowing(plan->Plan); windowing != EWindowing::None) {
                return std::unexpected(NotSupportedOver(query.OrderBy() ? "ORDER BY" : "LIMIT", windowing));
            }
        }
        if (bindingColumns > 0) {
            return ApplyBindingLimit(
                types, query, std::move(*plan), select ? &*select : nullptr, scope, bindingColumns);
        }
        auto ordered = ApplyOrderBy(types, query, std::move(*plan), select ? &*select : nullptr, scope);
        if (!ordered) {
            return ordered;
        }
        return ApplyLimit(types, query, std::move(*ordered));
    };
    if (!query.WithClause()) {
        std::optional<TSelectOutput> select;
        return finish(BuildQueryBody(types, query.Body(), context, &select), select, context);
    }
    if (query.WithClause()->Recursive) {
        return std::unexpected(TError("WITH RECURSIVE is not supported yet"));
    }

    const auto ctes = CteMap(*query.WithClause());

    // CTE-aware factory: a CTE name is built once as a canonical definition
    // (shared by every reference via TCteRef); other names fall back to the base
    // sources. Nested CTEs memoize into a DAG. Stack-local - definitions survive
    // via the shared_ptr the TCteRef holds.
    struct TBuiltCte {
        TCteDefinitionPtr Definition;
        std::vector<std::string> Labels;
    };
    std::map<std::string, TBuiltCte> builtDefs;
    // A CTE body sees only the CTEs defined before it (no RECURSIVE): its own name
    // and later ones resolve to the enclosing scope, as in PostgreSQL.
    std::map<std::string, size_t> positions;
    const auto definitions = query.WithClause()->Ctes();
    for (size_t i = 0; i < definitions.size(); ++i) {
        positions[ToLower(definitions[i]->Name)] = i;
    }
    size_t visible = definitions.size();
    TBuildContext inner{
        .Annotation = context.Annotation, .Folder = context.Folder, .SourceAliases = context.SourceAliases};
    inner.Sources = [&](std::string_view name) -> std::expected<TRelation, TError> {
        const std::string lower = ToLower(std::string(name));
        auto it = ctes.find(lower);
        if (it == ctes.end() || positions.at(lower) >= visible) {
            return context.Sources(name);
        }
        auto cached = builtDefs.find(lower);
        if (cached == builtDefs.end()) {
            // A definition is optimized as a plan of its own and numbers its sources apart.
            auto aliases = std::exchange(inner.SourceAliases, {});
            const size_t outerVisible = std::exchange(visible, positions.at(lower));
            auto plan = BuildQuery(types, *it->second->Query(), inner);
            visible = outerVisible;
            inner.SourceAliases = std::move(aliases);
            if (!plan) {
                return std::unexpected(plan.error());
            }
            if (it->second->Columns()) {
                plan = ApplyColumnAliases(types, std::move(*plan), it->second->Columns()->Items, inner);
                if (!plan) {
                    return std::unexpected(plan.error());
                }
            }
            auto definition = std::make_shared<TCteDefinition>();
            definition->OutputType = plan->Plan->OutputColumns();
            definition->Plan = std::move(plan->Plan);
            cached = builtDefs.emplace(lower, TBuiltCte{std::move(definition), std::move(plan->Labels)}).first;
        }
        return TRelation{
            .Plan = NQumir::MakeIntrusive<TCteRef>(types, cached->second.Definition), .Labels = cached->second.Labels};
    };

    std::optional<TSelectOutput> select;
    return finish(BuildQueryBody(types, query.Body(), inner, &select), select, inner);
}

} // namespace

std::expected<TOperatorPtr, TError> BuildPlan(
    NQumir::NAst::TTypeFactory& types,
    const NKernel::TAnnotationContext& annotation,
    TConstFolder& folder,
    const NQdb::NSql::TSqlNodePtr& query,
    const TTableSourceFactory& sources)
{
    auto root = NSql::TMaybeNode<NSql::TSqlQuery>(query);
    if (!root) {
        return std::unexpected(TError("expected a query"));
    }
    std::unordered_set<std::string> sourceAliases;
    TBuildContext context{
        .Sources = [&](std::string_view table) -> std::expected<TRelation, TError> {
            auto plan = sources(types, table);
            if (!plan) {
                return std::unexpected(plan.error());
            }
            // Every loader's table comes through here, and none may bring in an internal name.
            if (auto source = TMaybeOp<TSourceOperator>(*plan)) {
                const auto& columns = source.Cast()->TableSchema().Columns;
                for (size_t i = 0; i < columns.size(); ++i) {
                    if (columns[i].Name.contains(InternalNameMarker)) {
                        return std::unexpected(TError("table '" + std::string(table) + "': the name of column "
                            + std::to_string(i + 1) + " contains the control character U+0001"));
                    }
                }
            }
            return Relation(std::move(*plan));
        },
        .Annotation = annotation,
        .Folder = folder,
        .SourceAliases = sourceAliases,
    };
    auto relation = BuildQuery(types, *root.Cast(), context);
    if (!relation) {
        return std::unexpected(relation.error());
    }
    // The query's output columns carry their SQL names, repeated ones included.
    auto plan = RenameOutputs(types, relation->Plan, relation->Labels, context);
    if (!plan) {
        return plan;
    }
    if (auto grouped = GroupByHopWindows(types, *plan, annotation); !grouped) {
        return std::unexpected(grouped.error());
    }
    AssignCteIds(*plan);
    return plan;
}

} // namespace NQdb
