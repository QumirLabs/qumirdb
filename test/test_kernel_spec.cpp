#include <gtest/gtest.h>

#include <qdb/kernel/annotate_type.h>
#include <qdb/kernel/builder.h>
#include <qdb/kernel/column_value.h>
#include <qdb/kernel/spec.h>
#include <qdb/plan/clone_expr.h>
#include <qdb/plan/types/decimal.h>
#include <qdb/plan/types/nullable.h>

#include <qumir/parser/ast.h>
#include <qumir/parser/core/lexer.h>
#include <qumir/parser/core/parser.h>
#include <qumir/parser/core/printer.h>
#include <qumir/parser/type.h>

#include <sstream>
#include <stdexcept>
#include <string>
#include <unordered_set>
#include <utility>

#include "test_types.h"

using namespace NQdb;

TEST(KernelSpec, LikeConstantPatternPicksFastPath) {
    using namespace NQumir::NAst;
    const auto& input = *TestTypes().MakeStruct({{"url", TestTypes().Make<TStringType>()}});
    auto lowered = [&](const std::string& pattern) {
        auto call = NQumir::MakeIntrusive<TCallExpr>(NQumir::TLocation{},
            NQumir::MakeIntrusive<TIdentExpr>(NQumir::TLocation{}, "qdb_string_view_sql_like"),
            std::vector<TExprPtr>{
                NQumir::MakeIntrusive<TIdentExpr>(NQumir::TLocation{}, "url"),
                NQumir::MakeIntrusive<TStringLiteralExpr>(NQumir::TLocation{}, pattern, TestTypes()),
            });
        return NCore::PrintAst(
            NKernel::ExpandKernelExpr(TestTypes(), call, input, TestAnnotation()).first);
    };
    EXPECT_NE(lowered("%google%").find("qdb_like_contains"), std::string::npos);
    EXPECT_NE(lowered("google%").find("qdb_like_prefix"), std::string::npos);
    EXPECT_NE(lowered("%google").find("qdb_like_suffix"), std::string::npos);
    EXPECT_NE(lowered("google").find("qdb_like_equals"), std::string::npos);
    EXPECT_NE(lowered("%goo_le%").find("qdb_string_view_sql_like"), std::string::npos);
    EXPECT_NE(lowered("a%b").find("qdb_string_view_sql_like"), std::string::npos);
}

TEST(KernelSpec, PrintsStableDebugDescription) {
    using namespace NQumir::NAst;

    auto i64 = TestTypes().MakeInteger();
    auto input = TestTypes().MakeStruct(std::vector<std::pair<std::string, TTypePtr>>{
        {"a", i64},
        {"b", i64},
    });
    auto output = TestTypes().MakeStruct(std::vector<std::pair<std::string, TTypePtr>>{
        {"a", i64},
    });

    NKernel::TOperatorKernelSpec spec{
        .Kind = NKernel::EOperatorKernelKind::UnaryStreaming,
        .OperatorName = "filter",
        .InputSchemas = {input},
        .OutputSchema = output,
        .ReferencedColumns = {
            {.Name = "b", .Index = 1, .Type = i64},
        },
        .Expressions = {
            NQumir::MakeIntrusive<TBinaryExpr>(
                NQumir::TLocation{}, TOperator(">"),
                NQumir::MakeIntrusive<TIdentExpr>(NQumir::TLocation{}, "b"),
                NQumir::MakeIntrusive<TNumberExpr>(NQumir::TLocation{}, int64_t(0), TestTypes())),
        },
        .Keys = {
            {.Name = "predicate-columns",
             .Columns = {{.Name = "b", .Index = 1, .Type = i64}}},
        },
        .Entrypoints = {
            {.Name = "qdb_filter_0", .Abi = "void(ref TRowSet)"},
        },
        .SourceModules = {"qumirdb"},
    };

    std::ostringstream out;
    NKernel::PrintKernelSpec(out, spec);

    EXPECT_EQ(out.str(),
        "kernel-spec filter\n"
        "  kind: unary-streaming\n"
        "  inputs:\n"
        "    [0] struct { a: Int; b: Int; }\n"
        "  output: struct { a: Int; }\n"
        "  referenced:\n"
        "    b#1:i64\n"
        "  expressions:\n"
        "    [0] (> b 0)\n"
        "  keys:\n"
        "    predicate-columns: b#1:i64\n"
        "  aggregates: []\n"
        "  sort-keys: []\n"
        "  join-keys: []\n"
        "  entrypoints:\n"
        "    qdb_filter_0: void(ref TRowSet)\n"
        "  source-modules:\n"
        "    qumirdb\n");
}

TEST(KernelSpec, BuildsFilterSpecFromPredicate) {
    using namespace NQumir::NAst;

    auto i64 = TestTypes().MakeInteger();
    const auto& input = *TestTypes().MakeStruct({
        {"a", i64},
        {"b", i64},
        {"c", i64},
    });
    auto predicate = NQumir::MakeIntrusive<TBinaryExpr>(
        NQumir::TLocation{}, TOperator("<"),
        NQumir::MakeIntrusive<TIdentExpr>(NQumir::TLocation{}, "c"),
        NQumir::MakeIntrusive<TIdentExpr>(NQumir::TLocation{}, "a"));

    auto spec = NKernel::BuildFilterKernelSpec(TestTypes(), TestAnnotation(), input, predicate);

    EXPECT_EQ(spec.Kind, NKernel::EOperatorKernelKind::UnaryStreaming);
    EXPECT_EQ(spec.OperatorName, "filter");
    ASSERT_EQ(spec.InputSchemas.size(), 1u);
    ASSERT_EQ(spec.ReferencedColumns.size(), 2u);
    EXPECT_EQ(spec.ReferencedColumns[0].Name, "a");
    EXPECT_EQ(spec.ReferencedColumns[0].Index, 0);
    EXPECT_EQ(spec.ReferencedColumns[1].Name, "c");
    EXPECT_EQ(spec.ReferencedColumns[1].Index, 2);
    ASSERT_EQ(spec.Expressions.size(), 1u);
    EXPECT_EQ(spec.Expressions[0], predicate);
    ASSERT_EQ(spec.Entrypoints.size(), 1u);
    EXPECT_EQ(spec.Entrypoints[0].Name, "filter_entry");
    EXPECT_EQ(spec.Entrypoints[0].Abi, "i64(ref TRowSet, ptr u8, ptr i8, ptr ptr i8, ptr ptr u8)");
    ASSERT_EQ(spec.SourceModules.size(), 1u);
    EXPECT_EQ(spec.SourceModules[0], "qumirdb");
}

TEST(KernelSpec, BuildsProjectSpecFromComputedExpressions) {
    using namespace NQumir::NAst;

    auto i64 = TestTypes().MakeInteger();
    auto f64 = TestTypes().MakeFloat();
    const auto& input = *TestTypes().MakeStruct({
        {"a", i64},
        {"b", f64},
        {"c", i64},
    });
    std::vector<TExprPtr> exprs = {
        NQumir::MakeIntrusive<TBinaryExpr>(
            NQumir::TLocation{}, TOperator("+"),
            NQumir::MakeIntrusive<TIdentExpr>(NQumir::TLocation{}, "b"),
            NQumir::MakeIntrusive<TIdentExpr>(NQumir::TLocation{}, "a")),
    };
    std::vector<TTypePtr> types = {f64};

    auto spec = NKernel::BuildProjectKernelSpec(TestTypes(), TestAnnotation(),
        input, exprs, types);

    EXPECT_EQ(spec.Kind, NKernel::EOperatorKernelKind::UnaryStreaming);
    EXPECT_EQ(spec.OperatorName, "project-compute");
    ASSERT_EQ(spec.InputSchemas.size(), 1u);
    ASSERT_EQ(spec.ReferencedColumns.size(), 2u);
    EXPECT_EQ(spec.ReferencedColumns[0].Name, "a");
    EXPECT_EQ(spec.ReferencedColumns[0].Index, 0);
    EXPECT_EQ(spec.ReferencedColumns[1].Name, "b");
    EXPECT_EQ(spec.ReferencedColumns[1].Index, 1);
    ASSERT_EQ(spec.Expressions.size(), 1u);
    EXPECT_EQ(spec.Expressions[0], exprs[0]);
    auto* output = static_cast<const TStructType*>(spec.OutputSchema);
    ASSERT_NE(output, nullptr);
    ASSERT_EQ(output->Fields.size(), 1u);
    EXPECT_EQ(output->Fields[0].first, "computed_0");
    EXPECT_EQ(output->Fields[0].second, f64);
    ASSERT_EQ(spec.Entrypoints.size(), 1u);
    EXPECT_EQ(spec.Entrypoints[0].Name, "project_entry");
    EXPECT_EQ(spec.Entrypoints[0].Abi, "void(ref TRowSet, ptr ptr u8, ptr i8, ptr ptr i8, ptr u8, ptr ptr u8)");
    ASSERT_EQ(spec.SourceModules.size(), 1u);
    EXPECT_EQ(spec.SourceModules[0], "qumirdb");
}

TEST(KernelSpec, BuildsAggregateSpecFromGroupKeysAndAggregates) {
    using namespace NQumir::NAst;

    auto i64 = TestTypes().MakeInteger();
    const auto& input = *TestTypes().MakeStruct({
        {"k", i64},
        {"v", i64},
    });
    std::vector<TAggregateSpec> aggs = {{
        .Name = "sum_v",
        .Func = "sum",
        .Arg = NQumir::MakeIntrusive<TIdentExpr>(NQumir::TLocation{}, "v"),
    }};

    auto spec = NKernel::BuildAggregateKernelSpec(TestTypes(), TestAnnotation(), input, {"k"}, aggs);

    EXPECT_EQ(spec.Kind, NKernel::EOperatorKernelKind::UnaryBlocking);
    EXPECT_EQ(spec.OperatorName, "aggregate");
    ASSERT_EQ(spec.InputSchemas.size(), 1u);
    ASSERT_EQ(spec.Keys.size(), 1u);
    EXPECT_EQ(spec.Keys[0].Name, "group-keys");
    ASSERT_EQ(spec.Keys[0].Columns.size(), 1u);
    EXPECT_EQ(spec.Keys[0].Columns[0].Name, "k");
    ASSERT_EQ(spec.Aggregates.size(), 1u);
    EXPECT_EQ(spec.Aggregates[0].Name, "sum_v");
    EXPECT_EQ(spec.Aggregates[0].Func, "sum");
    EXPECT_TRUE(spec.Aggregates[0].HasArg);
    EXPECT_EQ(spec.Aggregates[0].Arg.Name, "v");
    ASSERT_EQ(spec.Entrypoints.size(), 2u);
    EXPECT_EQ(spec.Entrypoints[0].Name, "aggregate_create");
    EXPECT_EQ(spec.Entrypoints[1].Name, "aggregate_execute");
    ASSERT_EQ(spec.SourceModules.size(), 1u);
    EXPECT_EQ(spec.SourceModules[0], "qumirdb");
}

TEST(KernelSpec, BuildsSortSpecFromSortKeys) {
    using namespace NQumir::NAst;

    auto i64 = TestTypes().MakeInteger();
    auto str = TestTypes().Make<TStringType>();
    const auto& input = *TestTypes().MakeStruct({
        {"id", i64},
        {"name", str},
    });

    auto spec = NKernel::BuildSortKernelSpec(TestTypes(),
        input,
        {{.Column = "name",
          .Direction = ESortDirection::Desc,
          .Nulls = ESortNulls::First}});

    EXPECT_EQ(spec.Kind, NKernel::EOperatorKernelKind::UnaryBlocking);
    EXPECT_EQ(spec.OperatorName, "sort");
    ASSERT_EQ(spec.InputSchemas.size(), 1u);
    ASSERT_EQ(spec.ReferencedColumns.size(), 1u);
    EXPECT_EQ(spec.ReferencedColumns[0].Name, "name");
    EXPECT_EQ(spec.ReferencedColumns[0].Index, 1);
    ASSERT_EQ(spec.SortKeys.size(), 1u);
    EXPECT_EQ(spec.SortKeys[0].Column.Name, "name");
    EXPECT_EQ(spec.SortKeys[0].Direction, ESortDirection::Desc);
    EXPECT_EQ(spec.SortKeys[0].Nulls, ESortNulls::First);
    ASSERT_EQ(spec.SourceModules.size(), 1u);
    EXPECT_EQ(spec.SourceModules[0], "qumirdb");
}

TEST(KernelSpec, BuildsJoinSpecFromEquiKeys) {
    using namespace NQumir::NAst;

    auto i64 = TestTypes().MakeInteger();
    const auto& left = *TestTypes().MakeStruct({
        {"lk", i64},
        {"lv", i64},
    });
    const auto& right = *TestTypes().MakeStruct({
        {"rk", i64},
        {"rv", i64},
    });

    auto spec = NKernel::BuildJoinKernelSpec(TestTypes(),
        left, right, {{.Left = "lk", .Right = "rk"}}, EJoinType::Inner);

    EXPECT_EQ(spec.Kind, NKernel::EOperatorKernelKind::Binary);
    EXPECT_EQ(spec.OperatorName, "join");
    EXPECT_EQ(spec.JoinType, EJoinType::Inner);
    ASSERT_EQ(spec.InputSchemas.size(), 2u);
    ASSERT_EQ(spec.JoinKeys.size(), 1u);
    EXPECT_EQ(spec.JoinKeys[0].Left.Name, "lk");
    EXPECT_EQ(spec.JoinKeys[0].Left.Index, 0);
    EXPECT_EQ(spec.JoinKeys[0].Right.Name, "rk");
    EXPECT_EQ(spec.JoinKeys[0].Right.Index, 0);
    ASSERT_EQ(spec.Entrypoints.size(), 2u);
    EXPECT_EQ(spec.Entrypoints[0].Name, "join_create");
    EXPECT_EQ(spec.Entrypoints[1].Name, "join_execute");
    ASSERT_EQ(spec.SourceModules.size(), 1u);
    EXPECT_EQ(spec.SourceModules[0], "qumirdb");
}

TEST(KernelSpec, BuildsCrossJoinSpec) {
    using namespace NQumir::NAst;

    auto i64 = TestTypes().MakeInteger();
    const auto& left = *TestTypes().MakeStruct({
        {"lk", i64},
    });
    const auto& right = *TestTypes().MakeStruct({
        {"rv", i64},
    });

    auto spec = NKernel::BuildCrossJoinKernelSpec(TestTypes(), left, right);

    EXPECT_EQ(spec.Kind, NKernel::EOperatorKernelKind::Binary);
    EXPECT_EQ(spec.OperatorName, "cross-join");
    EXPECT_EQ(spec.JoinType, EJoinType::Inner);
    ASSERT_EQ(spec.InputSchemas.size(), 2u);
    EXPECT_TRUE(spec.JoinKeys.empty());
    ASSERT_EQ(spec.Entrypoints.size(), 2u);
    EXPECT_EQ(spec.Entrypoints[0].Name, "cross_join_create");
    EXPECT_EQ(spec.Entrypoints[1].Name, "cross_join_execute");
    ASSERT_EQ(spec.SourceModules.size(), 1u);
    EXPECT_EQ(spec.SourceModules[0], "qumirdb");
}

TEST(KernelSpec, RejectsRegexpReplaceInDirectAggregateAndJoinKernels) {
    using namespace NQumir::NAst;

    auto i64 = TestTypes().MakeInteger();
    const auto& input = *TestTypes().MakeStruct({{"value", i64}});
    auto regex = NQumir::MakeIntrusive<TCallExpr>(
        NQumir::TLocation{},
        NQumir::MakeIntrusive<TIdentExpr>(NQumir::TLocation{}, "regexp_replace"),
        std::vector<TExprPtr>{
            NQumir::MakeIntrusive<TIdentExpr>(NQumir::TLocation{}, "value"),
            NQumir::MakeIntrusive<TStringLiteralExpr>(NQumir::TLocation{}, "x", TestTypes()),
            NQumir::MakeIntrusive<TStringLiteralExpr>(NQumir::TLocation{}, "y", TestTypes()),
        });

    auto expectClearError = [](auto&& build) {
        try {
            build();
            FAIL() << "expected REGEXP_REPLACE rejection";
        } catch (const NQumir::TError& error) {
            EXPECT_NE(
                std::string(error.what()).find("materialize it in a project first"),
                std::string::npos);
        }
    };
    expectClearError([&] {
        NKernel::BuildAggregateKernelSpec(TestTypes(), TestAnnotation(), input, {}, {{
            .Name = "bad",
            .Func = "count",
            .Arg = regex,
        }});
    });
    expectClearError([&] {
        NKernel::BuildJoinKernelSpec(TestTypes(),
            input, input, {}, EJoinType::Inner, regex);
    });
}

TEST(OzFunBuilder, BuildsFunctionDeclaration) {
    using namespace NQumir::NAst;

    auto i64 = TestTypes().MakeInteger();
    auto builder = NKernel::NOz::TFunBuilder("identity")
        .Param("value", i64)
        .Return(i64)
        .Stmt(NKernel::NOz::Return(NKernel::NOz::Ident("value")));
    auto ast = std::move(builder).Build();

    auto fun = TMaybeNode<TFunDecl>(ast);
    ASSERT_TRUE(fun);
    EXPECT_EQ(fun.Cast()->Name, "identity");
    ASSERT_EQ(fun.Cast()->Params.size(), 1u);
    EXPECT_EQ(fun.Cast()->Params[0]->Name, "value");
    EXPECT_EQ(fun.Cast()->Params[0]->Type, i64);
    EXPECT_EQ(fun.Cast()->RetType, i64);
    ASSERT_NE(fun.Cast()->Body(), nullptr);
    ASSERT_EQ(fun.Cast()->Body()->Stmts.size(), 1u);

    auto ret = TMaybeNode<TReturnExpr>(fun.Cast()->Body()->Stmts[0]);
    ASSERT_TRUE(ret);
    auto ident = TMaybeNode<TIdentExpr>(ret.Cast()->Value);
    ASSERT_TRUE(ident);
    EXPECT_EQ(ident.Cast()->Name, "value");
}

TEST(KernelSpec, FixedValueWidthIsTheByteWidthOfOneValue) {
    using namespace NQumir::NAst;
    auto width = [](const TTypePtr& type) { return NKernel::FixedValueWidth(type); };
    EXPECT_EQ(width(TestTypes().MakeInteger(TIntegerType::I8)), 1);
    EXPECT_EQ(width(TestTypes().MakeInteger(TIntegerType::U32)), 4);
    EXPECT_EQ(width(TestTypes().MakeInteger(TIntegerType::I64)), 8);
    EXPECT_EQ(width(TestTypes().MakeInteger(TIntegerType::I128)), 16);
    EXPECT_EQ(width(TestTypes().MakeFloat(TFloatType::F32)), 4);
    EXPECT_EQ(width(TestTypes().MakeFloat(TFloatType::F64)), 8);
    EXPECT_EQ(width(TestTypes().Make<TBoolType>()), 1);
    EXPECT_EQ(width(TestTypes().Make<TStringType>()), 0);
    EXPECT_EQ(width(MakeDecimalType(TestTypes(), {.Precision = 18, .Scale = 2})), 8);
    EXPECT_EQ(width(MakeDecimalType(TestTypes(), {.Precision = 38, .Scale = 2})), 16);
    EXPECT_EQ(width(BinIntStorageType(TestTypes())), 16);
    // Nullability does not change the width.
    EXPECT_EQ(width(MakeNullableType(TestTypes(), TestTypes().MakeFloat(TFloatType::F32))), 4);
    EXPECT_EQ(width(MakeNullableType(TestTypes(), TestTypes().MakeFloat())), 8);
}

namespace {

NQumir::NAst::TExprPtr ParseOz(const std::string& source) {
    std::istringstream input(source);
    NQumir::NAst::NCore::TTokenStream tokens(input);
    NQumir::NAst::NCore::TParser parser(TestTypes());
    auto parsed = parser.Parse(tokens);
    if (!parsed) {
        throw std::runtime_error(parsed.error().ToString());
    }
    return std::move(*parsed);
}

void ReplaceIdent(NQumir::NAst::TExprPtr& node, const std::string& name, const NQumir::NAst::TExprPtr& shared) {
    if (auto ident = NQumir::NAst::TMaybeNode<NQumir::NAst::TIdentExpr>(node); ident && ident.Cast()->Name == name) {
        node = shared;
        return;
    }
    for (auto& child : node->MutableChildren()) {
        if (child) {
            ReplaceIdent(child, name, shared);
        }
    }
}

// `source` with every identifier `name` replaced by the one node `shared`.
NQumir::NAst::TExprPtr Share(
    const std::string& source,
    const std::string& name,
    const NQumir::NAst::TExprPtr& shared)
{
    auto expr = ParseOz(source);
    ReplaceIdent(expr, name, shared);
    return expr;
}

bool ReachesNodeTwice(const NQumir::NAst::TExprPtr& expr, std::unordered_set<const NQumir::NAst::TExpr*>& seen) {
    if (!seen.insert(expr.Get()).second) {
        return true;
    }
    for (const auto& child : expr->Children()) {
        if (child && ReachesNodeTwice(child, seen)) {
            return true;
        }
    }
    return false;
}

// Whether a node is reachable from `expr` along two paths.
bool HasSharedNode(const NQumir::NAst::TExprPtr& expr) {
    std::unordered_set<const NQumir::NAst::TExpr*> seen;
    return ReachesNodeTwice(expr, seen);
}

} // namespace

TEST(CloneExpr, KeepsTheStructure) {
    using namespace NQumir::NAst;
    auto between = Share("(&& (>= x 30) (<= x 60))", "x", ParseOz("(* b 2)"));
    auto cloned = CloneExpr(between);
    auto clone = TMaybeNode<TBinaryExpr>(cloned).Cast();
    const auto& operand = TMaybeNode<TBinaryExpr>(clone->Left()).Cast()->Left();
    EXPECT_EQ(operand, TMaybeNode<TBinaryExpr>(clone->Right()).Cast()->Left());
    EXPECT_NE(operand, TMaybeNode<TBinaryExpr>(TMaybeNode<TBinaryExpr>(between).Cast()->Left()).Cast()->Left());
    // Equal subtrees that are separate nodes stay separate.
    EXPECT_FALSE(HasSharedNode(CloneExpr(ParseOz("(&& (>= (* b 2) 30) (<= (* b 2) 60))"))));
}

int main(int argc, char** argv) {
    ::testing::InitGoogleTest(&argc, argv);
    return RUN_ALL_TESTS();
}
