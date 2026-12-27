#include "const_fold.h"

#include <qdb/kernel/annotate_type.h>
#include <qdb/kernel/vm_function.h>
#include <qdb/plan/clone_expr.h>
#include <qdb/plan/passes/unbound_vars.h>
#include <qdb/plan/types/date.h>
#include <qdb/utils/module_path.h>

#include <qumir/error.h>
#include <qumir/parser/ast.h>
#include <qumir/parser/core/printer.h>

#include <bit>
#include <charconv>
#include <memory>
#include <optional>
#include <string>
#include <tuple>
#include <vector>

namespace NQdb {

using namespace NQumir::NAst;

namespace {

constexpr const char* EvalFn = "__const_fold_eval__";

TExprPtr LiteralFromResult(NQumir::NAst::TTypeFactory& types, const std::string& s) {
    NQumir::TLocation loc{};
    if (s == "true") {
        return NQumir::MakeIntrusive<TNumberExpr>(loc, true, types);
    }
    if (s == "false") {
        return NQumir::MakeIntrusive<TNumberExpr>(loc, false, types);
    }
    const char* begin = s.data();
    const char* end = s.data() + s.size();
    int64_t intValue = 0;
    if (auto [p, ec] = std::from_chars(begin, end, intValue); ec == std::errc{} && p == end) {
        return NQumir::MakeIntrusive<TNumberExpr>(loc, intValue, types);
    }
    double floatValue = 0.0;
    if (auto [p, ec] = std::from_chars(begin, end, floatValue); ec == std::errc{} && p == end) {
        return NQumir::MakeIntrusive<TNumberExpr>(loc, floatValue, types);
    }
    return nullptr;
}

bool IsReal(const TTypePtr& type) {
    auto floating = TMaybeType<TFloatType>(type);
    return floating && floating.Cast()->Width == TFloatType::F32;
}

// A compilation rewrites its expression, so each one gets its own copy. The result is a
// literal of the expression's type, or null when it does not compile or is no number; the
// error is that of the evaluation. A REAL stays a typed REAL literal, read from the raw
// register: its text form would round it to 15 decimals and make it a DOUBLE.
std::expected<TExprPtr, std::string> EvalClosed(
    NQumir::NAst::TTypeFactory& types,
    TVmFrontendContext& context,
    std::vector<std::string> imports,
    const TExprPtr& expr,
    const TTypePtr& retType)
{
    auto copy = CloneExpr(expr);
    NQumir::TLocation loc{};
    auto body = NQumir::MakeIntrusive<TBlockExpr>(
        loc, std::vector<TExprPtr>{std::move(copy)});
    auto compiled = TVmFunction::Compile(context, {
        .NamePrefix = EvalFn,
        .Params = {},
        .Body = std::move(body),
        .ReturnType = retType,
        .Imports = std::move(imports),
    });
    if (!compiled) {
        return nullptr;
    }
    if (IsReal(retType)) {
        auto raw = (*compiled)->EvalRaw({});
        if (!raw) {
            return std::unexpected(std::move(raw.error()));
        }
        auto literal = NQumir::MakeIntrusive<TNumberExpr>(loc,
            static_cast<double>(std::bit_cast<float>(static_cast<uint32_t>(*raw))), types);
        literal->Type = types.MakeFloat(TFloatType::F32);
        return literal;
    }
    auto result = (*compiled)->Eval({});
    if (!result) {
        return std::unexpected(std::move(result.error()));
    }
    return LiteralFromResult(types, *result);
}

} // namespace

TConstFolder::TConstFolder(
    NQumir::NAst::TTypeFactory& types,
    const NKernel::TAnnotationContext& annotation)
    : Types_(types)
    , Annotation_(annotation)
{}

TConstFolder::~TConstFolder() = default;

// Integer, float and boolean arithmetic, comparisons and casts, date
// arithmetic on folded date literals among them, need no qdb module. An
// expression with a qdb type, function or operator does not compile without
// the module and is compiled with it. The module defines operators only for
// its own types and `%` on doubles, which Qumir does not accept, so an
// expression that compiles without the module means the same as with it.
std::expected<TExprPtr, std::string> TConstFolder::Eval(const TExprPtr& expr, const TTypePtr& type) {
    auto& types = Types_;
    if (!Builtin_) {
        Builtin_ = std::make_unique<TVmFrontendContext>(types);
    }
    if (auto result = EvalClosed(types, *Builtin_, {}, expr, type); result && *result) {
        return result;
    }
    if (!Qumirdb_) {
        Qumirdb_ = std::make_unique<TVmFrontendContext>(
            *Annotation_.Modules, std::vector<std::string>{NUtils::ModuleFile("qumirdb.oz")});
    }
    return EvalClosed(types, *Qumirdb_, {"qumirdb"}, expr, type);
}

std::expected<TExprPtr, NQumir::TError> TConstFolder::TryFold(TExprPtr expr) {
    auto& types = Types_;
    if (!expr || TMaybeNode<TNumberExpr>(expr) || !FindUnboundVars(expr).empty()) {
        return expr;
    }
    // A closed expression can be typed against an empty input schema; expansion
    // rewrites SQL nullability/Decimal and yields the result type used to wrap it.
    TExprPtr rewritten;
    TTypePtr rewrittenType = nullptr;
    try {
        std::tie(rewritten, rewrittenType) =
            NKernel::ExpandKernelExpr(types, CloneExpr(expr), *types.MakeStruct({}), Annotation_);
    } catch (const NQumir::TError& error) {
        return std::unexpected(error);
    }
    if (!rewrittenType) {
        return expr;
    }
    auto literal = Eval(rewritten, rewrittenType);
    if (!literal) {
        return std::unexpected(NQumir::TError(expr->Location, literal.error()));
    }
    if (!*literal) {
        return expr;
    }
    if (IsDateType(rewrittenType)) {
        (*literal)->Type = MakeDateType(types);
    } else if (IsTemporalType(rewrittenType)) {
        (*literal)->Type = UnwrapNullableType(rewrittenType);
    }
    return *literal;
}

TExprPtr TConstFolder::Fold(TExprPtr expr) {
    auto folded = TryFold(expr);
    return folded ? *folded : expr;
}

NQumir::TIntrusivePtr<TNumberExpr> TConstFolder::FoldNumber(const TExprPtr& expr) {
    auto [it, inserted] = Numbers_.try_emplace(NCore::PrintAst(expr));
    if (inserted) {
        auto folded = Fold(expr);
        if (auto number = TMaybeNode<TNumberExpr>(folded)) {
            it->second = NQumir::TIntrusivePtr<TNumberExpr>(number.Cast());
        }
    }
    return it->second;
}

} // namespace NQdb
