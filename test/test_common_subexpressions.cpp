#include <gtest/gtest.h>

#include <qdb/kernel/common_subexpressions.h>

#include <qumir/parser/core/lexer.h>
#include <qumir/parser/core/parser.h>
#include <qumir/parser/core/printer.h>
#include <qumir/parser/operator.h>

#include <cstdint>
#include <sstream>
#include <stdexcept>
#include <string>

#include "test_types.h"

namespace {

using namespace NQdb;
using namespace NQumir::NAst;

TExprPtr Parse(const std::string& source)
{
    std::istringstream input(source);
    NCore::TTokenStream tokens(input);
    NCore::TParser parser(TestTypes());
    auto parsed = parser.Parse(tokens);
    if (!parsed) {
        throw std::runtime_error(parsed.error().ToString());
    }
    return std::move(*parsed);
}

std::string Print(const std::string& source)
{
    return NCore::PrintAst(Parse(source));
}

std::string Once(const std::string& source)
{
    auto expr = Parse(source);
    NKernel::EvaluateRepeatsOnce(expr);
    return NCore::PrintAst(expr);
}

} // namespace

TEST(CommonSubexpressions, BindsARepeatWhereItRunsFirst) {
    EXPECT_EQ(Once("(+ (* a b) (* a b))"), Print("(block (var __cse0 = (* a b)) (+ __cse0 __cse0))"));
    // The larger repeat first, then the one left inside the bound value.
    EXPECT_EQ(Once("(- (* (+ a 1) (+ a 1)) (* (+ a 1) (+ a 1)))"),
        Print("(block (var __cse0 = (block (var __cse1 = (+ a 1)) (* __cse1 __cse1))) (- __cse0 __cse0))"));
    // A later column of a project reads the local of the first one.
    EXPECT_EQ(Once("(block (call f a) (+ (call f a) 1))"),
        Print("(block (var __cse0 = (call f a)) __cse0 (+ __cse0 1))"));
}

TEST(CommonSubexpressions, KeepsWhatMayNotRunInItsBranch) {
    // Neither arm runs on every row.
    EXPECT_EQ(Once("(if c (* a b) (- 0 (* a b)))"), Print("(if c (* a b) (- 0 (* a b)))"));
    EXPECT_EQ(Once("(+ (if c (* a b) 0) (* a b))"), Print("(+ (if c (* a b) 0) (* a b))"));
    EXPECT_EQ(Once("(&& (> c 0) (|| (> (* a b) 1) (< (* a b) 9)))"),
        Print("(&& (> c 0) (block (var __cse0 = (* a b)) (|| (> __cse0 1) (< __cse0 9))))"));
    EXPECT_EQ(Once("(&& (|| c (> (* a b) 1)) (< (* a b) 9))"), Print("(&& (|| c (> (* a b) 1)) (< (* a b) 9))"));
    // A run that dominates the rest is bound where it runs.
    EXPECT_EQ(Once("(+ (* a b) (if c (* a b) 0))"),
        Print("(block (var __cse0 = (* a b)) (+ __cse0 (if c __cse0 0)))"));
}

TEST(CommonSubexpressions, SplitsAChainOfConjunctsAtTheFirstRepeat) {
    EXPECT_EQ(Once("(&& (&& (> c 0) (> (* a b) 1)) (< (* a b) 9))"),
        Print("(&& (> c 0) (block (var __cse0 = (* a b)) (&& (> __cse0 1) (< __cse0 9))))"));
}

TEST(CommonSubexpressions, KeepsTheFirstRowError) {
    // f may fail, and so may a / b, which runs first.
    EXPECT_EQ(Once("(+ (+ (/ a b) (call f x)) (call f x))"), Print("(+ (+ (/ a b) (call f x)) (call f x))"));
    EXPECT_EQ(Once("(+ (+ (/ a 2) (call f x)) (call f x))"),
        Print("(block (var __cse0 = (call f x)) (+ (+ (/ a 2) __cse0) __cse0))"));
}

TEST(CommonSubexpressions, NumbersValuesNotNames) {
    // Two expansions with their own temporaries.
    EXPECT_EQ(Once("(+ (block (var x = (* a b)) (+ x 1)) (block (var y = (* a b)) (+ y 1)))"),
        Print("(block (var __cse0 = (block (var x = (* a b)) (+ x 1))) (+ __cse0 __cse0))"));
    // An assignment gives x another value.
    EXPECT_EQ(Once("(block (var x = a) (var p = (* x 2)) (= x b) (+ p (* x 2)))"),
        Print("(block (var x = a) (var p = (* x 2)) (= x b) (+ p (* x 2)))"));
    // Memory may change in between.
    EXPECT_EQ(Once("(+ (* (index p 0) 2) (* (index p 0) 2))"), Print("(+ (* (index p 0) 2) (* (index p 0) 2))"));
}

TEST(CommonSubexpressions, LeavesASharedNodeAsIs) {
    // One node object under both comparisons: rewriting a slot of it would rewrite the other.
    auto shared = Parse("(call h (call f a) (index p 0))");
    auto both = [&](const char* op, int64_t bound) -> TExprPtr {
        return NQumir::MakeIntrusive<TBinaryExpr>(NQumir::TLocation{}, TOperator(op), shared,
            NQumir::MakeIntrusive<TNumberExpr>(NQumir::TLocation{}, bound, TestTypes()));
    };
    TExprPtr expr = NQumir::MakeIntrusive<TBinaryExpr>(NQumir::TLocation{}, TOperator("&&"), both(">=", 1), both("<=", 9));
    NKernel::EvaluateRepeatsOnce(expr);
    EXPECT_EQ(NCore::PrintAst(expr),
        Print("(&& (>= (call h (call f a) (index p 0)) 1) (<= (call h (call f a) (index p 0)) 9))"));
}

TEST(CommonSubexpressions, BindsARepeatInsideABoundOneNext) {
    // (* c d) repeats inside both members of the outer repeat, which its binding drops.
    EXPECT_EQ(Once("(- (* (+ (* c d) (* c d)) 2) (* (+ (* c d) (* c d)) 2))"),
        Print("(block (var __cse0 = (* (block (var __cse1 = (* c d)) (+ __cse1 __cse1)) 2)) (- __cse0 __cse0))"));
}

TEST(CommonSubexpressions, BindsIndependentRepeatsTogether) {
    // Columns (* (+ a k) (+ b k)) and (+ (* (+ a k) (+ b k)) 1), k = 0, 1.
    EXPECT_EQ(Once("(block (* (+ a 0) (+ b 0)) (* (+ a 1) (+ b 1)) (+ (* (+ a 0) (+ b 0)) 1) (+ (* (+ a 1) (+ b 1)) 1))"),
        Print("(block (var __cse0 = (* (+ a 0) (+ b 0))) __cse0 (var __cse1 = (* (+ a 1) (+ b 1))) __cse1"
              " (+ __cse0 1) (+ __cse1 1))"));
    // Leaders in one statement, bound before it in the order they ran: each may fail.
    EXPECT_EQ(Once("(block (+ (call f a) (+ (call g a) (call k a))) (call k a) (call g a) (call f a))"),
        Print("(block (var __cse0 = (call f a)) (var __cse1 = (call g a)) (var __cse2 = (call k a))"
              " (+ __cse0 (+ __cse1 __cse2)) __cse2 __cse1 __cse0)"));
}

int main(int argc, char** argv)
{
    testing::InitGoogleTest(&argc, argv);
    return RUN_ALL_TESTS();
}
