#include <qdb/kernel/annotate_type.h>

#include <qdb/catalog/external_module.h>
#include <qdb/kernel/builder.h>
#include <qdb/kernel/cast_rules.h>
#include <qdb/kernel/gen.h>
#include <qdb/kernel/query_modules.h>
#include <qdb/kernel/vm_function.h>
#include <qdb/plan/clone_expr.h>
#include <qdb/plan/internal_names.h>
#include <qdb/plan/ops/operator.h>
#include <qdb/plan/passes/flatten_conjuncts.h>
#include <qdb/plan/passes/flatten_disjuncts.h>
#include <qdb/modules/qumirdb.h>
#include <qdb/plan/types/date.h>
#include <qdb/plan/types/decimal.h>
#include <qdb/plan/types/dict_string.h>
#include <qdb/plan/types/literals.h>
#include <qdb/plan/types/nullable.h>
#include <qdb/plan/types/type_text.h>
#include <qdb/utils/module_path.h>
#include <qdb/utils/nesting.h>

#include <qumir/error.h>
#include <qumir/parser/core/printer.h>
#include <qumir/frontend/source_module_loader.h>

#include <algorithm>
#include <bit>
#include <charconv>
#include <cmath>
#include <expected>
#include <functional>
#include <iterator>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <tuple>
#include <type_traits>
#include <unordered_map>
#include <utility>
#include <variant>
#include <vector>

namespace NQdb::NKernel {

using namespace NQumir::NAst;
using namespace NQumir::NAst::NLiterals;

namespace {

[[noreturn]] void ThrowTyping(std::string_view stage, const std::string& cause) {
    throw NQumir::TError(
        "project type inference [" + std::string(stage) + "]: " + cause);
}

class TTemporalEraser {
public:
    explicit TTemporalEraser(NQumir::NAst::TTypeFactory& types)
        : Types_(types)
    {}

    TTypePtr Erase(const TTypePtr& type) {
        if (!type) {
            return type;
        }
        if (auto it = Erased_.find(type); it != Erased_.end()) {
            return it->second;
        }
        const TTypePtr erased = EraseNew(type);
        Erased_.emplace(type, erased);
        return erased;
    }

    void Erase(const TExprPtr& expr) {
        if (!expr) {
            return;
        }
        expr->Type = Erase(expr->Type);
        if (auto maybeFun = TMaybeNode<TFunDecl>(expr)) {
            auto fun = maybeFun.Cast();
            fun->RetType = Erase(fun->RetType);
            for (auto& generic : fun->GenericParams) {
                generic.ValueType = Erase(generic.ValueType);
            }
        }
        for (auto& child : expr->MutableChildren()) {
            Erase(child);
        }
    }

private:
    // Named types other than Nullable are the kernels' own and hold no DATE, TIMESTAMP or
    // INTERVAL.
    TTypePtr EraseNew(const TTypePtr& type) {
        if (const auto* storage = TemporalStorageType(type)) {
            return storage;
        }
        if (IsNullableType(type)) {
            return MakeNullableType(Types_, Erase(UnwrapNullableType(type)));
        }
        if (auto structure = TMaybeType<TStructType>(type)) {
            auto fields = structure.Cast()->Fields;
            for (auto& [_, field] : fields) {
                field = Erase(field);
            }
            return Types_.MakeStruct(std::move(fields));
        }
        if (auto maybeFunction = TMaybeType<TFunctionType>(type)) {
            auto function = maybeFunction.Cast();
            auto params = function->ParamTypes;
            for (auto& param : params) {
                param = Erase(param);
            }
            return Types_.MakeFunction(std::move(params), Erase(function->ReturnType));
        }
        if (auto pointer = TMaybeType<TPointerType>(type)) {
            return Types_.MakePointer(Erase(pointer.Cast()->PointeeType));
        }
        if (auto reference = TMaybeType<TReferenceType>(type)) {
            return Types_.MakeReference(Erase(reference.Cast()->ReferencedType));
        }
        if (auto maybeArray = TMaybeType<TArrayType>(type)) {
            auto array = maybeArray.Cast();
            return Types_.MakeArray(Erase(array->ElementType), array->Arity);
        }
        return type;
    }

    NQumir::NAst::TTypeFactory& Types_;
    std::unordered_map<TTypePtr, TTypePtr> Erased_;
};

// Planner column type -> the qumir type the annotator should see. String columns are
// StringView in kernels; nullable columns use qumirdb.oz's Nullable[T] alias so
// operator result types come from the same source-module overloads kernels use.
TTypePtr ToQumirType(NQumir::NAst::TTypeFactory& types, const TTypePtr& type) {
    if (!type) {
        return type;
    }
    if (IsNullableType(type)) {
        return types.MakeNamed(
            "Nullable",
            nullptr,
            std::vector<TGenericArg>{
                TGenericArg::TypeArg(ToQumirType(types, UnwrapNullableType(type)))});
    }
    if (auto decimal = DecimalSpecOfValueType(type)) {
        return DecimalStorageType(types, *decimal);
    }
    if (const auto* storage = TemporalStorageType(type)) {
        return storage;
    }
    if (TMaybeType<TStringType>(type)) {
        return NQumir::NRegistry::QumirDbNamedType(types, "StringView");
    }
    return type;
}

// Annotator result -> planner type. Map qumirdb.oz source-module aliases back to
// planner types.
TTypePtr FromQumirType(NQumir::NAst::TTypeFactory& types, const TTypePtr& type) {
    TTypePtr t = type;
    if (IsDecimalType(t) || TemporalStorageType(t)) {
        return t;
    }
    if (auto named = TMaybeType<TNamedType>(t);
        named && named.Cast()->Name == "Nullable" && !named.Cast()->TypeArgs.empty())
    {
        return MakeNullableType(types, FromQumirType(types, named.Cast()->TypeArgs.front().Type));
    }
    if (auto named = TMaybeType<TNamedType>(t); named && named.Cast()->Name == "StringView") {
        return types.Make<TStringType>();
    }
    // A `cast(... as date)` target and the qumirdb.oz DATE carry no argument, so map
    // them explicitly. DATE is an i32 to kernels.
    if (auto named = TMaybeType<TNamedType>(t); named && named.Cast()->Name == "DATE") {
        return MakeDateType(types);
    }
    return UnwrapNamedValueType(UnwrapNullableType(t));
}

// Finds the __result__ var in the annotated AST and returns its inferred type. The
// pipeline may rewrite/replace nodes, so we locate it by name rather than keeping a
// pointer to the pre-annotation node.
TTypePtr FindResultType(const TExprPtr& node, const std::string& resultName) {
    if (!node) {
        return nullptr;
    }
    if (auto var = TMaybeNode<TVarStmt>(node); var && var.Cast()->Name == resultName) {
        if (var.Cast()->Type) {
            return var.Cast()->Type;
        }
        if (var.Cast()->Init() && var.Cast()->Init()->Type) {
            return var.Cast()->Init()->Type;
        }
    }
    for (auto& child : node->MutableChildren()) {
        if (auto found = FindResultType(child, resultName)) {
            return found;
        }
    }
    return nullptr;
}

// Runs the real qumir annotator on a throwaway function whose params are the input
// columns, so external-function and operator return types come from qumirdb.oz.
class TTypingContext {
public:
    TTypingContext(
        NQumir::NAst::TTypeFactory& types,
        TQueryModules& modules,
        std::shared_ptr<const TExternalCatalogSnapshot> externalCatalog)
        : Frontend_(modules, {NUtils::ModuleFile("qumirdb.oz")})
        , ExternalCatalog_(std::move(externalCatalog))
    {
        if (ExternalCatalog_) {
            ExternalModuleNames_ = ExternalCatalog_->ModuleNames();
            if (auto error = Frontend_.RegisterExternalDeclarations(
                    *ExternalCatalog_))
            {
                LoadError_ = std::move(*error);
            }
        }
    }

    // Planner return type of an extern function declared in qumirdb.oz (e.g. qdb_substring
    // -> string), or nullptr if unknown. Built once from the resolver's external-function
    // set - a single qumirdb.oz compose, not a per-node one.
    TTypePtr ExternReturnType(const std::string& name) {
        EnsureExterns();
        auto it = ExternReturns_.find(name);
        return it == ExternReturns_.end() ? nullptr : it->second;
    }

    TTypePtr Annotate(const TExprPtr& expr, const TStructType& inputType) {
        if (LoadError_) {
            ThrowTyping("load qumirdb.oz", *LoadError_);
        }
        NQumir::TLocation loc{};

        std::vector<TParam> params;
        params.reserve(inputType.Fields.size());
        for (const auto& [name, type] : inputType.Fields) {
            params.push_back(NQumir::MakeIntrusive<TVarStmt>(loc, name, ToQumirType(Frontend_.Types(), type)));
        }

        // Annotation writes ->Type in place, so type a clone, not the plan's node.
        auto cloned = CloneExpr(expr);
        EraseTemporalTypes(Frontend_.Types(), cloned);
        // Unique names also make diagnostics and any resolver-owned generated
        // symbols unambiguous across independent annotation calls.
        const std::string functionName =
            Frontend_.UniqueName("__annotate_");
        const std::string resultName = "__result_" + functionName;
        auto resultVar = NQumir::MakeIntrusive<TVarStmt>(loc, resultName, nullptr);
        resultVar->Init() = cloned;
        auto body = NQumir::MakeIntrusive<TBlockExpr>(
            loc, std::vector<TExprPtr>{resultVar});
        auto fn = NQumir::MakeIntrusive<TFunDecl>(
            loc, functionName, std::vector<TGenericParam>{},
            std::move(params), body, Frontend_.Types().Make<TVoidType>());
        std::vector<TExprPtr> statements{
            NQumir::MakeIntrusive<TUseExpr>(loc, "qumirdb")};
        for (const auto& moduleName : ExternalModuleNames_) {
            statements.push_back(NQumir::MakeIntrusive<TUseExpr>(loc, moduleName));
        }
        statements.push_back(fn);
        TExprPtr module = NQumir::MakeIntrusive<TBlockExpr>(loc, std::move(statements));

        auto transformed = Frontend_.Transform(std::move(module));
        if (!transformed) {
            ThrowTyping("annotate", transformed.error());
        }
        auto type = FindResultType(*transformed, resultName);
        if (!type) {
            throw NQumir::TError(
                "project type inference: annotator produced no type for '" +
                NQumir::NAst::NCore::PrintAst(expr) + "'");
        }
        return type;
    }

    TTypePtr ResolveCall(
        const std::string& name,
        const std::vector<TTypePtr>& argTypes)
    {
        NQumir::TLocation loc{};
        std::vector<std::pair<std::string, TTypePtr>> fields;
        std::vector<TExprPtr> args;
        fields.reserve(argTypes.size());
        args.reserve(argTypes.size());
        for (size_t i = 0; i < argTypes.size(); ++i) {
            const std::string argName = "__external_arg_" + std::to_string(i);
            fields.emplace_back(argName, UnwrapNullableType(argTypes[i]));
            args.push_back(NQumir::MakeIntrusive<TIdentExpr>(loc, argName));
        }
        auto call = NQumir::MakeIntrusive<TCallExpr>(
            loc, NQumir::MakeIntrusive<TIdentExpr>(loc, name), std::move(args));
        return FromQumirType(Frontend_.Types(), Annotate(call, *Frontend_.Types().MakeStruct(std::move(fields))));
    }

    TTypePtr ResolveQumirdbCall(const std::string& name, const std::vector<TTypePtr>& argTypes) {
        auto key = std::pair{name, argTypes};
        if (auto it = QumirdbCalls_.find(key); it != QumirdbCalls_.end()) {
            return it->second;
        }
        if (LoadError_) {
            ThrowTyping("load qumirdb.oz", *LoadError_);
        }
        TTypePtr type = nullptr;
        try {
            type = ResolveCall(name, argTypes);
        } catch (const NQumir::TError&) {
            // No overload takes the arguments.
        }
        QumirdbCalls_.emplace(std::move(key), type);
        return type;
    }

private:
    // Snapshots every function's return type by name from the parsed modules, without a
    // composition. Extern decls have an empty `(block)` body, not nullptr, so the module ASTs
    // are walked instead of TNameResolver::GetExternalFunctions.
    void EnsureExterns() {
        if (ExternsBuilt_ || LoadError_) {
            return;
        }
        ExternsBuilt_ = true;
        for (const auto* module : Frontend_.SourceModules()) {
            CollectReturns(module->Ast);
        }
    }

    void CollectReturns(const TExprPtr& node) {
        if (!node) {
            return;
        }
        if (auto fn = TMaybeNode<TFunDecl>(node);
            fn && fn.Cast()->RetType && !fn.Cast()->Name.empty())
        {
            ExternReturns_.emplace(fn.Cast()->Name, FromQumirType(Frontend_.Types(), fn.Cast()->RetType));
        }
        for (auto& child : node->MutableChildren()) {
            CollectReturns(child);
        }
    }

    TVmFrontendContext Frontend_;
    std::optional<std::string> LoadError_;
    bool ExternsBuilt_ = false;
    std::unordered_map<std::string, TTypePtr> ExternReturns_;
    // Each query types a call again in later passes; Annotate composes a module per call.
    std::map<std::pair<std::string, std::vector<TTypePtr>>, TTypePtr> QumirdbCalls_;
    std::shared_ptr<const TExternalCatalogSnapshot> ExternalCatalog_;
    std::vector<std::string> ExternalModuleNames_;
};

} // namespace

struct TExternalTypingResolver::TImpl {
    TImpl(
        NQumir::NAst::TTypeFactory& types,
        std::shared_ptr<TQueryModules> modules,
        std::shared_ptr<const TExternalCatalogSnapshot> catalog)
        : Types(types)
        , Modules(std::move(modules))
        , ExternalCatalog(std::move(catalog))
    {
    }

    TTypingContext& Typing() {
        if (!Context) {
            Context.emplace(Types, *Modules, ExternalCatalog);
        }
        return *Context;
    }

    NQumir::NAst::TTypeFactory& Types;
    std::shared_ptr<TQueryModules> Modules;
    std::shared_ptr<const TExternalCatalogSnapshot> ExternalCatalog;
    std::optional<TTypingContext> Context;
};

TExternalTypingResolver::TExternalTypingResolver(
    NQumir::NAst::TTypeFactory& types,
    std::shared_ptr<TQueryModules> modules,
    std::shared_ptr<const TExternalCatalogSnapshot> catalog)
    : Impl_(std::make_shared<TImpl>(types, std::move(modules), std::move(catalog)))
{
}

TExternalTypingResolver::~TExternalTypingResolver() = default;

TTypePtr TExternalTypingResolver::ResolveCall(
    const std::string& name,
    const std::vector<TTypePtr>& argTypes)
{
    auto returnType = Impl_->Typing().ResolveCall(name, argTypes);
    if (Impl_->ExternalCatalog) {
        Impl_->ExternalCatalog->RememberResolvedReturnType(
            name, argTypes, returnType);
    }
    return returnType;
}

TTypePtr TExternalTypingResolver::QumirdbReturnType(const std::string& name) {
    return Impl_->Typing().ExternReturnType(name);
}

TTypePtr TExternalTypingResolver::ResolveQumirdbCall(
    const std::string& name,
    const std::vector<TTypePtr>& argTypes)
{
    return Impl_->Typing().ResolveQumirdbCall(name, argTypes);
}

void EraseTemporalTypes(NQumir::NAst::TTypeFactory& types, const TExprPtr& ast) {
    TTemporalEraser(types).Erase(ast);
}

TAnnotationContext MakeAnnotationContext(
    NQumir::NAst::TTypeFactory& types,
    std::shared_ptr<const TModuleBase> base,
    std::shared_ptr<const TExternalCatalogSnapshot> catalog,
    size_t maxNesting)
{
    auto modules = std::make_shared<TQueryModules>(types, std::move(base));
    auto resolver = std::make_shared<TExternalTypingResolver>(types, modules, catalog);
    return {
        .ExternalCatalog = std::move(catalog),
        .Resolver = std::move(resolver),
        .Modules = std::move(modules),
        .MaxNesting = maxNesting,
    };
}

namespace {

// The name of the function that a call names, empty for any other node.
const std::string& CalleeName(const TExprPtr& e) {
    static const std::string none;
    auto call = TMaybeNode<TCallExpr>(e);
    auto callee = TMaybeNode<TIdentExpr>(call ? call.Cast()->Callee().Get() : nullptr);
    return callee ? callee.Cast()->Name : none;
}

// Remembered and exact catalog declarations first; otherwise the Qumir annotator
// resolves the overload, as for a coercion.
TTypePtr ExternalReturnType(
    const TAnnotationContext& context,
    const std::string& name,
    const std::vector<TTypePtr>& argTypes)
{
    const auto& catalog = context.ExternalCatalog;
    if (!catalog || !catalog->HasFunction(name)) {
        return nullptr;
    }
    if (auto resolved = catalog->ResolveReturnType(name, argTypes); resolved && *resolved) {
        return **resolved;
    }
    return context.Resolver->ResolveCall(name, argTypes);
}

// The SQL spelling of a construct the parser lowers to a qumirdb.oz function.
const std::string& SqlFunctionName(const std::string& name) {
    static const std::map<std::string, std::string> constructs{
        {"qdb_date_year", "extract"},
        {"qdb_string_view_sql_like", "like"},
        {"qdb_substring", "substring"},
    };
    auto found = constructs.find(name);
    return found == constructs.end() ? name : found->second;
}

[[noreturn]] void ThrowNoFunction(const TCallExpr& call, const std::string& name, const std::vector<TTypePtr>& argTypes) {
    std::string names;
    for (const auto& argType : argTypes) {
        names += (names.empty() ? "" : ", ") + SqlTypeName(argType);
    }
    throw NQumir::TError(call.Location, "function " + SqlFunctionName(name) + "(" + names + ") does not exist");
}

// An integer whose every value is a BIGINT: an argument of timestamp_s/ms/us or a factor of
// an INTERVAL, which a plain cast to BIGINT would wrap otherwise.
bool IsBigintRange(const TTypePtr& t) {
    auto integer = TMaybeType<TIntegerType>(t);
    return integer && integer.Cast()->BitWidth() <= (integer.Cast()->IsSigned() ? 64 : 32);
}

// timestamp_s/ms/us(BIGINT) -> TIMESTAMP and epoch_s/ms/us(TIMESTAMP) -> BIGINT, else
// nullptr: kernels see both as i64, so the planner checks the SQL types. Calendar months
// (the parser's qdb_date_add_months) have no fixed length, so they apply to a DATE only.
TTypePtr TimeCallType(NQumir::NAst::TTypeFactory& types, const TCallExpr& call, const std::string& name,
    const std::vector<TTypePtr>& argTypes)
{
    if ((name == "qdb_date_add_months" || name == "qdb_date_sub_months") && !argTypes.empty()
        && (IsTimestampType(argTypes[0]) || IsIntervalType(argTypes[0])))
    {
        throw NQumir::TError(call.Location,
            "a month or year INTERVAL applies to a DATE only, not to " + SqlTypeName(UnwrapNullableType(argTypes[0])));
    }
    const bool toTimestamp = name == "timestamp_s" || name == "timestamp_ms" || name == "timestamp_us";
    if (!toTimestamp && name != "epoch_s" && name != "epoch_ms" && name != "epoch_us") {
        return nullptr;
    }
    const TTypePtr arg = argTypes.size() == 1 && argTypes[0] ? UnwrapNullableType(argTypes[0]) : nullptr;
    if (argTypes.size() != 1 || (arg && !(toTimestamp ? IsBigintRange(arg) : IsTimestampType(arg)))) {
        ThrowNoFunction(call, name, argTypes);
    }
    return toTimestamp ? MakeTimestampType(types) : types.MakeInteger();
}

// A call is typed by a compiled-module function from the external catalog or by the
// qumirdb.oz overload that takes its argument types. Any other name is an unknown
// function: left untyped, the call would read as a bare NULL and turn the expression
// around it into NULL.
TTypePtr CallReturnType(
    NQumir::NAst::TTypeFactory& types,
    const TAnnotationContext& context,
    const TCallExpr& call,
    const std::string& name,
    const std::vector<TTypePtr>& argTypes)
{
    if (auto type = TimeCallType(types, call, name, argTypes)) {
        return type;
    }
    if (auto type = ExternalReturnType(context, name, argTypes)) {
        return type;
    }
    auto type = context.Resolver->QumirdbReturnType(name);
    if (!type) {
        throw NQumir::TError(call.Location, "unknown function: " + name);
    }
    // An untyped NULL argument gives no type to choose an overload by.
    if (std::ranges::find(argTypes, nullptr) != argTypes.end()) {
        return type;
    }
    if (auto resolved = context.Resolver->ResolveQumirdbCall(name, argTypes)) {
        return resolved;
    }
    ThrowNoFunction(call, name, argTypes);
}

using NQumir::TLocation;

// --- small AST builders ---------------------------------------------------------
TExprPtr Ident(const std::string& n, TLocation loc) {
    return NQumir::MakeIntrusive<TIdentExpr>(loc, n);
}
// Access `.Value`/`.Valid` of a (freshly cloned) nullable operand. Cloning keeps the
// AST a tree - the operand is referenced from both the guard and the result, so a shared
// node would be annotated/lowered twice.
TExprPtr FieldOf(const TExprPtr& obj, const char* field, TLocation loc) {
    return NQumir::MakeIntrusive<TFieldAccessExpr>(loc, CloneExpr(obj), field);
}
TExprPtr BoolLit(NQumir::NAst::TTypeFactory& types, bool v, TLocation loc) {
    return NQumir::MakeIntrusive<TNumberExpr>(loc, v, types);
}
TExprPtr Bin(const char* op, TExprPtr a, TExprPtr b, TLocation loc) {
    return NQumir::MakeIntrusive<TBinaryExpr>(loc, TOperator(std::string_view(op)),
        std::move(a), std::move(b));
}
TExprPtr Not(TExprPtr a, TLocation loc) {
    return NQumir::MakeIntrusive<TUnaryExpr>(loc, TOperator(std::string_view("!")), std::move(a));
}
TExprPtr MakeNull(TLocation loc) {
    return NQumir::MakeIntrusive<TCallExpr>(loc, Ident("qdb_sql_null", loc), std::vector<TExprPtr>{});
}

// A bare SQL NULL desugars to `qdb_sql_null()`; a missing CASE ELSE is a null child.
bool IsNullLiteral(const TExprPtr& e) {
    return !e || CalleeName(e) == "qdb_sql_null";
}

} // namespace

// A CASE/`if`, COALESCE or operator over such values only is NULL on every row.
bool IsNullOnly(const TExprPtr& e) {
    if (IsNullLiteral(e)) {
        return true;
    }
    if (auto ifp = TMaybeNode<TIfExpr>(e)) {
        return IsNullOnly(ifp.Cast()->Then()) && IsNullOnly(ifp.Cast()->Else());
    }
    if (auto un = TMaybeNode<TUnaryExpr>(e)) {
        return IsNullOnly(un.Cast()->Operand);
    }
    if (auto bin = TMaybeNode<TBinaryExpr>(e)) {
        return IsNullOnly(bin.Cast()->Left()) && IsNullOnly(bin.Cast()->Right());
    }
    return CalleeName(e) == "coalesce" && std::ranges::all_of(TMaybeNode<TCallExpr>(e).Cast()->Args(), IsNullOnly);
}

namespace {

// An untyped NULL is a NULL-only expression that no operand gives a type (`NULL`,
// `CASE WHEN c THEN NULL END`, `NULL + NULL`). The context that consumes it supplies one.
bool IsUntypedNull(const TExprPtr& e, const TTypePtr& type) {
    return !type && IsNullOnly(e);
}

// A value context with nothing to type an untyped NULL (`SELECT NULL AS x`) gives it
// INTEGER, the type DuckDB resolves such a column to: every value is NULL, and a plain
// fixed-width column composes with the operators and outputs downstream.
TTypePtr UntypedNullValueType(NQumir::NAst::TTypeFactory& types) {
    return types.MakeInteger(TIntegerType::I32);
}

// SQL string functions that produce new bytes: `strcat` (the parser's `a || b`),
// `upper` and `lower` become a runtime call taking the kernel's scratch arena first.
const char* ArenaStringFunction(const std::string& name) {
    if (name == "strcat") {
        return "qdb_string_concat";
    }
    if (name == "upper") {
        return "qdb_string_upper";
    }
    if (name == "lower") {
        return "qdb_string_lower";
    }
    return nullptr;
}

bool IsComparison(TOperator op) {
    return op == "<" || op == ">" || op == "<=" || op == ">=" || op == "==" || op == "!=";
}
bool IsLogical(TOperator op) { return op == "&&" || op == "||"; }

TTypePtr ValueType(const TTypePtr& t) { return t ? UnwrapNullableType(t) : t; }

// Whether a value of the planner type may be NULL; an untyped NULL has no type.
bool MayBeNull(const TTypePtr& type) {
    return !type || IsNullableType(type);
}

// SQL NULL propagation: an operand that may be NULL makes the result Nullable.
TTypePtr WithNulls(NQumir::NAst::TTypeFactory& types, const TTypePtr& type, bool nulls) {
    return type && nulls ? MakeNullableType(types, UnwrapNullableType(type)) : type;
}

// The kernel type of a Nullable `value`.
TTypePtr NullableQ(NQumir::NAst::TTypeFactory& types, const TTypePtr& value) {
    return ToQumirType(types, MakeNullableType(types, value));
}

// The NULL of a value type and its planner type.
std::pair<TExprPtr, TTypePtr> TypedNull(NQumir::NAst::TTypeFactory& types, const TTypePtr& value, TLocation loc) {
    return {
        NQumir::MakeIntrusive<TCastExpr>(loc, MakeNull(loc), NullableQ(types, value)),
        MakeNullableType(types, value),
    };
}

// An expanded untyped NULL becomes the NULL of the value type its context gives it. A
// predicate is a boolean context, so its untyped NULL is NULL[bool] (`WHERE NULL`,
// `CASE WHEN NULL`): the kernel then tests it like any other nullable predicate.
std::pair<TExprPtr, TTypePtr> TypeUntypedNull(
    NQumir::NAst::TTypeFactory& types,
    std::pair<TExprPtr, TTypePtr> expanded,
    const TTypePtr& value)
{
    return IsUntypedNull(expanded.first, expanded.second)
        ? TypedNull(types, value, expanded.first->Location)
        : expanded;
}

// Of value types, through the names of qumirdb.oz.
bool IsInt(const TTypePtr& t) {
    return static_cast<bool>(MaybeIntegerType(UnwrapNamedValueType(t)));
}
bool IsFloat(const TTypePtr& t) {
    return static_cast<bool>(TMaybeType<TFloatType>(UnwrapNamedValueType(t)));
}

// A TIMESTAMP or an INTERVAL: microseconds, with operators of their own.
bool IsMicros(const TTypePtr& type) {
    return IsTimestampType(type) || IsIntervalType(type);
}

bool IsReal(const TTypePtr& t) {
    auto floating = TMaybeType<TFloatType>(UnwrapNamedValueType(t));
    return floating && floating.Cast()->Width == TFloatType::F32;
}

// A number PostgreSQL computes exactly: an integer or a decimal.
bool IsExactNumber(const TTypePtr& t) {
    return IsDecimalType(t) || (IsInt(t) && !IsTemporalType(t));
}

// One operand REAL and the other another number (value types). PostgreSQL has REAL
// operators only for two REAL operands and widens REAL to DOUBLE PRECISION otherwise.
bool MixesReal(const TTypePtr& a, const TTypePtr& b) {
    auto isNumber = [](const TTypePtr& t) {
        return IsDecimalType(t) || IsInt(t) || IsFloat(t);
    };
    return isNumber(a) && isNumber(b) && IsReal(a) != IsReal(b);
}

// Whether `e` is an integer literal whose value `type` can represent (Qumir's
// IntegerLiteralFits). Such a literal adopts the other operand's integer type; one that
// does not fit keeps i64 and widens the operation.
bool IntLiteralFits(const TExprPtr& e, const TTypePtr& type) {
    auto n = TMaybeNode<TNumberExpr>(e);
    auto integer = MaybeIntegerType(type);
    if (!n || n.Cast()->IsFloat() || !integer) {
        return false;
    }
    const int64_t value = n.Cast()->IntValue;
    const int bits = integer.Cast()->BitWidth();
    if (!integer.Cast()->IsSigned()) {
        return value >= 0 && (bits >= 64 || value < (int64_t{1} << bits));
    }
    return bits >= 64 ||
        (value >= -(int64_t{1} << (bits - 1)) && value < (int64_t{1} << (bits - 1)));
}

TTypePtr NumericPreservingUnaryCall(
    const std::string& name,
    const std::vector<TTypePtr>& argTypes)
{
    if (name != "abs" || argTypes.size() != 1) {
        return nullptr;
    }
    const TTypePtr value = ValueType(argTypes[0]);
    if (IsDecimalType(value)) {
        return value;
    }
    return IsInt(value) || IsFloat(value) ? UnwrapNamedValueType(value) : nullptr;
}

// Mirrors qumir NTypeAnnotation::CommonNumericType + WideningIntOK for the types qdb sees
// (all ints signed): two floats give the wider, a float with an integer the float, two ints
// the wider. TODO(reuse): call qumir's own BinaryNumericResultType once it is exposed (see
// NULL_PROPAGATION_PASS_PLAN.md).
TTypePtr CommonNumeric(const TTypePtr& a, const TTypePtr& b) {
    auto af = TMaybeType<TFloatType>(a);
    auto bf = TMaybeType<TFloatType>(b);
    if (af && bf) {
        return af.Cast()->BitWidth() >= bf.Cast()->BitWidth() ? a : b;
    }
    if (af || bf) {
        return af ? a : b;
    }
    auto ai = MaybeIntegerType(a);
    auto bi = MaybeIntegerType(b);
    if (ai && bi) {
        return bi.Cast()->BitWidth() >= ai.Cast()->BitWidth() ? b : a;
    }
    return a;
}

[[noreturn]] void ThrowDecimalUnsupported(TOperator op, const char* detail) {
    throw NQumir::TError(
        "decimal operator '" + op.ToString() + "' is not supported: " + detail);
}

TDecimalSpec DecimalDivisionSpec(const TDecimalSpec& left, const TDecimalSpec& right) {
    const int32_t scale = std::max(6, left.Scale + right.Precision + 1);
    const int32_t intDigits = left.Precision - left.Scale + right.Scale;
    const int32_t precision = intDigits + scale;
    if (precision <= MaxDecimalPrecision) {
        return {.Precision = precision, .Scale = scale};
    }

    // SQL decimal division keeps integral digits first and reduces fractional scale
    // when precision would exceed DECIMAL(38, s).
    return {
        .Precision = MaxDecimalPrecision,
        .Scale = std::max(0, MaxDecimalPrecision - intDigits),
    };
}

// The digits of a product add, and so do the scales. The precision is capped at the
// 38 digits of i128 (the product can then overflow); a scale above 38 has no type.
TDecimalSpec DecimalProductSpec(TOperator op, const TDecimalSpec& left, const TDecimalSpec& right) {
    const int32_t scale = left.Scale + right.Scale;
    if (scale > MaxDecimalPrecision) {
        throw NQumir::TError("decimal operator '" + op.ToString() + "' needs scale " +
            std::to_string(scale) + ", above the DECIMAL maximum of " +
            std::to_string(MaxDecimalPrecision) +
            "; cast an operand to a smaller scale or to DOUBLE");
    }
    return {
        .Precision = std::min(MaxDecimalPrecision, left.Precision + right.Precision),
        .Scale = scale,
    };
}

// DECIMAL(38, s) operands leave no room for fractional digits in the quotient, and
// the reduced scale would truncate it below the dividend's own scale (150 / 8 at
// DECIMAL(38,30) gave 18). Such a quotient is a DOUBLE, as in DuckDB. A reduced
// scale that still holds the dividend's scale stays a DECIMAL: the division is then
// exact at that scale, and widening it would overflow the 128-bit dividend.
bool IsDecimalQuotientDouble(const TDecimalSpec& left, const TDecimalSpec& right) {
    return DecimalDivisionSpec(left, right).Scale < left.Scale;
}

// The DECIMAL that holds the values of both operands: the larger scale and the larger integer
// part, with `carry` digits more for a sum.
TDecimalSpec CommonDecimalSpec(const TDecimalSpec& l, const TDecimalSpec& r, int32_t carry = 0) {
    const int32_t scale = std::max(l.Scale, r.Scale);
    const int32_t intDigits = std::max(l.Precision - l.Scale, r.Precision - r.Scale);
    return {.Precision = std::min(MaxDecimalPrecision, intDigits + scale + carry), .Scale = scale};
}

} // namespace

std::optional<TDecimalLiteral> DecimalLiteralOf(const TExprPtr& e) {
    bool negative = false;
    TExprPtr inner = e;
    if (auto un = TMaybeNode<TUnaryExpr>(e); un && un.Cast()->Operator == "-") {
        negative = true;
        inner = un.Cast()->Operand;
    }
    auto num = TMaybeNode<TNumberExpr>(inner);
    if (!num || !num.Cast()->IsFloat() || IsReal(num.Cast()->Type)
        || !std::isfinite(num.Cast()->FloatValue))
    {
        return std::nullopt;
    }
    char buf[400];
    auto res = std::to_chars(buf, buf + sizeof(buf), std::fabs(num.Cast()->FloatValue),
        std::chars_format::fixed);
    if (res.ec != std::errc()) {
        return std::nullopt;
    }
    std::string_view text(buf, res.ptr - buf);
    const size_t dot = text.find('.');
    const std::string_view intPart = text.substr(0, dot);
    const std::string_view fracPart = dot == std::string_view::npos
        ? std::string_view() : text.substr(dot + 1);
    const int32_t scale = static_cast<int32_t>(fracPart.size());
    const bool intIsZero = intPart == "0";
    const int32_t precision = intIsZero ? std::max(scale, 1) : static_cast<int32_t>(intPart.size()) + scale;
    if (precision > 18) {
        return std::nullopt;
    }
    int64_t unscaled = 0;
    for (std::string_view part : {intPart, fracPart}) {
        for (char c : part) {
            unscaled = unscaled * 10 + (c - '0');
        }
    }
    return TDecimalLiteral{negative ? -unscaled : unscaled, {.Precision = precision, .Scale = scale}};
}

namespace {

// An integer beside a decimal (an operand of + - * %, a CASE branch, a COALESCE argument)
// counts as DECIMAL(w, 0), w being the digits of its SQL integer type (INTEGER is
// DECIMAL(10, 0)). An integer literal is a decimal of its own digits, like a fractional
// literal (TDecimalLiteral): 100 is DECIMAL(3, 0).
TDecimalSpec IntegerDecimalSpec(TExprPtr e, const TTypePtr& type) {
    if (auto un = TMaybeNode<TUnaryExpr>(e); un && un.Cast()->Operator == "-") {
        e = un.Cast()->Operand;
    }
    if (auto n = TMaybeNode<TNumberExpr>(e); n && !n.Cast()->IsFloat()) {
        const int64_t value = n.Cast()->IntValue;
        uint64_t magnitude = value < 0
            ? uint64_t{0} - static_cast<uint64_t>(value)
            : static_cast<uint64_t>(value);
        int32_t digits = 1;
        while (magnitude >= 10) {
            magnitude /= 10;
            ++digits;
        }
        return {.Precision = digits, .Scale = 0};
    }
    return {.Precision = IntegerDecimalDigits(*MaybeIntegerType(type).Cast()), .Scale = 0};
}

// The digits an operand of a decimal operation brings: its own spec, DECIMAL(w, 0) for an
// integer, and the widest precision for a float literal no decimal holds.
TDecimalSpec DecimalOperandSpec(const TExprPtr& e, const TTypePtr& value) {
    if (auto decimal = DecimalSpecOfValueType(value)) {
        return *decimal;
    }
    return IsInt(value) ? IntegerDecimalSpec(e, value) : TDecimalSpec{.Precision = MaxDecimalPrecision, .Scale = 0};
}

// A DECIMAL beside a non-literal DOUBLE is an approximate-number operation: as in DuckDB, the
// decimal is converted to DOUBLE and the result is DOUBLE, instead of rounding the DOUBLE to
// the decimal's scale. A fractional literal is not such an operand: it is a decimal of its
// own digits (see TDecimalLiteral), so by now it has a decimal spec.
bool IsDecimalBesideFloat(const std::optional<TDecimalSpec>& dl, const std::optional<TDecimalSpec>& dr,
    const TTypePtr& vl, const TTypePtr& vr)
{
    return (dl && !dr && IsFloat(vr)) || (dr && !dl && IsFloat(vl));
}

// A typed REAL literal (a folded constant) is a value, not a literal the query wrote.
bool IsFloatLiteral(TExprPtr e) {
    if (auto un = TMaybeNode<TUnaryExpr>(e); un && un.Cast()->Operator == "-") {
        e = un.Cast()->Operand;
    }
    auto num = TMaybeNode<TNumberExpr>(e);
    return num && num.Cast()->IsFloat() && !IsReal(num.Cast()->Type);
}

// IsDecimalBesideFloat for a binary operation. A float literal is a constant, not an
// approximate column: one that DecimalLiteralOf could not read as a decimal (more than 18
// digits) keeps meeting the decimal at the decimal's scale.
bool IsDecimalBesideFloat(const std::optional<TDecimalSpec>& dl, const std::optional<TDecimalSpec>& dr,
    const TTypePtr& vl, const TTypePtr& vr, const TExprPtr& le, const TExprPtr& re)
{
    return IsDecimalBesideFloat(dl, dr, vl, vr) && !IsFloatLiteral(dl ? re : le);
}

TTypePtr DecimalBinaryValueType(NQumir::NAst::TTypeFactory& types, TOperator op, const TExprPtr& le, const TExprPtr& re,
    TTypePtr vl, TTypePtr vr)
{
    auto dl = DecimalSpecOfValueType(vl);
    auto dr = DecimalSpecOfValueType(vr);
    if (dl && !dr && IsFloat(vr)) {
        if (auto lit = DecimalLiteralOf(re)) {
            dr = lit->Spec;
            vr = MakeDecimalType(types, lit->Spec);
        }
    } else if (dr && !dl && IsFloat(vl)) {
        if (auto lit = DecimalLiteralOf(le)) {
            dl = lit->Spec;
            vl = MakeDecimalType(types, lit->Spec);
        }
    }
    if (!dl && !dr) {
        return nullptr;
    }
    if (IsComparison(op)) {
        return types.Make<TBoolType>();
    }
    // DOUBLE % is not implemented (see the `%` check below), so it stays an error.
    if (op != "%" && IsDecimalBesideFloat(dl, dr, vl, vr, le, re)) {
        return types.MakeFloat();
    }
    if (op == "/") {
        if (dl && dr) {
            if (IsDecimalQuotientDouble(*dl, *dr)) {
                return types.MakeFloat();
            }
            return MakeDecimalType(types, DecimalDivisionSpec(*dl, *dr));
        }
        if (dl && !dr && IsInt(vr)) {
            return MakeDecimalType(types, *dl);
        }
        ThrowDecimalUnsupported(op, "only decimal / decimal and decimal / integer are implemented in qdb v1");
    }
    if (op == "%") {
        if ((!dl && !IsInt(vl)) || (!dr && !IsInt(vr))) {
            ThrowDecimalUnsupported(op, "only decimal % decimal and decimal % integer are implemented");
        }
        // DuckDB's rule: the common scale and the larger integer part of the operands.
        return MakeDecimalType(types, CommonDecimalSpec(DecimalOperandSpec(le, vl), DecimalOperandSpec(re, vr)));
    }
    if (op == "*") {
        if ((!dl && !IsInt(vl)) || (!dr && !IsInt(vr))) {
            ThrowDecimalUnsupported(op, "only decimal * decimal and decimal * integer are implemented");
        }
        return MakeDecimalType(types, DecimalProductSpec(op, DecimalOperandSpec(le, vl), DecimalOperandSpec(re, vr)));
    }
    if (op == "+" || op == "-") {
        if (!dl && !IsInt(vl) && !IsFloat(vl)) {
            ThrowDecimalUnsupported(op, "left operand cannot be converted to decimal");
        }
        if (!dr && !IsInt(vr) && !IsFloat(vr)) {
            ThrowDecimalUnsupported(op, "right operand cannot be converted to decimal");
        }
        // A float literal that no decimal holds is converted at the decimal's scale and
        // counts as the decimal's own type.
        const TDecimalSpec l = IsFloat(vl) ? *dr : DecimalOperandSpec(le, vl);
        const TDecimalSpec r = IsFloat(vr) ? *dl : DecimalOperandSpec(re, vr);
        return MakeDecimalType(types, CommonDecimalSpec(l, r, /*carry=*/1));
    }
    ThrowDecimalUnsupported(op, "operator is not implemented for decimal values");
}

bool IsStringValue(const TTypePtr& value) {
    return TMaybeType<TStringType>(value) || IsDictStringValueType(value);
}

// PostgreSQL has no operator between a string, a BOOLEAN and a number (or a DATE).
enum class EOperandClass { String, Boolean, Other };

EOperandClass OperandClass(const TTypePtr& value) {
    if (IsStringValue(value)) {
        return EOperandClass::String;
    }
    return TMaybeType<TBoolType>(value) ? EOperandClass::Boolean : EOperandClass::Other;
}

// The type two values of a CASE or COALESCE meet in. The expressions tell an integer literal
// beside a decimal, which counts by its digits (IntegerDecimalSpec).
TTypePtr CommonValueType(NQumir::NAst::TTypeFactory& types, const TExprPtr& ea, const TTypePtr& a, const TExprPtr& eb,
    const TTypePtr& b)
{
    if (auto same = CommonTemporalType(types, a, b)) {
        return same;
    }
    if (IsTemporalType(a) || IsTemporalType(b)
        || OperandClass(UnwrapNamedValueType(a)) != OperandClass(UnwrapNamedValueType(b)))
    {
        throw NQumir::TError(eb->Location, "types " + SqlTypeName(a) + " and " + SqlTypeName(b) + " cannot be matched");
    }
    const auto da = DecimalSpecOfValueType(a);
    const auto db = DecimalSpecOfValueType(b);
    if (IsDecimalBesideFloat(da, db, a, b)) {
        return UnwrapNamedValueType(da ? b : a);
    }
    return da || db
        ? MakeDecimalType(types, CommonDecimalSpec(DecimalOperandSpec(ea, a), DecimalOperandSpec(eb, b)))
        : CommonNumeric(a, b);
}

[[noreturn]] void ThrowNoOperator(TOperator op, const TExprPtr& le, const TTypePtr& vl, const TTypePtr& vr) {
    const std::string name = op == "=="_op ? "=" : op == "!="_op ? "<>" : op.ToString();
    throw NQumir::TError(le->Location,
        "operator does not exist: " + SqlTypeName(vl) + " " + name + " " + SqlTypeName(vr));
}

// The text of a quoted literal read as a typed constant must be one, as PostgreSQL
// reports when it types the literal; `at` is where the literal becomes the constant.
void CheckLiteralText(TLocation at, const std::expected<TExprPtr, std::string>& constant) {
    if (!constant) {
        throw NQumir::TError(at, constant.error());
    }
}

bool HoldsUntypedNull(const TAnnotationContext& context, const TExprPtr& e) {
    auto ident = TMaybeNode<TIdentExpr>(e);
    return ident && context.IsNullColumn && context.IsNullColumn(ident.Cast()->Name);
}

// A TIMESTAMP compares with a TIMESTAMP, a DATE (cast to TIMESTAMP by CoerceStringLiterals)
// and a quoted literal, read as a timestamp; an INTERVAL with an INTERVAL only.
void CheckMicrosComparable(NQumir::NAst::TTypeFactory& types, const TAnnotationContext& context, TOperator op,
    const TExprPtr& le, const TExprPtr& re, const TTypePtr& vl, const TTypePtr& vr)
{
    if (CommonTemporalType(types, vl, vr)) {
        return;
    }
    const bool quotedLeft = IsStringValue(vl);
    const auto& quoted = quotedLeft ? le : re;
    const auto* literal = QuotedLiteral(quoted);
    if (literal && IsTimestampType(quotedLeft ? vr : vl)) {
        if (!HoldsUntypedNull(context, quotedLeft ? re : le)) {
            CheckLiteralText(quoted->Location, ParseTimestampLiteral(types, quoted->Location, literal->Value));
        }
        return;
    }
    ThrowNoOperator(op, le, vl, vr);
}

// Operands of different classes do not compare. A quoted literal is read as a BOOLEAN
// beside a BOOLEAN, as a date beside a DATE (both CoerceStringLiterals) and beside an
// INTEGER, which kernels compare as a day count.
void CheckComparable(NQumir::NAst::TTypeFactory& types, const TAnnotationContext& context, TOperator op,
    const TExprPtr& le, const TExprPtr& re, const TTypePtr& lt, const TTypePtr& rt)
{
    const TTypePtr vl = UnwrapNamedValueType(ValueType(lt));
    const TTypePtr vr = UnwrapNamedValueType(ValueType(rt));
    if (vl && vr && (IsMicros(vl) || IsMicros(vr))) {
        CheckMicrosComparable(types, context, op, le, re, vl, vr);
        return;
    }
    if (!vl || !vr || OperandClass(vl) == OperandClass(vr)) {
        return;
    }
    const bool quotedLeft = IsStringValue(vl);
    const auto& quoted = quotedLeft ? le : re;
    const auto& other = quotedLeft ? vr : vl;
    auto integer = TMaybeType<TIntegerType>(other);
    const auto* literal = QuotedLiteral(quoted);
    if (literal && TMaybeType<TBoolType>(other)) {
        CheckLiteralText(quoted->Location, ParseBoolLiteral(types, quoted->Location, literal->Value));
        return;
    }
    if (literal && (IsDateType(other) || (integer && integer.Cast()->BitWidth() == 32))) {
        if (!HoldsUntypedNull(context, quotedLeft ? re : le)) {
            CheckLiteralText(quoted->Location, ParseDateLiteral(types, quoted->Location, literal->Value));
        }
        return;
    }
    ThrowNoOperator(op, le, vl, vr);
}

// PostgreSQL has only date + integer, integer + date, date - integer (a date) and
// date - date (an integer number of days) for a date operand; the width of a min/max
// DATE (an i64) carries over to the result. Deliberate deviation: any integer width is a
// day count, because qdb types integer literals and integer arithmetic as BIGINT.
TTypePtr DateBinaryValueType(NQumir::NAst::TTypeFactory& types, TOperator op, const TExprPtr& le, const TExprPtr& re,
    TTypePtr vl, TTypePtr vr)
{
    // A literal that fits an INTEGER is one, not a BIGINT.
    const TTypePtr integer = types.MakeInteger(TIntegerType::I32);
    if (!IsDateType(vl) && IntLiteralFits(le, integer)) {
        vl = integer;
    }
    if (!IsDateType(vr) && IntLiteralFits(re, integer)) {
        vr = integer;
    }
    auto leftMaybe = MaybeIntegerType(vl);
    auto rightMaybe = MaybeIntegerType(vr);
    if (leftMaybe && rightMaybe) {
        const auto left = leftMaybe.Cast();
        const auto right = rightMaybe.Cast();
        const bool leftDate = IsDateType(vl);
        const bool rightDate = IsDateType(vr);
        const auto wider = left->BitWidth() > right->BitWidth() ? left->Width : right->Width;
        if (leftDate && rightDate && op == "-") {
            return types.MakeInteger(wider);
        }
        if (leftDate != rightDate && (op == "+" || (op == "-" && leftDate))) {
            return MakeDateType(types, wider);
        }
    }
    ThrowNoOperator(op, le, vl, vr);
}

// TIMESTAMP +- INTERVAL is a TIMESTAMP; TIMESTAMP - TIMESTAMP, INTERVAL +- INTERVAL and
// INTERVAL * integer an INTERVAL. A day count takes only a constant INTERVAL of whole days,
// which CoerceStringLiterals checks and turns into its days.
TTypePtr MicrosBinaryValueType(NQumir::NAst::TTypeFactory& types, TOperator op, const TExprPtr& le, const TExprPtr& re,
    const TTypePtr& vl, const TTypePtr& vr)
{
    const bool plus = op == "+";
    const bool minus = op == "-";
    if (IsTimestampType(vl) && IsIntervalType(vr) && (plus || minus)) {
        return vl;
    }
    if (IsIntervalType(vl) && IsTimestampType(vr) && plus) {
        return vr;
    }
    if ((IsTimestampType(vl) && IsTimestampType(vr) && minus) || (IsIntervalType(vl) && IsIntervalType(vr) && (plus || minus))) {
        return MakeIntervalType(types);
    }
    if (op == "*" && ((IsIntervalType(vl) && IsBigintRange(vr)) || (IsBigintRange(vl) && IsIntervalType(vr)))) {
        return MakeIntervalType(types);
    }
    const bool dateLeft = IsDayCountType(vl) && IsIntervalType(vr) && (plus || minus);
    if (dateLeft || (IsIntervalType(vl) && IsDayCountType(vr) && plus)) {
        return dateLeft ? vl : vr;
    }
    ThrowNoOperator(op, le, vl, vr);
}

// TIMESTAMP and INTERVAL arithmetic of plain operands `a` and `b`: a checked qumirdb.oz call,
// as an overflow raises instead of wrapping in i64; nullptr for any other operation.
TExprPtr MicrosArithmetic(NQumir::NAst::TTypeFactory& types, TOperator op, const TTypePtr& vl, const TTypePtr& vr,
    TExprPtr a, TExprPtr b, TLocation loc)
{
    if (!IsMicros(vl) && !IsMicros(vr)) {
        return nullptr;
    }
    if (op != "*" && (IsDayCountType(vl) || IsDayCountType(vr))) {
        throw std::logic_error("a day count +- INTERVAL is turned into days by CoerceStringLiterals");
    }
    // The result is a TIMESTAMP (overflow kind 0) when exactly one operand is one.
    const int64_t kind = IsTimestampType(vl) != IsTimestampType(vr) ? 0 : 1;
    const char* name = op == "+" ? "qdb_temporal_add" : op == "-" ? "qdb_temporal_sub" : "qdb_temporal_mul";
    const auto wide = [&types, loc](TExprPtr operand, const TTypePtr& type) -> TExprPtr {
        return IsMicros(type) ? operand : NQumir::MakeIntrusive<TCastExpr>(loc, std::move(operand), types.MakeInteger());
    };
    auto literal = NQumir::MakeIntrusive<TNumberExpr>(loc, kind, types);
    return NQumir::MakeIntrusive<TCallExpr>(loc, NQumir::MakeIntrusive<TIdentExpr>(loc, name),
        std::vector<TExprPtr>{wide(std::move(a), vl), wide(std::move(b), vr), std::move(literal)});
}

// `-a` of an INTERVAL `a`: 0 - a, checked, as -INT64_MIN does not exist; nullptr for any other.
TExprPtr NegatedInterval(NQumir::NAst::TTypeFactory& types, TOperator op, const TTypePtr& type, TExprPtr a,
    TLocation loc)
{
    if (op != "-" || !IsIntervalType(type)) {
        return nullptr;
    }
    auto zero = NQumir::MakeIntrusive<TNumberExpr>(loc, int64_t{0}, types);
    return MicrosArithmetic(types, op, types.MakeInteger(), type, std::move(zero), std::move(a), loc);
}

// The type in which a kernel computes two numbers. An integer literal adopts the other
// operand's integer type when its value fits it (qumir's RetypeIntegerLiteralOperands), and
// REAL beside another number is computed in DOUBLE PRECISION.
TTypePtr CommonNumberType(NQumir::NAst::TTypeFactory& types, const TExprPtr& le, const TExprPtr& re, const TTypePtr& vl,
    const TTypePtr& vr)
{
    if (IsInt(vl) && IsInt(vr)) {
        if (IntLiteralFits(re, vl)) {
            return vl;
        }
        if (IntLiteralFits(le, vr)) {
            return vr;
        }
    }
    return MixesReal(vl, vr) ? types.MakeFloat() : CommonNumeric(vl, vr);
}

// The plain (non-null-propagated) result value type of a binary op, matching qumir's
// AnnotateBinary: `/` -> a float (the common one, else DOUBLE), `+ - * %`/bitwise ->
// CommonNumberType, comparisons/logical -> bool.
TTypePtr BinaryValueType(NQumir::NAst::TTypeFactory& types, TOperator op, const TExprPtr& le, const TExprPtr& re,
    const TTypePtr& lt, const TTypePtr& rt)
{
    if (IsComparison(op) || IsLogical(op)) {
        return types.Make<TBoolType>();
    }
    TTypePtr vl = UnwrapNamedValueType(ValueType(lt));
    TTypePtr vr = UnwrapNamedValueType(ValueType(rt));
    if (IsMicros(vl) || IsMicros(vr)) {
        return MicrosBinaryValueType(types, op, le, re, vl, vr);
    }
    if (vl && vr && (OperandClass(vl) != OperandClass(vr) || OperandClass(vl) == EOperandClass::Boolean)) {
        ThrowNoOperator(op, le, vl, vr);
    }
    if (IsDateType(vl) || IsDateType(vr)) {
        return DateBinaryValueType(types, op, le, re, vl, vr);
    }
    if (auto decimal = DecimalBinaryValueType(types, op, le, re, ValueType(lt), ValueType(rt))) {
        return decimal;
    }
    if (op == "+" && (TMaybeType<TStringType>(vl) || TMaybeType<TStringType>(vr))) {
        return types.Make<TStringType>(); // string concatenation
    }
    const TTypePtr common = CommonNumberType(types, le, re, vl, vr);
    return op != "/" || IsFloat(common) ? common : types.MakeFloat();
}

// BinaryValueType of an operation with a bare-NULL operand (null type). A null-strict
// operator turns it into NULL whatever the NULL stands for, so the operand only has to give
// the operation a result type. It takes the other operand's type, except next to a decimal
// in `*`: a decimal there would double the precision and scale, so such a NULL is an
// integer, as SQL types a bare NULL.
TTypePtr BinaryValueTypeWithNull(NQumir::NAst::TTypeFactory& types, TOperator op, const TExprPtr& le, const TExprPtr& re,
    const TTypePtr& lt, const TTypePtr& rt)
{
    TTypePtr nullType = lt ? lt : rt;
    // Beside a DATE or TIMESTAMP the NULL is what may be added to it or subtracted from it.
    const bool added = op == "+" || (op == "-" && !rt);
    if (op == "*" && nullType && DecimalSpecOfValueType(ValueType(nullType))) {
        nullType = types.MakeInteger(TIntegerType::I32);
    } else if ((added && IsDateType(nullType)) || (op == "*" && IsIntervalType(nullType))) {
        nullType = types.MakeInteger(TIntegerType::I32);
    } else if (added && IsTimestampType(nullType)) {
        nullType = MakeIntervalType(types);
    }
    return BinaryValueType(types, op, le, re, lt ? lt : nullType, rt ? rt : nullType);
}

// SQL `%` on exact numbers and decimal `/` have no value for a zero divisor, and unlike
// DOUBLE (NaN, infinity) their result types cannot stand for one. They yield NULL, as in
// DuckDB. PostgreSQL raises "division by zero"; qdb has no runtime error channel yet.
bool IsNullOnZeroDivisor(TOperator op, const TTypePtr& value) {
    return op == "%" ? IsExactNumber(value) : op == "/" && IsDecimalType(value);
}

// Anything but a non-zero numeric literal can be a zero divisor.
bool MayBeZero(const TExprPtr& divisor) {
    auto n = TMaybeNode<TNumberExpr>(divisor);
    if (!n) {
        return true;
    }
    return n.Cast()->IsFloat()
        ? n.Cast()->FloatValue == 0.0
        : n.Cast()->IntValue == 0;
}

} // namespace

TExprTypes::TExprTypes(
    NQumir::NAst::TTypeFactory& types,
    const TStructType& schema,
    const TAnnotationContext& annotation)
    : Types_(types)
    , Schema_(schema)
    , Annotation_(annotation)
{}

TTypePtr TExprTypes::Of(const TExprPtr& expr) {
    // A NULL is not in the table: the enclosing node supplies its type.
    if (IsNullLiteral(expr)) {
        return nullptr;
    }
    if (auto found = Table_.find(expr.Get()); found != Table_.end()) {
        return found->second;
    }
    const TTypePtr type = Infer(expr);
    Table_.emplace(expr.Get(), type);
    return type;
}

TTypePtr TExprTypes::Infer(const TExprPtr& expr) {
    if (auto ident = TMaybeNode<TIdentExpr>(expr)) {
        // Null for an unknown column, which is tolerated when nested (NULL propagates).
        return SqlValueType(Types_, FieldType(&Schema_, ident.Cast()->Name));
    }
    if (TMaybeNode<TStringLiteralExpr>(expr)) {
        return Types_.Make<TStringType>();
    }
    if (TMaybeNode<TNumberExpr>(expr)) {
        return expr->Type;
    }
    if (auto unary = TMaybeNode<TUnaryExpr>(expr)) {
        return InferUnary(*unary.Cast());
    }
    if (auto binary = TMaybeNode<TBinaryExpr>(expr)) {
        return InferBinary(*binary.Cast());
    }
    if (auto cast = TMaybeNode<TCastExpr>(expr)) {
        return InferCast(*cast.Cast());
    }
    if (TMaybeNode<TCallExpr>(expr)) {
        return InferCall(expr);
    }
    if (auto branch = TMaybeNode<TIfExpr>(expr)) {
        return InferIf(*branch.Cast());
    }
    return nullptr;
}

TTypePtr TExprTypes::InferUnary(const TUnaryExpr& node) {
    const TTypePtr operand = Of(node.Operand);
    const TTypePtr value = UnwrapNamedValueType(ValueType(operand));
    const bool intervalMinus = node.Operator == "-"_op && IsIntervalType(value);
    if ((IsTemporalType(value) && !intervalMinus)
        || (value && node.Operator != "!"_op && OperandClass(value) != EOperandClass::Other))
    {
        throw NQumir::TError(node.Location,
            "operator does not exist: " + node.Operator.ToString() + " " + SqlTypeName(operand));
    }
    const TTypePtr type = node.Operator == "!"_op ? Types_.Make<TBoolType>() : ValueType(operand);
    return WithNulls(Types_, type, MayBeNull(operand));
}

TTypePtr TExprTypes::InferBinary(const TBinaryExpr& node) {
    const TOperator op = node.Operator;
    const TTypePtr left = Of(node.Left());
    const TTypePtr right = Of(node.Right());
    if (IsComparison(op)) {
        CheckComparable(Types_, Annotation_, op, node.Left(), node.Right(), left, right);
    }
    const TTypePtr value = BinaryValueTypeWithNull(Types_, op, node.Left(), node.Right(), left, right);
    const bool zeroDivisor = IsNullOnZeroDivisor(op, value) && MayBeZero(node.Right());
    return WithNulls(Types_, value, MayBeNull(left) || MayBeNull(right) || zeroDivisor);
}

TTypePtr TExprTypes::InferCast(const TCastExpr& node) {
    const TTypePtr operand = Of(node.Operand);
    if (const auto* literal = QuotedLiteral(node.Operand)) {
        auto target = TMaybeType<TNamedType>(node.Type);
        if (target && target.Cast()->Name == "DATE") {
            CheckLiteralText(node.Location, ParseDateLiteral(Types_, node.Location, literal->Value));
        } else if (IsTimestampType(node.Type)) {
            CheckLiteralText(node.Location, ParseTimestampLiteral(Types_, node.Location, literal->Value));
        }
    }
    // A cast to a Nullable (the UNION-branch coercion `cast(i32, Nullable[i32])`) stays one.
    return WithNulls(Types_, FromQumirType(Types_, node.Type), MayBeNull(operand));
}

TTypePtr TExprTypes::InferCall(const TExprPtr& expr) {
    const auto& node = *TMaybeNode<TCallExpr>(expr).Cast();
    const std::string& name = CalleeName(expr);
    const auto args = node.Args();
    std::vector<TTypePtr> argTypes;
    for (const auto& arg : args) {
        argTypes.push_back(Of(arg));
    }
    const bool nulls = std::ranges::any_of(argTypes, MayBeNull);
    if (name == "qdb_is_null" || name == "qdb_is_true") {
        return Types_.Make<TBoolType>(); // non-null bool regardless of args
    }
    if (name == "coalesce") {
        // One argument that is never NULL makes the whole COALESCE such.
        return WithNulls(Types_, CommonType(args), std::ranges::all_of(argTypes, MayBeNull));
    }
    if (name == "qdb_in_list") {
        for (size_t i = 1; i < args.size(); ++i) {
            CheckComparable(Types_, Annotation_, "=="_op, args[0], args[i], argTypes[0], argTypes[i]);
        }
        return WithNulls(Types_, Types_.Make<TBoolType>(), nulls);
    }
    if (ArenaStringFunction(name)) {
        if (name != "strcat"
            && (args.size() != 1 || (argTypes[0] && !TMaybeType<TStringType>(ValueType(argTypes[0])))))
        {
            throw NQumir::TError(name + " expects one string argument");
        }
        return WithNulls(Types_, Types_.Make<TStringType>(), nulls);
    }
    const TTypePtr value = NumericPreservingUnaryCall(name, argTypes);
    return WithNulls(Types_, value ? value : CallReturnType(Types_, Annotation_, node, name, argTypes), nulls);
}

TTypePtr TExprTypes::InferIf(const TIfExpr& node) {
    // The condition does not shape the result type, but it is typed too: it may
    // call an unknown function.
    Of(node.Cond());
    return WithNulls(Types_, CommonType(std::span(node.Branches).subspan(1)),
        MayBeNull(Of(node.Then())) || MayBeNull(Of(node.Else())));
}

TTypePtr TExprTypes::CommonType(std::span<const TExprPtr> values) {
    if (MeetInReal(values)) {
        return Types_.MakeFloat(TFloatType::F32);
    }
    TTypePtr common = nullptr;
    TExprPtr first; // the expression of `common` while it is the type of one value
    for (const auto& value : values) {
        const TTypePtr type = ValueType(Of(value));
        if (!type) {
            continue; // a bare NULL
        }
        if (common) {
            common = CommonValueType(Types_, first, common, value, type);
            first = nullptr;
        } else {
            common = type;
            first = value;
        }
    }
    return common;
}

bool TExprTypes::MeetInReal(std::span<const TExprPtr> values) {
    return std::ranges::any_of(values, [this](const TExprPtr& value) { return IsReal(ValueType(Of(value))); })
        && std::ranges::all_of(values, [this](const TExprPtr& value) { return AbsorbedByReal(value); });
}

bool TExprTypes::AbsorbedByReal(const TExprPtr& expr) {
    const TTypePtr value = ValueType(Of(expr));
    if (!value || IsReal(value) || IsExactNumber(value)) {
        return true;
    }
    if (auto branch = TMaybeNode<TIfExpr>(expr)) {
        return AbsorbedByReal(branch.Cast()->Then()) && AbsorbedByReal(branch.Cast()->Else());
    }
    return IsNumericArithmetic(expr);
}

bool TExprTypes::IsNumericArithmetic(const TExprPtr& expr) {
    if (IsFloatLiteral(expr)) {
        return true;
    }
    if (auto unary = TMaybeNode<TUnaryExpr>(expr)) {
        return unary.Cast()->Operator == "-"_op && IsNumericArithmetic(unary.Cast()->Operand);
    }
    if (auto binary = TMaybeNode<TBinaryExpr>(expr)) {
        const TOperator op = binary.Cast()->Operator;
        return (op == "+"_op || op == "-"_op || op == "*"_op || op == "/"_op || op == "%"_op)
            && IsNumericArithmetic(binary.Cast()->Left()) && IsNumericArithmetic(binary.Cast()->Right());
    }
    return IsExactNumber(ValueType(Of(expr)));
}

TTypePtr TExprTypes::CommonNumber(const TExprPtr& left, const TExprPtr& right) {
    const TTypePtr l = UnwrapNamedValueType(ValueType(Of(left)));
    const TTypePtr r = UnwrapNamedValueType(ValueType(Of(right)));
    return (IsInt(l) || IsFloat(l)) && (IsInt(r) || IsFloat(r))
        ? CommonNumberType(Types_, left, right, l, r)
        : nullptr;
}

TTypePtr AnnotateExprType(
    NQumir::NAst::TTypeFactory& types,
    const TExprPtr& expr,
    const TStructType& inputType,
    const TAnnotationContext& annotation)
{
    if (!expr) {
        throw NQumir::TError("project type inference: null expression");
    }
    const TTypePtr type = TExprTypes(types, inputType, annotation).Of(expr);
    if (IsUntypedNull(expr, type)) {
        return MakeNullableType(types, UntypedNullValueType(types));
    }
    if (!type) {
        throw NQumir::TError("project type inference: could not infer type of '" +
            NQumir::NAst::NCore::PrintAst(expr) + "'");
    }
    return type;
}

bool IsUntypedNullValue(
    NQumir::NAst::TTypeFactory& types,
    const TExprPtr& expr,
    const TStructType& inputType,
    const TAnnotationContext& annotation)
{
    return expr && IsUntypedNull(expr, TExprTypes(types, inputType, annotation).Of(expr));
}

namespace {

// An IN list with this many constants is one lookup in a sorted table: LLVM compiles a
// comparison per item in time superlinear in their number, the lookup in constant time.
// Per row the lookup overtakes the comparisons no sooner, and for strings much later.
constexpr size_t InTableMinItems = 16;

using TNumericConstant = std::variant<int64_t, float, double>;

// A number literal in its own type, through a unary minus and the float casts of an item
// that meets a REAL.
std::optional<TNumericConstant> NumericConstant(const TExprPtr& e) {
    if (auto num = TMaybeNode<TNumberExpr>(e)) {
        const TTypePtr type = UnwrapNamedValueType(num.Cast()->Type);
        if (IsReal(type)) {
            return static_cast<float>(num.Cast()->FloatValue);
        }
        if (IsFloat(type)) {
            return num.Cast()->FloatValue;
        }
        if (auto integer = MaybeIntegerType(type); integer && integer.Cast()->IsSigned()) {
            return num.Cast()->IntValue;
        }
        return std::nullopt;
    }
    if (auto un = TMaybeNode<TUnaryExpr>(e); un && un.Cast()->Operator == "-"_op) {
        auto operand = NumericConstant(un.Cast()->Operand);
        if (!operand || *operand == TNumericConstant{std::numeric_limits<int64_t>::min()}) {
            return std::nullopt;
        }
        return std::visit([](auto v) { return TNumericConstant{-v}; }, *operand);
    }
    if (auto cast = TMaybeNode<TCastExpr>(e)) {
        auto target = TMaybeType<TFloatType>(UnwrapNamedValueType(cast.Cast()->Type));
        auto operand = NumericConstant(cast.Cast()->Operand);
        if (!target || !operand) {
            return std::nullopt;
        }
        const bool single = target.Cast()->Width == TFloatType::F32;
        return std::visit([single](auto v) {
            return single ? TNumericConstant{static_cast<float>(v)}
                          : TNumericConstant{static_cast<double>(v)};
        }, *operand);
    }
    return std::nullopt;
}

// A string literal, also under the cast to StringView the parser writes.
const TStringLiteralExpr* StringConstant(NQumir::NAst::TTypeFactory& types, const TExprPtr& e) {
    if (auto cast = TMaybeNode<TCastExpr>(e)) {
        return TMaybeType<TStringType>(FromQumirType(types, cast.Cast()->Type))
            ? StringConstant(types, cast.Cast()->Operand)
            : nullptr;
    }
    auto literal = TMaybeNode<TStringLiteralExpr>(e);
    return literal ? literal.Cast() : nullptr;
}

// Digits at scale `from` as digits at scale `to`; nullopt if they need more fractional
// digits or more than i64, so that no DECIMAL(18) value at `to` equals them.
std::optional<int64_t> RescaleDigits(int64_t digits, int32_t from, int32_t to) {
    for (; from < to; ++from) {
        if (__builtin_mul_overflow(digits, 10, &digits)) {
            return std::nullopt;
        }
    }
    for (; from > to; --from) {
        if (digits % 10 != 0) {
            return std::nullopt;
        }
        digits /= 10;
    }
    return digits;
}

// The constant items of an IN list as the table of qdb_in_sorted_* (qumirdb.oz), written
// into the bytes of a string literal. An item is taken only where `==` with the lhs
// compares values: integers and dates, decimals at the lhs's scale, floats in the type
// `==` converts both sides to, strings by their bytes. NaN and anything else stay
// comparisons.
class TInTable {
public:
    TInTable(NQumir::NAst::TTypeFactory& types, const TTypePtr& lhsValue)
        : Types_(types)
    {
        const TTypePtr type = UnwrapNamedValueType(lhsValue);
        if (auto decimal = DecimalSpecOfValueType(lhsValue)) {
            if (DecimalStorageOf(*decimal) == EDecimalStorage::I64) {
                Kind_ = EKind::Decimal;
                Decimal_ = *decimal;
            }
        } else if (auto integer = MaybeIntegerType(type);
            integer && integer.Cast()->IsSigned() && integer.Cast()->BitWidth() <= 64)
        {
            Kind_ = EKind::Integer;
        } else if (IsFloat(type)) {
            Kind_ = EKind::Float;
            RealLhs_ = IsReal(type);
        } else if (TMaybeType<TStringType>(type)) {
            Kind_ = EKind::String;
        }
    }

    // Takes a constant item. One that no lhs value equals (a decimal with more nonzero
    // fractional digits than the lhs has) is taken without an entry.
    bool Take(const TExprPtr& item) {
        switch (Kind_) {
            case EKind::None:
                return false;
            case EKind::Integer: {
                auto constant = NumericConstant(item);
                if (!constant || !std::holds_alternative<int64_t>(*constant)) {
                    return false;
                }
                Integers_.push_back(std::get<int64_t>(*constant));
                break;
            }
            case EKind::Decimal: {
                // An integer literal is a decimal of scale 0, a fractional one of its digits.
                std::optional<TDecimalLiteral> literal;
                if (auto constant = NumericConstant(item);
                    constant && std::holds_alternative<int64_t>(*constant))
                {
                    literal = TDecimalLiteral{std::get<int64_t>(*constant), {.Scale = 0}};
                } else {
                    literal = DecimalLiteralOf(item);
                }
                if (!literal) {
                    return false;
                }
                auto digits = RescaleDigits(literal->Unscaled, literal->Spec.Scale, Decimal_.Scale);
                if (digits) {
                    Integers_.push_back(*digits);
                }
                break;
            }
            case EKind::Float: {
                auto constant = NumericConstant(item);
                if (!constant) {
                    return false;
                }
                // A REAL lhs meets an integer as REAL, any other pair meets as DOUBLE;
                // widening a REAL to DOUBLE keeps `==`.
                double value = std::visit([this](auto v) {
                    if constexpr (std::is_same_v<decltype(v), int64_t>) {
                        return RealLhs_ ? static_cast<double>(static_cast<float>(v))
                                        : static_cast<double>(v);
                    } else {
                        return static_cast<double>(v);
                    }
                }, *constant);
                if (std::isnan(value)) {
                    return false;
                }
                Floats_.push_back(value);
                break;
            }
            case EKind::String: {
                const TStringLiteralExpr* literal = StringConstant(Types_, item);
                if (!literal) {
                    return false;
                }
                Strings_.push_back(literal->Value);
                break;
            }
        }
        ++Taken_;
        return true;
    }

    size_t Taken() const {
        return Taken_;
    }

    // Whether `lhsValue` is in the table: a bool, the lhs is not NULL.
    TExprPtr Lookup(const TExprPtr& lhsValue, TLocation loc) {
        std::string table;
        auto append = [&table](uint64_t bits) {
            for (int shift = 0; shift < 64; shift += 8) {
                table.push_back(static_cast<char>(bits >> shift));
            }
        };
        const char* lookup = "qdb_in_sorted_i64";
        TExprPtr x;
        size_t count = 0;
        switch (Kind_) {
            case EKind::None:
                throw std::logic_error("TInTable::Lookup: no table for the lhs type");
            case EKind::Integer:
            case EKind::Decimal: {
                std::ranges::sort(Integers_);
                const auto [end, _] = std::ranges::unique(Integers_);
                Integers_.erase(end, Integers_.end());
                for (int64_t v : Integers_) {
                    append(static_cast<uint64_t>(v));
                }
                count = Integers_.size();
                // A DECIMAL is its digits at the scale of the table already.
                x = CloneExpr(lhsValue);
                if (Kind_ == EKind::Integer) {
                    x = NQumir::MakeIntrusive<TCastExpr>(loc, std::move(x), Types_.MakeInteger());
                }
                break;
            }
            case EKind::Float: {
                // Without NaN `<` is a strict weak order; -0.0 and 0.0 are one entry.
                std::ranges::sort(Floats_);
                const auto [end, _] = std::ranges::unique(Floats_);
                Floats_.erase(end, Floats_.end());
                for (double v : Floats_) {
                    append(std::bit_cast<uint64_t>(v));
                }
                count = Floats_.size();
                lookup = "qdb_in_sorted_f64";
                x = NQumir::MakeIntrusive<TCastExpr>(loc, CloneExpr(lhsValue),
                    Types_.MakeFloat());
                break;
            }
            case EKind::String: {
                // std::string orders bytes as unsigned, as qdb_filter_string_compare does.
                std::ranges::sort(Strings_);
                const auto [end, _] = std::ranges::unique(Strings_);
                Strings_.erase(end, Strings_.end());
                count = Strings_.size();
                uint64_t offset = (count + 1) * 8;
                append(offset);
                for (const auto& s : Strings_) {
                    offset += s.size();
                    append(offset);
                }
                for (const auto& s : Strings_) {
                    table += s;
                }
                lookup = "qdb_in_sorted_string";
                x = CloneExpr(lhsValue);
                break;
            }
        }
        auto bytes = NQumir::MakeIntrusive<TBitcastExpr>(loc,
            NQumir::MakeIntrusive<TStringLiteralExpr>(loc, std::move(table), Types_),
            Types_.MakePointer(Types_.MakeInteger(TIntegerType::U8)));
        return NQumir::MakeIntrusive<TCallExpr>(loc, Ident(lookup, loc), std::vector<TExprPtr>{
            std::move(x), std::move(bytes),
            NQumir::MakeIntrusive<TNumberExpr>(loc, static_cast<int64_t>(count), Types_),
        });
    }

private:
    enum class EKind {
        None,
        Integer,
        Decimal,
        Float,
        String,
    };

    NQumir::NAst::TTypeFactory& Types_;
    EKind Kind_ = EKind::None;
    TDecimalSpec Decimal_;
    bool RealLhs_ = false;
    std::vector<int64_t> Integers_;
    std::vector<double> Floats_;
    std::vector<std::string> Strings_;
    size_t Taken_ = 0;
};

size_t TreeDepth(const TExprPtr& e)
{
    size_t depth = 0;
    for (const auto& child : e->Children()) {
        if (child) {
            depth = std::max(depth, TreeDepth(child));
        }
    }
    return depth + 1;
}

struct TLikeFastPath {
    const char* Func;
    std::string Literal;
};

std::optional<TLikeFastPath> ClassifyLikePattern(const std::string& pattern) {
    if (pattern.find('_') != std::string::npos) {
        return std::nullopt;
    }
    if (pattern.find('%') == std::string::npos) {
        return TLikeFastPath{"qdb_like_equals", pattern};
    }
    size_t begin = 0;
    while (begin < pattern.size() && pattern[begin] == '%') {
        ++begin;
    }
    size_t end = pattern.size();
    while (end > begin && pattern[end - 1] == '%') {
        --end;
    }
    std::string middle = pattern.substr(begin, end - begin);
    if (middle.find('%') != std::string::npos) {
        return std::nullopt;
    }
    const bool leading = begin > 0;
    const bool trailing = end < pattern.size();
    if (leading && trailing) {
        return TLikeFastPath{"qdb_like_contains", std::move(middle)};
    }
    return TLikeFastPath{trailing ? "qdb_like_prefix" : "qdb_like_suffix",
        std::move(middle)};
}

TExprPtr Int64(NQumir::NAst::TTypeFactory& types, TLocation loc, int64_t value) {
    auto n = NQumir::MakeIntrusive<TNumberExpr>(loc, value, types);
    n->Type = types.MakeInteger();
    return n;
}

TExprPtr Call(const std::string& name, std::vector<TExprPtr> args, TLocation loc) {
    return NQumir::MakeIntrusive<TCallExpr>(loc, Ident(name, loc), std::move(args));
}

TExprPtr CastToI64(NQumir::NAst::TTypeFactory& types, TExprPtr expr, TLocation loc) {
    return NQumir::MakeIntrusive<TCastExpr>(loc, std::move(expr),
        types.MakeInteger());
}

bool IsDecimal64(const TDecimalSpec& spec) {
    return DecimalStorageOf(spec) == EDecimalStorage::I64;
}

bool IsDictStringColumn(const TExprPtr& e, const TStructType& inputType) {
    auto id = TMaybeNode<TIdentExpr>(e);
    return id && IsDictStringType(FieldType(&inputType, id.Cast()->Name));
}

// What an operand of a dictionary-entry predicate depends on.
enum class EEntryTerm {
    Invalid,
    Constant,
    Entry,
};

// Classifies `e` as a part of a predicate over the entries of one DictString column
// (#790): only total, NULL-strict operations, so that the predicate of a NULL row is
// NULL and no entry that no row selects raises an error. `column` names the column.
EEntryTerm EntryTerm(const TExprPtr& e, const TStructType& inputType, std::string& column) {
    auto join = [](EEntryTerm a, EEntryTerm b) {
        if (a == EEntryTerm::Invalid || b == EEntryTerm::Invalid) {
            return EEntryTerm::Invalid;
        }
        return a == EEntryTerm::Entry || b == EEntryTerm::Entry ? EEntryTerm::Entry : EEntryTerm::Constant;
    };
    if (auto id = TMaybeNode<TIdentExpr>(e)) {
        if (!IsDictStringColumn(e, inputType) || (!column.empty() && column != id.Cast()->Name)) {
            return EEntryTerm::Invalid;
        }
        column = id.Cast()->Name;
        return EEntryTerm::Entry;
    }
    if (TMaybeNode<TStringLiteralExpr>(e)) {
        return EEntryTerm::Constant;
    }
    if (auto cast = TMaybeNode<TCastExpr>(e)) {
        // The parser's view of a string literal; a cast of the column may fail.
        return TMaybeNode<TStringLiteralExpr>(cast.Cast()->Operand) ? EEntryTerm::Constant : EEntryTerm::Invalid;
    }
    if (auto bin = TMaybeNode<TBinaryExpr>(e)) {
        auto node = bin.Cast();
        const auto left = EntryTerm(node->Left(), inputType, column);
        const auto right = EntryTerm(node->Right(), inputType, column);
        if (IsComparison(node->Operator)) {
            return join(left, right);
        }
        // `c = 'a' OR TRUE` is not NULL for a NULL row: every operand reads the entry.
        if (IsLogical(node->Operator) && left == EEntryTerm::Entry && right == EEntryTerm::Entry) {
            return EEntryTerm::Entry;
        }
        return EEntryTerm::Invalid;
    }
    if (auto un = TMaybeNode<TUnaryExpr>(e)) {
        const auto operand = EntryTerm(un.Cast()->Operand, inputType, column);
        return un.Cast()->Operator == "!" && operand == EEntryTerm::Entry ? operand : EEntryTerm::Invalid;
    }
    const auto& name = CalleeName(e);
    if (name != "qdb_string_view_sql_like" && name != "qdb_in_list" && !ArenaStringFunction(name)) {
        return EEntryTerm::Invalid;
    }
    const auto args = TMaybeNode<TCallExpr>(e).Cast()->Args();
    auto result = args.empty() ? EEntryTerm::Invalid : EEntryTerm::Constant;
    for (size_t i = 0; i < args.size(); ++i) {
        const auto term = EntryTerm(args[i], inputType, column);
        // A LIKE pattern and the items of an IN list are constants.
        if (i > 0 && !ArenaStringFunction(name) && term != EEntryTerm::Constant) {
            return EEntryTerm::Invalid;
        }
        result = join(result, term);
    }
    return result;
}

// The column of a boolean predicate over the entries of one DictString column, or none.
std::optional<std::string> EntryPredicateColumn(const TExprPtr& e, const TStructType& inputType) {
    const auto& name = CalleeName(e);
    bool boolean = name == "qdb_string_view_sql_like" || name == "qdb_in_list";
    if (auto bin = TMaybeNode<TBinaryExpr>(e)) {
        boolean = IsComparison(bin.Cast()->Operator) || IsLogical(bin.Cast()->Operator);
    } else if (auto un = TMaybeNode<TUnaryExpr>(e)) {
        boolean = un.Cast()->Operator == "!";
    }
    std::string column;
    if (!boolean || EntryTerm(e, inputType, column) != EEntryTerm::Entry) {
        return std::nullopt;
    }
    return column;
}

void RenameIdent(TExprPtr& e, const std::string& from, const std::string& to) {
    if (auto id = TMaybeNode<TIdentExpr>(e)) {
        if (id.Cast()->Name == from) {
            e = Ident(to, e->Location);
        }
        return;
    }
    if (auto call = TMaybeNode<TCallExpr>(e)) {
        for (auto& arg : call.Cast()->Args()) {
            RenameIdent(arg, from, to);
        }
        return;
    }
    for (auto& child : e->MutableChildren()) {
        if (child) {
            RenameIdent(child, from, to);
        }
    }
}

// `node` with `operands` as its last children: the node itself when it has them already, so
// that an expression with nothing to rewrite stays the plan's own.
TExprPtr WithOperands(const TExprPtr& node, const std::vector<TExprPtr>& operands) {
    if (std::ranges::equal(node->Children().last(operands.size()), operands)) {
        return node;
    }
    auto copy = ShallowCloneNode(node);
    std::ranges::copy(operands, copy->MutableChildren().last(operands.size()).begin());
    return copy;
}

// Rewrites the expressions of one kernel from the SQL type level into the one Qumir infers: a
// Nullable operand is guarded by its `.Valid`, a DECIMAL is its storage integer and its scale an
// argument of the calls, REAL beside another number is cast, a DATE is an integer. The SQL types
// are read from TExprTypes, never inferred from the rewritten tree. The plan's nodes are not
// changed: one without anything to rewrite is returned itself.
//
// A node the expressions share, like the operand of BETWEEN, a simple CASE or NULLIF, is
// rewritten once into a local that the construct declares before the rest of it: the kernel
// evaluates it once and first, as PostgreSQL.
class TKernelExpander {
public:
    using TExpanded = std::pair<TExprPtr, TTypePtr>;

    TKernelExpander(NQumir::NAst::TTypeFactory& types,
        const TStructType& schema,
        const TAnnotationContext& annotation,
        std::vector<TDictTable>* tables)
        : Types_(types)
        , Schema_(schema)
        , Annotation_(annotation)
        , ExprTypes_(types, schema, Annotation_)
        , Tables_(tables)
        , HasDictStrings_(std::ranges::any_of(schema.Fields, [](const auto& field) {
            return IsDictStringType(field.second);
        }))
    {
        // The plan is typed: its literals are checked, and no column is known as a NULL here.
        Annotation_.IsNullColumn = [](const std::string&) {
            return true;
        };
    }

    std::vector<TExpanded> Expand(const std::vector<TExprPtr>& exprs) {
        for (const auto& expr : exprs) {
            Visit(expr);
        }
        std::vector<TExpanded> expanded;
        for (const auto& expr : exprs) {
            Counter_ = 0;
            auto value = Rewrite(expr);
            expanded.emplace_back(std::move(value.Expr), value.Type);
        }
        if (Locals_.empty()) {
            return expanded;
        }
        // The conjuncts of a filter become one chain `c0 && c1 && ...` and come apart after the
        // declarations: a local that several of them use wraps those conjuncts only (Declare).
        auto [expr, type] = expanded.front();
        if (expanded.size() > 1) {
            std::vector<TExprPtr> conjuncts;
            for (auto& conjunct : expanded) {
                conjuncts.push_back(IsTrue(std::move(conjunct)));
            }
            expr = Combine(conjuncts, "&&"_op);
            type = Types_.Make<TBoolType>();
        }
        // Outer locals first: the value of one holds the uses of the locals inside it. Rewrite
        // numbers siblings in tree order, so of two interleaved locals the earlier wraps the later
        // and each value runs at its first use. An untyped NULL stays bare, the caller replaces it.
        for (size_t i = Locals_.size(); i-- > 0;) {
            if (size_t uses = Uses(expr, Locals_[i].Name); uses && !IsUntypedNull(expr, type)) {
                Declare(expr, Locals_[i], uses);
            }
        }
        if (exprs.size() == 1) {
            return {{expr, type}};
        }
        std::vector<TExprPtr> conjuncts;
        FlattenConjuncts(expr, conjuncts);
        std::vector<TExpanded> result;
        for (auto& conjunct : conjuncts) {
            result.emplace_back(std::move(conjunct), type);
        }
        return result;
    }

private:
    // A rewritten expression and its planner type, null for an untyped NULL.
    struct TValue {
        TExprPtr Expr;
        TTypePtr Type;
    };

    // Whether an expression node reads the row, a DictString column of it, and whether the
    // expressions share the node; then the name of its local.
    struct TNode {
        bool Row = false;
        bool Dict = false;
        bool Shared = false;
        std::string Local;
    };

    struct TLocal {
        std::string Name;
        TValue Value;
    };

    using TApply = std::function<TExprPtr(const std::vector<TValue>&)>;

    const TNode& Visit(const TExprPtr& expr) {
        const auto [found, inserted] = Nodes_.try_emplace(expr.Get());
        TNode& node = found->second;
        node.Shared = !inserted;
        if (node.Shared) {
            return node;
        }
        if (auto ident = TMaybeNode<TIdentExpr>(expr)) {
            node.Row = FieldType(&Schema_, ident.Cast()->Name) != nullptr;
            node.Dict = IsDictStringColumn(expr, Schema_);
        }
        for (const auto& child : expr->Children()) {
            if (child) {
                const TNode& read = Visit(child);
                node.Row = node.Row || read.Row;
                node.Dict = node.Dict || read.Dict;
            }
        }
        return node;
    }

    // Inner nodes first: a shared node inside another is a local of its own. A node over a
    // DictString column is rewritten per use: its predicate runs per dictionary entry.
    TValue Rewrite(const TExprPtr& expr) {
        TNode& node = Nodes_.at(expr.Get());
        if (!node.Shared) {
            return RewriteNode(expr);
        }
        const TTypePtr type = ExprTypes_.Of(expr);
        if (!type || !node.Row || node.Dict || TMaybeNode<TIdentExpr>(expr)) {
            auto value = RewriteNode(expr);
            return {CloneExpr(value.Expr), value.Type};
        }
        if (node.Local.empty()) {
            const uint64_t counter = std::exchange(Counter_, 0);
            auto value = RewriteNode(expr);
            Counter_ = counter;
            node.Local = InternalName("shared" + std::to_string(Locals_.size()));
            Locals_.push_back({node.Local, std::move(value)});
        }
        return {Ident(node.Local, expr->Location), type};
    }

    TValue RewriteNode(const TExprPtr& expr) {
        if (IsNullLiteral(expr)) {
            return {expr, nullptr};
        }
        if (HasDictStrings_) {
            if (auto value = RewriteDictString(expr)) {
                return *value;
            }
        }
        if (auto unary = TMaybeNode<TUnaryExpr>(expr)) {
            return RewriteUnary(expr, *unary.Cast());
        }
        if (auto binary = TMaybeNode<TBinaryExpr>(expr)) {
            return RewriteBinary(expr, *binary.Cast());
        }
        if (auto cast = TMaybeNode<TCastExpr>(expr)) {
            return RewriteCast(expr, *cast.Cast());
        }
        if (auto call = TMaybeNode<TCallExpr>(expr)) {
            return RewriteCall(expr, *call.Cast());
        }
        if (auto branch = TMaybeNode<TIfExpr>(expr)) {
            return RewriteIf(expr, *branch.Cast());
        }
        return {TMaybeNode<TNumberExpr>(expr) ? Stored(expr) : expr, ExprTypes_.Of(expr)};
    }

    // A literal or a cast with its type as kernels store it.
    TExprPtr Stored(const TExprPtr& expr) {
        const TTypePtr type = ToQumirType(Types_, expr->Type);
        if (type == expr->Type) {
            return expr;
        }
        auto copy = ShallowCloneNode(expr);
        copy->Type = type;
        return copy;
    }

    // Binds `value` to a temporary declared in `stmts` and returns a reference to it: an operand
    // is read several times, and a copy of it per read would grow the tree as 2^depth.
    TExprPtr Bind(const TExprPtr& value, std::vector<TExprPtr>& stmts, TLocation loc) {
        const std::string name = InternalName("nx" + std::to_string(Counter_++));
        auto var = NQumir::MakeIntrusive<TVarStmt>(loc, name, nullptr);
        var->Init() = value;
        stmts.push_back(var);
        return Ident(name, loc);
    }

    // What the bound operand `ref` of `type` holds when it is valid.
    static TValue Held(const TExprPtr& ref, const TTypePtr& type, TLocation loc) {
        return {IsNullableType(type) ? FieldOf(ref, "Value", loc) : ref, ValueType(type)};
    }

    TValue Null(const TTypePtr& value, TLocation loc) {
        auto [expr, type] = TypedNull(Types_, value, loc);
        return {expr, type};
    }

    // `apply` to the plain values of `operands`, a value of `type`. With operands that may be
    // NULL it is guarded: `if (all of them are valid) cast(apply, Nullable) else NULL`.
    TValue Strict(std::vector<TValue> operands, const TTypePtr& type, TLocation loc, const TApply& apply) {
        std::vector<TExprPtr> stmts;
        TExprPtr guard;
        for (auto& operand : operands) {
            if (MayBeNull(operand.Type)) {
                const auto ref = Bind(operand.Expr, stmts, loc);
                auto valid = FieldOf(ref, "Valid", loc);
                guard = guard ? Bin("&&", guard, valid, loc) : valid;
                operand = {FieldOf(ref, "Value", loc), ValueType(operand.Type)};
            }
        }
        const auto value = apply(operands);
        if (!guard) {
            return {value, type};
        }
        const auto null = Null(type, loc);
        stmts.push_back(NQumir::MakeIntrusive<TIfExpr>(loc, guard,
            NQumir::MakeIntrusive<TCastExpr>(loc, value, null.Expr->Type), null.Expr));
        return {NQumir::MakeIntrusive<TBlockExpr>(loc, std::move(stmts)), null.Type};
    }

    // A plain value converted to `type`: by a row of the cast table, else by a Qumir `cast`.
    TExprPtr Convert(const TValue& value, const TTypePtr& type, TLocation loc) {
        auto converted = ApplyCastRule(Types_, value.Type, type, value.Expr, loc);
        return converted
            ? converted
            : NQumir::MakeIntrusive<TCastExpr>(loc, value.Expr, ToQumirType(Types_, type));
    }

    TValue CastTo(const TValue& value, const TTypePtr& type, TLocation loc) {
        return Strict({value}, type, loc, [&](const std::vector<TValue>& operands) {
            return Convert(operands[0], type, loc);
        });
    }

    // The value as the Nullable `type`, the type of all branches of an `if`.
    TExprPtr AsNullable(const TValue& value, const TTypePtr& type, TLocation loc) {
        const TTypePtr base = UnwrapNullableType(type);
        if (value.Type && IsNullableType(value.Type)) {
            return value.Type == type ? value.Expr : CastTo(value, base, loc).Expr;
        }
        const auto plain = !value.Type || value.Type == base ? value.Expr : Convert(value, base, loc);
        return NQumir::MakeIntrusive<TCastExpr>(loc, plain, ToQumirType(Types_, type));
    }

    // A value that meets others in the type `common` (CASE, COALESCE, the constants of an IN
    // list): a REAL one is computed as REAL.
    TValue RewriteAbsorbed(const TExprPtr& expr, const TTypePtr& common) {
        const auto value = Rewrite(expr);
        return IsReal(ValueType(common)) && value.Type && !IsReal(ValueType(value.Type))
            ? CastTo(value, ValueType(common), expr->Location)
            : value;
    }

    TValue RewriteUnary(const TExprPtr& expr, const TUnaryExpr& node) {
        const TLocation loc = node.Location;
        const TOperator op = node.Operator;
        const auto operand = Rewrite(node.Operand);
        const TTypePtr type = ExprTypes_.Of(expr);
        if (!type) {
            return {MakeNull(loc), nullptr};
        }
        if (!operand.Type) {
            return Null(ValueType(type), loc); // NOT NULL is NULL[bool]
        }
        return Strict({operand}, ValueType(type), loc, [&](const std::vector<TValue>& operands) {
            const auto& [value, valueType] = operands[0];
            if (auto negated = NegatedInterval(Types_, op, valueType, value, loc)) {
                return negated;
            }
            if (auto decimal = DecimalSpecOfValueType(valueType)) {
                if (op != "-"_op) {
                    ThrowDecimalUnsupported(op, "unary operator is not implemented");
                }
                if (!IsDecimal64(*decimal)) {
                    return Call("qdb_decimal_neg", {value}, loc);
                }
            }
            return WithOperands(expr, {value});
        });
    }

    TValue RewriteBinary(const TExprPtr& expr, const TBinaryExpr& node) {
        const TLocation loc = node.Location;
        const TOperator op = node.Operator;
        // Qumir would compute REAL beside another number as REAL.
        const bool mixed = !IsLogical(op)
            && MixesReal(ValueType(ExprTypes_.Of(node.Left())), ValueType(ExprTypes_.Of(node.Right())));
        const auto rewrite = [&](const TExprPtr& operand) {
            const auto value = Rewrite(operand);
            return mixed && IsReal(ValueType(value.Type))
                ? CastTo(value, Types_.MakeFloat(), operand->Location)
                : value;
        };
        const auto left = rewrite(node.Left());
        auto right = rewrite(node.Right());
        const TTypePtr type = ExprTypes_.Of(expr);
        if (IsLogical(op)) {
            return IsNullableType(type)
                ? ThreeValued(op, left, right, loc)
                : TValue{WithOperands(expr, {left.Expr, right.Expr}), type};
        }
        if (!type) {
            return {MakeNull(loc), nullptr}; // `NULL + NULL`
        }
        const TTypePtr value = ValueType(type);
        const bool zeroDivisor = IsNullOnZeroDivisor(op, value) && MayBeZero(node.Right());
        if (!left.Type || !right.Type || (zeroDivisor && TMaybeNode<TNumberExpr>(node.Right()))) {
            return Null(value, loc);
        }
        if (zeroDivisor) {
            right = NullIfZero(right, loc);
        }
        return Strict({left, right}, value, loc, [&](const std::vector<TValue>& operands) {
            return Operation(expr, operands[0], operands[1], value);
        });
    }

    // SQL 3VL of AND and OR: evaluates both operands; a valid dominating value (FALSE for AND,
    // TRUE for OR) wins over NULL.
    TValue ThreeValued(TOperator op, TValue left, TValue right, TLocation loc) {
        const bool conjunction = op == "&&"_op;
        std::vector<TExprPtr> stmts;
        for (auto* operand : {&left, &right}) {
            if (IsNullableType(operand->Type)) {
                operand->Expr = Bind(operand->Expr, stmts, loc);
            }
        }
        const auto null = Null(Types_.Make<TBoolType>(), loc);
        const auto constant = [&](bool value) {
            return NQumir::MakeIntrusive<TCastExpr>(loc, BoolLit(Types_, value, loc), null.Expr->Type);
        };
        const auto valid = [&](const TValue& operand) {
            return IsNullableType(operand.Type)
                ? FieldOf(operand.Expr, "Valid", loc)
                : BoolLit(Types_, operand.Type != nullptr, loc);
        };
        const auto dominates = [&](const TValue& operand) {
            auto value = operand.Type ? Held(operand.Expr, operand.Type, loc).Expr : BoolLit(Types_, false, loc);
            return Bin("&&", valid(operand), conjunction ? Not(value, loc) : value, loc);
        };
        const auto otherwise = NQumir::MakeIntrusive<TIfExpr>(
            loc, Bin("&&", valid(left), valid(right), loc), constant(conjunction), null.Expr);
        stmts.push_back(NQumir::MakeIntrusive<TIfExpr>(
            loc, Bin("||", dominates(left), dominates(right), loc), constant(!conjunction), otherwise));
        return {NQumir::MakeIntrusive<TBlockExpr>(loc, std::move(stmts)), null.Type};
    }

    // NULLIF(divisor, 0): a zero divisor becomes one more NULL operand of the division, so the
    // null-strict guard skips computing it.
    TValue NullIfZero(const TValue& divisor, TLocation loc) {
        std::vector<TExprPtr> stmts;
        const auto ref = Bind(divisor.Expr, stmts, loc);
        const auto value = Held(ref, divisor.Type, loc);
        const TValue zero{Int64(Types_, loc, 0), Types_.MakeInteger()};
        auto nonZero = Operation(Bin("!=", value.Expr, zero.Expr, loc), value, zero, Types_.Make<TBoolType>());
        if (IsNullableType(divisor.Type)) {
            nonZero = Bin("&&", FieldOf(ref, "Valid", loc), nonZero, loc);
        }
        const auto null = Null(value.Type, loc);
        const auto kept = AsNullable({CloneExpr(ref), divisor.Type}, null.Type, loc);
        stmts.push_back(NQumir::MakeIntrusive<TIfExpr>(loc, nonZero, kept, null.Expr));
        return {NQumir::MakeIntrusive<TBlockExpr>(loc, std::move(stmts)), null.Type};
    }

    // The binary operation `expr` on plain operands. A literal is recognized in `expr`.
    TExprPtr Operation(const TExprPtr& expr, const TValue& left, const TValue& right, const TTypePtr& type) {
        const auto& node = *TMaybeNode<TBinaryExpr>(expr).Cast();
        if (!IsComparison(node.Operator)) {
            if (auto call = MicrosArithmetic(
                Types_, node.Operator, left.Type, right.Type, left.Expr, right.Expr, node.Location))
            {
                return call;
            }
        }
        return IsDecimalType(left.Type) || IsDecimalType(right.Type)
            ? DecimalOperation(expr, left, right, type)
            : WithOperands(expr, {left.Expr, right.Expr});
    }

    // An operation with a DECIMAL operand.
    TExprPtr DecimalOperation(const TExprPtr& expr, TValue left, TValue right, const TTypePtr& type) {
        const auto& node = *TMaybeNode<TBinaryExpr>(expr).Cast();
        const TLocation loc = node.Location;
        const TOperator op = node.Operator;
        for (auto [side, written] : {std::pair{&left, &node.Left()}, std::pair{&right, &node.Right()}}) {
            if (auto literal = IsFloat(side->Type) ? DecimalLiteralOf(*written) : std::nullopt) {
                // At most 18 digits, so its storage is a plain i64.
                *side = {Int64(Types_, loc, literal->Unscaled), MakeDecimalType(Types_, literal->Spec)};
            }
        }
        const auto dl = DecimalSpecOfValueType(left.Type);
        const auto dr = DecimalSpecOfValueType(right.Type);
        const auto as = [&](const TValue& value, const TTypePtr& to) {
            return Convert(value, to, loc);
        };
        const auto asWide = [&](const TValue& value, const TDecimalSpec& spec) {
            const TDecimalSpec wide{.Precision = MaxDecimalPrecision, .Scale = spec.Scale};
            return Convert(value, MakeDecimalType(Types_, wide), loc);
        };
        const bool approximate = IsComparison(op)
            ? IsDecimalBesideFloat(dl, dr, left.Type, right.Type, node.Left(), node.Right())
            : IsFloat(type);
        if (approximate) {
            const TTypePtr f64 = Types_.MakeFloat();
            return WithOperands(expr, {dl ? as(left, f64) : left.Expr, dr ? as(right, f64) : right.Expr});
        }
        // Both operands of a comparison take the spec that holds either of them, those of
        // + - % the result's: an i64 result computes with the i64 operators.
        if (IsComparison(op) || op == "+"_op || op == "-"_op || op == "%"_op) {
            const TTypePtr common = IsComparison(op)
                ? MakeDecimalType(Types_, CommonDecimalSpec(
                    DecimalOperandSpec(node.Left(), left.Type), DecimalOperandSpec(node.Right(), right.Type)))
                : type;
            return WithOperands(expr, {as(left, common), as(right, common)});
        }
        const TDecimalSpec result = *DecimalSpecOfValueType(type);
        if (op == "*"_op) {
            // The unscaled product is at scale s1 + s2, the result's scale. An i64 result has at
            // most 18 digits, so its i64 operands multiply without overflow; a wider one is
            // computed in i128.
            const bool narrow = IsDecimal64(result);
            const auto factor = [&](const TValue& value, const std::optional<TDecimalSpec>& spec) {
                return !spec ? CastToI64(Types_, value.Expr, loc) : narrow ? value.Expr : asWide(value, *spec);
            };
            const auto l = factor(left, dl);
            const auto r = factor(right, dr);
            if (narrow) {
                return WithOperands(expr, {l, r});
            }
            return dl && dr ? Call("qdb_decimal_mul", {l, r}, loc)
                : dl ? Call("qdb_decimal_mul_i64", {l, r}, loc)
                : Call("qdb_decimal_mul_i64", {r, l}, loc);
        }
        // `/` by an integer keeps the scale of the dividend.
        if (!dr) {
            return Call(IsDecimal64(*dl) ? "qdb_decimal64_div_i64" : "qdb_decimal_div_i64",
                {left.Expr, CastToI64(Types_, right.Expr, loc)}, loc);
        }
        // The dividend is scaled up past both scales, which needs i128 whatever the operands
        // are; an i64 result is narrowed back.
        auto dividend = asWide(left, *dl);
        if (const int32_t delta = result.Scale + dr->Scale - dl->Scale; delta > 0) {
            dividend = Call("qdb_decimal_scale_up", {dividend, Int64(Types_, loc, delta)}, loc);
        }
        auto quotient = Call("qdb_decimal_div", {dividend, asWide(right, *dr)}, loc);
        return IsDecimal64(result) ? Call("qdb_decimal64_narrow", {quotient}, loc) : quotient;
    }

    TValue RewriteCast(const TExprPtr& expr, const TCastExpr& node) {
        const TLocation loc = node.Location;
        const auto operand = Rewrite(node.Operand);
        const TTypePtr type = ExprTypes_.Of(expr);
        const TTypePtr target = ValueType(type);
        if (!operand.Type) {
            return Null(target, loc); // CAST(NULL AS T) is the NULL of T
        }
        if (IsNullableType(operand.Type)) {
            return CastTo(operand, target, loc);
        }
        if (IsNullableType(type)) {
            return {AsNullable(operand, type, loc), type};
        }
        // Without a rule the cast stays as written: its target may be a type only qumirdb.oz
        // knows, like `DATE`.
        auto converted = ApplyCastRule(Types_, operand.Type, target, operand.Expr, loc);
        return {converted ? converted : Stored(WithOperands(expr, {operand.Expr})), type};
    }

    TValue RewriteIf(const TExprPtr& expr, const TIfExpr& node) {
        const TLocation loc = node.Location;
        const TTypePtr type = ExprTypes_.Of(expr);
        const auto cond = Rewrite(node.Cond()).Expr;
        const auto branch = [&](const TExprPtr& written) {
            return written ? RewriteAbsorbed(written, type) : TValue{MakeNull(loc), nullptr};
        };
        TValue branches[] = {branch(node.Then()), branch(node.Else())};
        for (auto& [value, valueType] : branches) {
            if (type && IsNullableType(type)) {
                value = AsNullable({value, valueType}, type, loc);
            } else if (type && (IsDecimalType(type) || IsDecimalType(valueType))) {
                // Qumir itself meets any other two branches.
                value = Convert({value, valueType}, type, loc);
            }
        }
        const auto& [thenValue, elseValue] = branches;
        const bool same = cond == node.Cond() && thenValue.Expr == node.Then() && elseValue.Expr == node.Else();
        return {same ? expr : NQumir::MakeIntrusive<TIfExpr>(loc, cond, thenValue.Expr, elseValue.Expr), type};
    }

    TValue RewriteCall(const TExprPtr& expr, const TCallExpr& node) {
        const TLocation loc = node.Location;
        const std::string& name = CalleeName(expr);
        if (name == "coalesce") {
            return RewriteCoalesce(expr, node);
        }
        if (name == "qdb_in_list") {
            return RewriteInList(node);
        }
        std::vector<TValue> args;
        for (const auto& arg : node.Args()) {
            args.push_back(Rewrite(arg));
        }
        const TTypePtr type = ExprTypes_.Of(expr);
        if (name == "qdb_is_null" || name == "qdb_is_true") {
            if (name == "qdb_is_true" && args.size() == 1 && !args[0].Type) {
                args[0] = Null(Types_.Make<TBoolType>(), args[0].Expr->Location);
            }
            return {WithOperands(expr, Exprs(args)), type};
        }
        return Strict(std::move(args), ValueType(type), loc, [&](const std::vector<TValue>& operands) {
            return PlainCall(expr, node, operands);
        });
    }

    static std::vector<TExprPtr> Exprs(const std::vector<TValue>& values) {
        std::vector<TExprPtr> exprs;
        for (const auto& value : values) {
            exprs.push_back(value.Expr);
        }
        return exprs;
    }

    TExprPtr PlainCall(const TExprPtr& expr, const TCallExpr& node, const std::vector<TValue>& operands) {
        const TLocation loc = node.Location;
        const std::string& name = CalleeName(expr);
        const char* arenaFunction = ArenaStringFunction(name);
        auto args = Exprs(operands);
        // To kernels a decimal stored in i64 is a plain i64: a function that is not written for
        // decimals would take the unscaled digits for the number.
        if (name != "abs" && std::ranges::any_of(operands, [](const TValue& operand) {
            auto decimal = DecimalSpecOfValueType(operand.Type);
            return decimal && IsDecimal64(*decimal);
        })) {
            throw NQumir::TError(loc,
                "function '" + (arenaFunction ? arenaFunction : name) + "' does not take DECIMAL arguments");
        }
        if (arenaFunction) {
            // __arena__ is a placeholder the codegen binds to the kernel's scratch arena.
            args.insert(args.begin(), KernelParamIdent(Types_, "__arena__", loc));
            return Call(arenaFunction, std::move(args), loc);
        }
        const auto* pattern = name == "qdb_string_view_sql_like" ? StringConstant(Types_, node.Args().back()) : nullptr;
        if (auto fast = pattern ? ClassifyLikePattern(pattern->Value) : std::nullopt) {
            const TExprPtr literal = NQumir::MakeIntrusive<TStringLiteralExpr>(loc, std::move(fast->Literal), Types_);
            args.back() = NQumir::MakeIntrusive<TCastExpr>(loc, literal, ToQumirType(Types_, literal->Type));
            return Call(fast->Func, std::move(args), loc);
        }
        return WithOperands(expr, args);
    }

    // COALESCE(a, b, ...) -> an `if`-chain: return the first arg with `.Valid`; once a
    // non-nullable arg is reached it is returned directly (result becomes non-nullable).
    // Bare-NULL args are dropped. Args are bound to temps (referenced for both `.Valid` and value).
    TValue RewriteCoalesce(const TExprPtr& expr, const TCallExpr& node) {
        const TLocation loc = node.Location;
        const TTypePtr type = ExprTypes_.Of(expr);
        std::vector<TValue> args;
        for (const auto& arg : node.Args()) {
            if (auto value = RewriteAbsorbed(arg, type); value.Type) {
                args.push_back(std::move(value));
            }
        }
        if (args.empty()) {
            return {MakeNull(loc), nullptr};
        }
        // Terminator = first non-nullable arg (guaranteed value), else the last arg.
        size_t last = 0;
        while (last + 1 < args.size() && IsNullableType(args[last].Type)) {
            ++last;
        }
        // One `if` per argument is nested, argument i sits i levels down; the parser
        // sees only the flat list. Every argument is shallower than the limit already.
        for (size_t i = 0; i <= last; ++i) {
            if (i + TreeDepth(args[i].Expr) > Annotation_.MaxNesting) {
                throw NQumir::TError(loc, NestingTooDeepMessage(Annotation_.MaxNesting));
            }
        }
        // The value contributed by a (temp-bound) arg when it is the chosen one.
        const auto pick = [&](const TExprPtr& ref, const TTypePtr& argType) {
            if (IsNullableType(type)) {
                return AsNullable({ref, argType}, type, loc);
            }
            const auto value = Held(ref, argType, loc);
            return value.Type == type ? value.Expr : Convert(value, type, loc);
        };
        std::vector<TExprPtr> stmts;
        auto result = pick(args[last].Expr, args[last].Type);
        for (size_t i = last; i-- > 0;) {
            const auto ref = Bind(args[i].Expr, stmts, loc);
            auto valid = FieldOf(ref, "Valid", loc);
            result = NQumir::MakeIntrusive<TIfExpr>(loc, valid, pick(ref, args[i].Type), result);
        }
        if (!stmts.empty()) {
            stmts.push_back(result);
            result = NQumir::MakeIntrusive<TBlockExpr>(loc, std::move(stmts));
        } else if (TMaybeNode<TNumberExpr>(result)) {
            // A bare literal would adopt the integer type of its neighbour in Qumir.
            result = NQumir::MakeIntrusive<TCastExpr>(loc, result, ToQumirType(Types_, type));
        }
        return {result, type};
    }

    // qdb_in_list(lhs, item...): hoist lhs validity once, compare its plain value to every item,
    // and only retain per-item 3VL when an item itself can be NULL.
    TValue RewriteInList(const TCallExpr& node) {
        const TLocation loc = node.Location;
        const TTypePtr boolean = Types_.Make<TBoolType>();
        const auto args = node.Args();
        if (args.size() < 2) {
            throw NQumir::TError("qdb_in_list expects an lhs and at least one item");
        }
        const auto lhs = Rewrite(args[0]);
        if (!lhs.Type) {
            return Null(boolean, loc);
        }
        std::vector<TExprPtr> stmts;
        const auto ref = Bind(lhs.Expr, stmts, loc);
        const auto value = Held(ref, lhs.Type, loc);

        // PostgreSQL compares a list of two or more constants in the common type of the list
        // and its left operand; every other item is a separate `=`.
        const auto isConstant = [&](const TExprPtr& item) {
            return !Nodes_.at(item.Get()).Row;
        };
        std::vector<TExprPtr> constants{args[0]};
        std::ranges::copy_if(args.subspan(1), std::back_inserter(constants), isConstant);
        const bool real = IsReal(value.Type) && constants.size() > 2 && ExprTypes_.MeetInReal(constants);

        struct TItem {
            TExprPtr Written;
            TValue Value;
        };
        std::vector<TItem> items;
        for (const auto& arg : args.subspan(1)) {
            auto item = RewriteAbsorbed(arg, real && isConstant(arg) ? value.Type : nullptr);
            // The item of a mixed `=` is cast to DOUBLE, which widens a REAL left operand too.
            if (MixesReal(value.Type, ValueType(item.Type))) {
                item = CastTo(item, Types_.MakeFloat(), arg->Location);
            }
            items.push_back({arg, std::move(item)});
        }

        // The OR of the comparisons is commutative in 3VL: the constants of a long list go
        // to one lookup, the other items (NULL, columns) stay comparisons beside it.
        std::vector<TValue> terms;
        if (items.size() >= InTableMinItems) {
            TInTable table(Types_, value.Type);
            std::vector<TItem> compared;
            for (const auto& item : items) {
                if (!table.Take(item.Value.Expr)) {
                    compared.push_back(item);
                }
            }
            if (table.Taken() >= InTableMinItems) {
                terms.push_back({table.Lookup(value.Expr, loc), boolean});
                items = std::move(compared);
            }
        }
        for (const auto& [written, item] : items) {
            const auto equal = [&](const std::vector<TValue>& operands) {
                const auto lhsValue = CloneExpr(value.Expr);
                return Operation(Bin("==", lhsValue, written, loc), {lhsValue, value.Type}, operands[0], boolean);
            };
            terms.push_back(item.Type ? Strict({item}, boolean, loc, equal) : Null(boolean, loc));
        }

        // OR the comparisons as a balanced tree: a left-deep chain is as deep as the
        // list and overflows the stack in the recursive passes. Leaf order is kept.
        while (terms.size() > 1) {
            std::vector<TValue> next;
            for (size_t i = 0; i + 1 < terms.size(); i += 2) {
                const auto& left = terms[i];
                const auto& right = terms[i + 1];
                next.push_back(IsNullableType(left.Type) || IsNullableType(right.Type)
                    ? ThreeValued("||"_op, left, right, loc)
                    : TValue{Bin("||", left.Expr, right.Expr, loc), boolean});
            }
            if (terms.size() % 2 == 1) {
                next.push_back(std::move(terms.back()));
            }
            terms = std::move(next);
        }
        auto result = std::move(terms.front());
        if (IsNullableType(lhs.Type)) {
            const auto null = Null(boolean, loc);
            result = {NQumir::MakeIntrusive<TIfExpr>(
                loc, FieldOf(ref, "Valid", loc), AsNullable(result, null.Type, loc), null.Expr), null.Type};
        }
        stmts.push_back(result.Expr);
        return {NQumir::MakeIntrusive<TBlockExpr>(loc, std::move(stmts)), result.Type};
    }

    // Every operation reads a DictString column through the view of its entry; only equality of
    // two such columns compares their codes first. With tables, a predicate over the entries of
    // one column becomes a lookup of its table.
    std::optional<TValue> RewriteDictString(const TExprPtr& expr) {
        const TLocation loc = expr->Location;
        const TTypePtr boolean = Types_.Make<TBoolType>();
        const auto call = [&](const char* name) {
            return [name, loc](const std::vector<TValue>& operands) {
                return Call(name, Exprs(operands), loc);
            };
        };
        if (Tables_) {
            if (auto column = EntryPredicateColumn(expr, Schema_)) {
                if (auto value = HoistEntryPredicate(expr, *column)) {
                    return value;
                }
            }
        }
        if (IsDictStringColumn(expr, Schema_)) {
            return Strict({DictColumn(expr)}, Types_.Make<TStringType>(), loc, call("qdb_dict_view"));
        }
        const auto* binary = TMaybeNode<TBinaryExpr>(expr).Cast();
        if (!binary || (binary->Operator != "=="_op && binary->Operator != "!="_op)
            || !IsDictStringColumn(binary->Left(), Schema_) || !IsDictStringColumn(binary->Right(), Schema_))
        {
            return std::nullopt;
        }
        const auto equal = Strict({DictColumn(binary->Left()), DictColumn(binary->Right())}, boolean, loc,
            call("qdb_dict_eq"));
        if (binary->Operator == "=="_op) {
            return equal;
        }
        return Strict({equal}, boolean, loc, [&](const std::vector<TValue>& operands) {
            return Not(operands[0].Expr, loc);
        });
    }

    TValue DictColumn(const TExprPtr& column) {
        return {CloneExpr(column), FieldType(&Schema_, TMaybeNode<TIdentExpr>(column).Cast()->Name)};
    }

    // Moves the predicate `expr` over the entries of `column` into a new dictionary table; none
    // when its expansion over a non-NULL entry is not a plain truth value.
    std::optional<TValue> HoistEntryPredicate(const TExprPtr& expr, const std::string& column) {
        const TLocation loc = expr->Location;
        const auto index = std::to_string(Tables_->size());
        TDictTable table{
            .Name = "__dict_table_" + index + "__",
            .Column = column,
            .Entry = "__dict_entry_" + index + "__",
        };
        auto predicate = DeepCloneExpr(expr);
        RenameIdent(predicate, column, table.Entry);
        const auto* entry = Types_.MakeStruct({{table.Entry, Types_.Make<TStringType>()}});
        TTypePtr type = nullptr;
        std::tie(table.Predicate, type) = ExpandKernelExpr(Types_, predicate, *entry, Annotation_);
        // The only integer predicate is LIKE, an i64 0 or 1: its byte reads back as that type.
        const bool boolean = static_cast<bool>(TMaybeType<TBoolType>(type));
        if (!boolean && !MaybeIntegerType(type)) {
            return std::nullopt;
        }
        const TTypePtr byte = Types_.MakeInteger(TIntegerType::U8);
        auto handle = Ident(table.Name, loc);
        handle->Type = Types_.MakePointer(byte);
        const auto value = Strict({DictColumn(Ident(column, loc)), {handle, handle->Type}}, boolean ? type : byte, loc,
            [&](const std::vector<TValue>& operands) {
                return Call(boolean ? "qdb_dict_test" : "qdb_dict_byte", Exprs(operands), loc);
            });
        Tables_->push_back(std::move(table));
        return boolean ? value : CastTo(value, type, loc);
    }

    static size_t Uses(const TExprPtr& node, const std::string& name) {
        auto maybeIdent = TMaybeNode<TIdentExpr>(node);
        size_t uses = maybeIdent && maybeIdent.Cast()->Name == name;
        for (const auto& child : node->Children()) {
            uses += child ? Uses(child, name) : 0;
        }
        return uses;
    }

    // Declares `local` at the lowest node that holds all `total` of its uses, the construct
    // that shares it. Returns the uses under `node`, plus one once the declaration is there,
    // so that no ancestor declares it again.
    size_t Declare(TExprPtr& node, const TLocal& local, size_t total) {
        auto maybeIdent = TMaybeNode<TIdentExpr>(node);
        size_t uses = maybeIdent && maybeIdent.Cast()->Name == local.Name;
        for (auto& child : node->MutableChildren()) {
            uses += child ? Declare(child, local, total) : 0;
        }
        if (uses == total) {
            DeclareAround(node, local);
            ++uses;
        }
        return uses;
    }

    // In a chain of `&&` or `||` (a plan pass may rebuild one left-deep) the declaration wraps
    // only the operands from the first use to the last, in their order, so that an operand
    // before them, like a guard, still runs first: `g && {var s = ...; c1 && c2}`.
    void DeclareAround(TExprPtr& node, const TLocal& local) {
        auto maybeBinary = TMaybeNode<TBinaryExpr>(node);
        const auto op = maybeBinary && maybeBinary.Cast()->Operator == "||"_op ? "||"_op : "&&"_op;
        std::vector<TExprPtr> operands;
        if (op == "||"_op) {
            FlattenDisjuncts(node, operands);
        } else {
            FlattenConjuncts(node, operands);
        }
        size_t first = operands.size();
        size_t last = 0;
        for (size_t i = 0; i < operands.size(); ++i) {
            if (Uses(operands[i], local.Name)) {
                first = std::min(first, i);
                last = i;
            }
        }
        auto run = NOz::Block({
            NOz::Var(local.Name, ToQumirType(Types_, local.Value.Type)),
            NOz::Assign(local.Name, local.Value.Expr),
            Combine(std::vector(operands.begin() + first, operands.begin() + last + 1), op)});
        operands.erase(operands.begin() + first + 1, operands.begin() + last + 1);
        operands[first] = std::move(run);
        node = Combine(operands, op);
    }

    TExprPtr IsTrue(TExpanded expanded) {
        auto [expr, type] = TypeUntypedNull(Types_, std::move(expanded), Types_.Make<TBoolType>());
        return IsNullableType(type) ? NOz::Call("qdb_is_true", {std::move(expr)}) : expr;
    }

    NQumir::NAst::TTypeFactory& Types_;
    const TStructType& Schema_;
    TAnnotationContext Annotation_;
    TExprTypes ExprTypes_;
    std::vector<TDictTable>* Tables_;
    const bool HasDictStrings_;
    std::unordered_map<const TExpr*, TNode> Nodes_;
    std::vector<TLocal> Locals_;
    // Numbers the temporaries of one root or local: their names are unique in one block tree.
    uint64_t Counter_ = 0;
};

} // namespace

// Calls that are not null-strict return a non-null bool or have NULL semantics of their own.
// SimplifyOuterJoins relies on this list: every call outside it is assumed null-strict.
// A future non-strict function (one that can return non-NULL on a NULL argument, such as
// concat, greatest, least) must be added here, or the pass will drop rows.
bool IsNullStrictCallArgument(const std::string& name, size_t index) {
    if (name == "qdb_is_null" || name == "qdb_is_true" || name == "coalesce" || name == "nullif" || name == "nvl"
        || name == "ifnull")
    {
        return false;
    }
    return name != "qdb_in_list" || index == 0;
}

std::pair<TExprPtr, TTypePtr> ExpandKernelExpr(NQumir::NAst::TTypeFactory& types, const TExprPtr& expr,
    const TStructType& inputType,
    const TAnnotationContext& annotation,
    std::vector<TDictTable>* tables)
{
    return TKernelExpander(types, inputType, annotation, tables).Expand({expr}).front();
}

std::pair<TExprPtr, TTypePtr> ExpandKernelPredicate(NQumir::NAst::TTypeFactory& types, const TExprPtr& expr,
    const TStructType& inputType,
    const TAnnotationContext& annotation,
    std::vector<TDictTable>* tables)
{
    return TypeUntypedNull(types,
        ExpandKernelExpr(types, expr, inputType, annotation, tables),
        types.Make<TBoolType>());
}

std::vector<TExprPtr> ExpandKernelPredicates(NQumir::NAst::TTypeFactory& types,
    const std::vector<TExprPtr>& exprs,
    const TStructType& inputType,
    const TAnnotationContext& annotation,
    std::vector<TDictTable>* tables)
{
    std::vector<TExprPtr> predicates;
    for (auto& expanded : TKernelExpander(types, inputType, annotation, tables).Expand(exprs)) {
        predicates.push_back(TypeUntypedNull(types, std::move(expanded), types.Make<TBoolType>()).first);
    }
    return predicates;
}

std::pair<TExprPtr, TTypePtr> ExpandKernelValue(NQumir::NAst::TTypeFactory& types, const TExprPtr& expr,
    const TStructType& inputType,
    const TAnnotationContext& annotation,
    std::vector<TDictTable>* tables)
{
    return TypeUntypedNull(types,
        ExpandKernelExpr(types, expr, inputType, annotation, tables),
        UntypedNullValueType(types));
}

} // namespace NQdb::NKernel
