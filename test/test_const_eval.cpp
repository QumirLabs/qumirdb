#include <qdb/plan/passes/const_eval.h>
#include <qdb/kernel/annotate_type.h>
#include <qdb/kernel/query_modules.h>
#include <qdb/kernel/vm_function.h>
#include <qdb/modules/qumirdb.h>
#include <qdb/plan/types/decimal.h>
#include <qdb/utils/module_path.h>

#include <qumir/parser/core/lexer.h>
#include <qumir/parser/core/parser.h>
#include <qumir/parser/core/printer.h>
#include <qumir/parser/ast.h>

#include <gtest/gtest.h>

#include <sstream>
#include <stdexcept>
#include <string>

#include "test_types.h"

using namespace NQumir::NAst;
using namespace NQumir::NAst::NLiterals;

namespace {

// TConstEvaluator takes untyped expressions (it types closed ones itself), so no
// annotation here - parse and hand the raw AST straight to it.
TExprPtr Parse(const std::string& src) {
    std::istringstream in(src);
    NCore::TTokenStream tokens(in);
    NCore::TParser parser(NQdb::TestTypes());
    auto parsed = parser.Parse(tokens);
    if (!parsed) {
        throw std::runtime_error(parsed.error().ToString());
    }
    return *parsed;
}

// The literal `expr` evaluates to, or `expr` itself when it is not a constant.
TExprPtr Evaluate(TExprPtr expr) {
    NQdb::TConstEvaluator evaluator(NQdb::TestTypes(), NQdb::TestAnnotation());
    auto number = evaluator.Evaluate(expr);
    return number ? TExprPtr(number) : expr;
}

int64_t EvaluateToInt(const std::string& src) {
    auto evaluated = Evaluate(Parse(src));
    auto number = TMaybeNode<TNumberExpr>(evaluated);
    EXPECT_TRUE(number) << "not evaluated to a number: " << NCore::PrintAst(evaluated);
    return number ? number.Cast()->IntValue : -999;
}

} // namespace

TEST(ConstEval, EvaluatesArithmetic) {
    EXPECT_EQ(EvaluateToInt("(+ 1 (* 2 3))"), 7);
    EXPECT_EQ(EvaluateToInt("(- (* 4 5) 2)"), 18);
}

TEST(ConstEval, EvaluatesUnary) {
    EXPECT_EQ(EvaluateToInt("(- (+ 2 3))"), -5);
    EXPECT_NE(EvaluateToInt("(! (== 2 3))"), 0); // not false -> true
    EXPECT_EQ(EvaluateToInt("(! (== 2 2))"), 0); // not true -> false
}

TEST(ConstEval, EvaluatesNumericComparison) {
    EXPECT_NE(EvaluateToInt("(== 2 2)"), 0);
    EXPECT_EQ(EvaluateToInt("(== 2 3)"), 0);
    EXPECT_NE(EvaluateToInt("(> 5 3)"), 0);
    EXPECT_EQ(EvaluateToInt("(< 5 3)"), 0);
}

TEST(ConstEval, EvaluatesStringViewComparison) {
    EXPECT_NE(EvaluateToInt("(== (cast \"s\" StringView) (cast \"s\" StringView))"), 0);
    EXPECT_EQ(EvaluateToInt("(== (cast \"s\" StringView) (cast \"c\" StringView))"), 0);
}

TEST(ConstEval, EvaluatesStringViewLength) {
    EXPECT_EQ(EvaluateToInt("(call strlen (cast \"hello\" StringView))"), 5);
}

TEST(ConstEval, EvaluatesDecimalComparison) {
    NQumir::TLocation loc{};
    auto decLit = [&](int64_t v) -> TExprPtr {
        return NQumir::MakeIntrusive<TCastExpr>(
            loc, NQumir::MakeIntrusive<TNumberExpr>(loc, v, NQdb::TestTypes()),
            NQdb::MakeDecimalType(NQdb::TestTypes(), {10, 2}));
    };
    auto eq = [&](int64_t l, int64_t r) {
        auto cmp = NQumir::MakeIntrusive<TBinaryExpr>(loc, "=="_op, decLit(l), decLit(r));
        auto evaluated = Evaluate(cmp);
        auto number = TMaybeNode<TNumberExpr>(evaluated);
        EXPECT_TRUE(number) << "not evaluated: " << NCore::PrintAst(evaluated);
        return number ? number.Cast()->IntValue : -999;
    };
    EXPECT_NE(eq(5, 5), 0);
    EXPECT_EQ(eq(5, 7), 0);
}

TEST(ConstEval, EvaluatesNullableIsNull) {
    EXPECT_EQ(EvaluateToInt("(call qdb_is_null (call nullable_from_value 5))"), 0);
}

TEST(ConstEval, LeavesNamedTypesOfTheArgumentUnresolved) {
    auto expr = Parse("(call strlen (cast \"hello\" StringView))");
    const std::string before = NCore::PrintAst(expr);
    Evaluate(expr);
    EXPECT_EQ(NCore::PrintAst(expr), before);
}

TEST(ConstEval, DoesNotEvaluateExpressionItCannotType) {
    // The kernel expander rejects a decimal product.
    NQumir::TLocation loc{};
    auto decLit = [&](int64_t v) -> TExprPtr {
        return NQumir::MakeIntrusive<TCastExpr>(
            loc, NQumir::MakeIntrusive<TNumberExpr>(loc, v, NQdb::TestTypes()),
            NQdb::MakeDecimalType(NQdb::TestTypes(), {10, 2}));
    };
    auto product = NQumir::MakeIntrusive<TBinaryExpr>(loc, "*"_op, decLit(5), decLit(2));
    EXPECT_EQ(Evaluate(product), product);
}

// Arithmetic over Qumir's own types compiles without the qumirdb module; the
// evaluation must give what the module's compilation gives.
TEST(ConstEval, BuiltinArithmeticEvaluatesAsWithTheModule) {
    NQdb::NKernel::TQueryModules modules(NQdb::TestTypes(), NQdb::TestModuleBase());
    NQdb::TVmFrontendContext module(modules, {NQdb::NUtils::ModuleFile("qumirdb.oz")});
    for (const char* src : {
        "(+ 1212 11)", "(// 7 2)", "(% -7 2)", "(* 9223372036854775807 2)",
        "(cast -3.7 i32)", "(- (cast 5 u8) (cast 6 u8))", "(cast (cast 300 i32) i8)",
        "(+ (cast 9131 i32) (cast 90 i32))", "(/ 7 2)", "(+ 0.1 0.2)", "(< 3 4.5)"})
    {
        auto [expanded, type] = NQdb::NKernel::ExpandKernelExpr(
            NQdb::TestTypes(), Parse(src), *NQdb::TestTypes().MakeStruct({}), NQdb::TestAnnotation());
        NQumir::TLocation loc{};
        auto compiled = NQdb::TVmFunction::Compile(module, {
            .NamePrefix = "__module_eval__",
            .Params = {},
            .Body = NQumir::MakeIntrusive<TBlockExpr>(loc, std::vector<TExprPtr>{expanded}),
            .ReturnType = type,
            .Imports = {"qumirdb"},
        });
        ASSERT_TRUE(compiled) << src << ": " << compiled.error();
        auto expected = (*compiled)->Eval({});
        ASSERT_TRUE(expected) << src;
        auto evaluatedExpr = Evaluate(Parse(src));
        auto evaluated = TMaybeNode<TNumberExpr>(evaluatedExpr);
        ASSERT_TRUE(evaluated) << src;
        const auto& number = *evaluated.Cast();
        if (number.IsFloat()) {
            EXPECT_DOUBLE_EQ(number.FloatValue, std::stod(*expected)) << src;
        } else if (*expected == "true" || *expected == "false") {
            EXPECT_EQ(number.IntValue != 0, *expected == "true") << src;
        } else {
            EXPECT_EQ(number.IntValue, std::stoll(*expected)) << src;
        }
    }
}

// SQL `%` on doubles is the qumirdb module's operator; Qumir takes integers
// only, so the evaluation compiles it with the module.
TEST(ConstEval, EvaluatesDoubleRemainderWithTheModule) {
    auto evaluatedExpr = Evaluate(Parse("(% 7.5 2.0)"));
    auto evaluated = TMaybeNode<TNumberExpr>(evaluatedExpr);
    ASSERT_TRUE(evaluated);
    EXPECT_DOUBLE_EQ(evaluated.Cast()->FloatValue, 1.5);
}

// A REAL result stays a REAL literal with its exact value: the text form would
// make it a DOUBLE rounded to 15 decimals.
TEST(ConstEval, KeepsRealResultAsRealLiteral) {
    auto evaluatedExpr = Evaluate(Parse("(+ (cast 0.1 f32) (cast 0.2 f32))"));
    auto evaluated = TMaybeNode<TNumberExpr>(evaluatedExpr);
    ASSERT_TRUE(evaluated);
    auto type = TMaybeType<TFloatType>(evaluated.Cast()->Type);
    ASSERT_TRUE(type);
    EXPECT_EQ(type.Cast()->Width, TFloatType::F32);
    EXPECT_EQ(evaluated.Cast()->FloatValue, static_cast<double>(0.1f + 0.2f));
}

// The estimates of a query read the same constants for every plan the join
// order search considers; the query's evaluator evaluates each of them once.
TEST(ConstEval, EvaluatesEachNumberOnce) {
    NQdb::TConstEvaluator evaluator(NQdb::TestTypes(), NQdb::TestAnnotation());
    auto first = evaluator.Evaluate(Parse("(+ 1212 11)"));
    ASSERT_TRUE(first);
    EXPECT_EQ(first->IntValue, 1223);
    EXPECT_EQ(evaluator.Evaluate(Parse("(+ 1212 11)")), first);
    EXPECT_EQ(evaluator.Evaluate(Parse("(+ a 1)")), nullptr);
}

TEST(ConstEval, LeavesOpenExpressionUntouched) {
    auto expr = Parse("(+ a 1)"); // free variable `a` -> not closed, left as-is
    auto evaluated = Evaluate(expr);
    EXPECT_EQ(evaluated, expr);
    EXPECT_TRUE(TMaybeNode<TBinaryExpr>(evaluated));
}

int main(int argc, char** argv) {
    NQumir::NRegistry::EnsureQumirDbRuntimeSymbolsLinked();
    ::testing::InitGoogleTest(&argc, argv);
    return RUN_ALL_TESTS();
}
