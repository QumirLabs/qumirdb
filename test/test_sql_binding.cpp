#include "mock_source.h"
#include "sql_plan.h"
#include "test_types.h"
#include "test_util.h"

#include <qdb/catalog/external_module.h>
#include <qdb/io/parquet/source.h>
#include <qdb/plan/build.h>
#include <qdb/plan/clone_expr.h>
#include <qdb/plan/passes/const_fold.h>
#include <qdb/plan/passes/unbound_vars.h>
#include <qdb/plan/ops/aggregate.h>
#include <qdb/plan/ops/source.h>
#include <qdb/plan/ops/project.h>
#include <qdb/plan/ops/sort.h>
#include <qdb/plan/pipeline.h>
#include <qdb/sql/parser.h>

#include <qumir/parser/type.h>

#include <arrow/api.h>
#include <gtest/gtest.h>

#include <sstream>
#include <stdexcept>
#include <string>
#include <utility>

using namespace NQdb;

namespace {

std::expected<TOperatorPtr, NQumir::TError> Build(
    std::string_view text,
    TMockSource& source,
    const NKernel::TAnnotationContext& annotation = TestAnnotation())
{
    std::istringstream input{std::string(text)};
    NSql::TTokenStream tokens(input);
    NSql::TParser parser(TestTypes(), DefaultMaxNesting);
    auto query = parser.Parse(tokens);
    if (!query) {
        return std::unexpected(query.error());
    }
    TConstFolder folder(TestTypes(), annotation);
    return BuildPlan(TestTypes(), annotation, folder, *query, [&](NQumir::NAst::TTypeFactory& types, std::string_view name)
        -> std::expected<TOperatorPtr, NQumir::TError>
    {
        return NQumir::MakeIntrusive<TSourceOperator>(types, Borrow(source), std::string(name));
    });
}

// The WHERE condition of `SELECT * FROM t WHERE <condition>`, as the parser builds it.
NQumir::NAst::TExprPtr ParseCondition(const std::string& condition)
{
    std::istringstream input("SELECT * FROM t WHERE " + condition);
    NSql::TTokenStream tokens(input);
    auto parsed = NSql::TParser(TestTypes(), DefaultMaxNesting).Parse(tokens);
    if (!parsed) {
        throw std::runtime_error(parsed.error().ToString());
    }
    auto* query = NSql::TMaybeNode<NSql::TSqlQuery>(*parsed).Cast();
    return NSql::TMaybeNode<NSql::TSqlSelect>(query->Body()).Cast()->Where();
}

} // namespace

TEST(SqlBinding, EquivalentQualifiedExpressionsBindToTheSelectedOutput) {
    TMockSource source(std::vector<std::string>{"x", "y"});
    for (const auto* sql : {
        "SELECT DISTINCT x FROM t ORDER BY t.x",
        "SELECT DISTINCT t.x FROM t ORDER BY x",
        "SELECT DISTINCT sum(x) AS s FROM t ORDER BY sum(t.x)",
        "SELECT DISTINCT sum(t.x) AS s FROM t ORDER BY sum(x)",
        "SELECT sum(x) + 1 AS s FROM t ORDER BY sum(t.x) + 1",
    }) {
        SCOPED_TRACE(sql);
        auto plan = Build(sql, source);
        ASSERT_TRUE(plan) << plan.error().ToString();
        auto sort = TMaybeOp<TSortOperator>(*plan);
        ASSERT_TRUE(sort);
        ASSERT_EQ(sort.Cast()->Keys().size(), 1);
        EXPECT_EQ(sort.Cast()->Keys()[0].Column, (*plan)->OutputColumns()->Fields[0].first);
    }
}

TEST(SqlBinding, AggregatesBindAfterInputSchemasAreResolved) {
    TMockSource source(std::vector<std::string>{"x", "y", "sum_0", "arg_0", "__group__"});
    for (const auto* sql : {
        "SELECT stddev_samp(t.x) FROM t",
        "SELECT stddev_samp(d.a) FROM (SELECT x + 1 AS a FROM t) d",
        "SELECT sum(d.x) FROM (SELECT DISTINCT x, y AS sum_0 FROM t) d",
        "SELECT sum(t.x) FROM t JOIN u ON t.x = u.x",
        "SELECT x + 1 AS sum_0, sum(y) FROM (SELECT x, y FROM t) d GROUP BY sum_0",
        "SELECT sum(x * y), sum(arg_0), sum(__group__) FROM t",
        "SELECT sum(__group__) FROM (SELECT x AS __group__ FROM t)",
        "SELECT sum(x) + 1 FROM t HAVING sum(x) + 1 > 0 ORDER BY sum(t.x) + 1",
        "WITH c AS (SELECT a.* FROM t AS a) "
        "SELECT t.x, (SELECT max(c.y) FROM c WHERE c.x = t.x) AS m FROM t",
    }) {
        SCOPED_TRACE(sql);
        auto plan = Build(sql, source);
        ASSERT_TRUE(plan) << plan.error().ToString();
        const auto check = [&](const auto& self, const TOperatorPtr& node) -> void {
            const auto schema = node->OutputColumns();
            ASSERT_TRUE(schema);
            std::unordered_set<std::string> names;
            for (const auto& [name, type] : schema->Fields) {
                EXPECT_TRUE(type) << name;
                EXPECT_TRUE(names.insert(name).second) << name;
            }
            if (auto project = TMaybeOp<TProjectOperator>(node)) {
                std::unordered_set<std::string> available;
                for (const auto& [name, _] : project.Cast()->Input()->OutputColumns()->Fields) {
                    available.insert(name);
                }
                for (const auto& spec : project.Cast()->Projections()) {
                    for (const auto& name : FindUnboundVars(spec.Expression)) {
                        EXPECT_TRUE(available.contains(name)) << name;
                    }
                }
            }
            for (const auto& child : node->Inputs()) {
                self(self, child);
            }
        };
        check(check, *plan);
    }
}

TEST(SqlBinding, TableCannotBringInAnInternalName) {
    arrow::Int64Builder ints;
    ASSERT_TRUE(ints.AppendValues({1, 2}).ok());
    auto values = ints.Finish().ValueOrDie();
    TTempDir dir;
    const auto path = (dir.Path() / "t.parquet").string();
    WriteParquet(path, arrow::RecordBatch::Make(
        arrow::schema({arrow::field("a", arrow::int64()), arrow::field(InternalRowIdColumnName, arrow::int64())}),
        2, {values, values}));
    TParquetFile file(path);
    auto plan = TryBuildSqlPlan("SELECT a FROM t", file);
    ASSERT_FALSE(plan);
    EXPECT_EQ(std::string(plan.error().what()), "table 't': the name of column 2 contains the control character U+0001");
}

TEST(SqlBinding, SubqueryWidthsUseResolvedDistinctOutputs) {
    TMockSource source(std::vector<std::string>{"x", "y"});
    for (const auto* sql : {
        "SELECT x FROM t WHERE x IN (SELECT DISTINCT y FROM u)",
        "SELECT (SELECT DISTINCT y FROM u LIMIT 1) FROM t",
        "SELECT (SELECT max(x) FROM (SELECT x FROM u) d WHERE x > 0) FROM t",
        "SELECT (SELECT max(a) FROM (SELECT x AS a FROM u) d WHERE a > 0) FROM t",
        "SELECT (SELECT max(a) FROM (SELECT x FROM u) d(a) WHERE a > 0) FROM t",
        "SELECT x FROM t WHERE x > 0 OR x IN (SELECT DISTINCT y FROM u)",
    }) {
        SCOPED_TRACE(sql);
        auto plan = Build(sql, source);
        ASSERT_TRUE(plan) << plan.error().ToString();
        EXPECT_EQ((*plan)->OutputColumns()->Fields.size(), 1);
    }
}

TEST(SqlBinding, RepeatedLabelsSortByInputExpression) {
    auto i64 = TestTypes().MakeInteger();
    TMockSource source(TMockColumns{}, {{"x", i64}, {"y", i64}});
    auto plan = Build("SELECT x AS a, y AS a FROM t ORDER BY y", source);
    ASSERT_TRUE(plan) << plan.error().ToString();
    ApplyPlanPasses(TestTypes(), *plan, {.Annotation = TestAnnotation()});
    auto output = TMaybeOp<TProjectOperator>(*plan);
    ASSERT_TRUE(output);
    auto sorted = output.Cast()->Input();
    while (auto project = TMaybeOp<TProjectOperator>(sorted)) {
        sorted = project.Cast()->Input();
    }
    auto sort = TMaybeOp<TSortOperator>(sorted);
    ASSERT_TRUE(sort);
    std::unordered_set<std::string> names;
    for (const auto& [name, _] : sort.Cast()->Input()->OutputColumns()->Fields) {
        EXPECT_TRUE(names.insert(name).second) << name;
    }
    ASSERT_EQ(sort.Cast()->Keys().size(), 1);
    EXPECT_TRUE(names.contains(sort.Cast()->Keys()[0].Column)) << sort.Cast()->Keys()[0].Column;
    ASSERT_EQ(output.Cast()->Projections().size(), 2);
    EXPECT_EQ(output.Cast()->Projections()[0].Name, "a");
    EXPECT_EQ(output.Cast()->Projections()[1].Name, "a");
}

TEST(SqlPositions, StructItemsCountTheirFields) {
    TExternalModuleCatalog catalog;
    std::istringstream definitions(
        "CREATE MODULE m LANGUAGE rust AS $$$$;"
        "CREATE FUNCTION pair(DOUBLE) RETURNS (DOUBLE, DOUBLE) "
        "SET MODULE TO m SET SYMBOL TO pair;");
    NSql::TTokenStream tokens(definitions);
    NSql::TParser parser(TestTypes(), DefaultMaxNesting);
    auto statements = parser.ParseAll(tokens);
    ASSERT_TRUE(statements) << statements.error().ToString();
    ASSERT_TRUE(catalog.Apply(TestTypes(), *NSql::TMaybeNode<NSql::TSqlExternalModule>((*statements)[0]).Cast()));
    ASSERT_TRUE(catalog.Apply(*NSql::TMaybeNode<NSql::TSqlExternalFunction>((*statements)[1]).Cast()));
    const auto annotation = NKernel::MakeAnnotationContext(
        TestTypes(), TestModuleBase(), catalog.Snapshot(SharedTestTypes()), DefaultMaxNesting);
    auto f64 = TestTypes().MakeFloat();
    TMockSource source(TMockColumns{}, {{"x", f64}, {"y", f64}});

    // ORDER BY reads the typed outputs, a struct item's fields included.
    for (const auto& [sql, expected] : std::vector<std::pair<const char*, std::vector<std::string>>>{
        {"SELECT pair(x), x + 1.0 AS z FROM t ORDER BY 2 DESC, 3", {"col1", "z"}},
        {"SELECT DISTINCT pair(x) AS (p, q), x + 1.0 FROM t ORDER BY 3 DESC", {"col2"}},
    }) {
        SCOPED_TRACE(sql);
        auto plan = Build(sql, source, annotation);
        ASSERT_TRUE(plan) << plan.error().ToString();
        auto sort = TMaybeOp<TSortOperator>(*plan);
        ASSERT_TRUE(sort);
        std::vector<std::string> keys;
        for (const auto& key : sort.Cast()->Keys()) {
            keys.push_back(key.Column);
        }
        EXPECT_EQ(keys, expected);
    }

    // GROUP BY counts positions before the aggregate the projection reads exists,
    // so it types each item over the input columns and the aggregate columns.
    for (const auto& [sql, keys] : std::vector<std::pair<const char*, std::vector<std::string>>>{
        {"SELECT pair(x), y, count(*) FROM t GROUP BY x, 3", {"t.x", "t.y"}},
        {"SELECT pair(x) AS (p, q), x + 1.0 AS z, count(*) FROM t GROUP BY x, 3", {"t.x", "gb_0"}},
        {"SELECT pair(sum(x)), y, count(*) FROM t GROUP BY 3", {"t.y"}},
        {"SELECT CASE WHEN x > 0.0 THEN pair(x) ELSE pair(y) END, y FROM t GROUP BY x, 3", {"t.x", "t.y"}},
        {"SELECT x, pair(x), count(*) FROM t GROUP BY 1", {"t.x"}},
    }) {
        SCOPED_TRACE(sql);
        auto plan = Build(sql, source, annotation);
        ASSERT_TRUE(plan) << plan.error().ToString();
        auto project = TMaybeOp<TProjectOperator>(*plan);
        ASSERT_TRUE(project);
        auto aggregate = TMaybeOp<TAggregateOperator>(project.Cast()->Input());
        ASSERT_TRUE(aggregate);
        EXPECT_EQ(aggregate.Cast()->GroupKeys(), keys);
    }
    auto aliased = Build(
        "SELECT pair(sum(sum(x)) OVER (ORDER BY y)) AS (p, q), y FROM t GROUP BY 3", source, annotation);
    EXPECT_TRUE(aliased) << aliased.error().ToString();
}

TEST(SqlBinding, FloatTypeNamesFollowPostgreSql) {
    using NQumir::NAst::TFloatType;
    TMockSource source(std::vector<std::string>{"x"});
    for (const auto& [name, kind] : std::vector<std::pair<const char*, TFloatType::EKind>>{
        {"REAL", TFloatType::F32}, {"real", TFloatType::F32}, {"FLOAT4", TFloatType::F32},
        {"FLOAT(1)", TFloatType::F32}, {"FLOAT(24)", TFloatType::F32},
        {"FLOAT", TFloatType::F64}, {"FLOAT(25)", TFloatType::F64}, {"FLOAT(53)", TFloatType::F64},
        {"FLOAT8", TFloatType::F64}, {"DOUBLE", TFloatType::F64},
        {"DOUBLE PRECISION", TFloatType::F64}, {"double precision", TFloatType::F64},
    }) {
        const std::string sql = std::string("SELECT CAST(x AS ") + name + ") AS a, x FROM t";
        SCOPED_TRACE(sql);
        auto plan = Build(sql, source);
        ASSERT_TRUE(plan) << plan.error().ToString();
        auto project = TMaybeOp<TProjectOperator>(*plan);
        ASSERT_TRUE(project);
        auto cast = NQumir::NAst::TMaybeNode<NQumir::NAst::TCastExpr>(project.Cast()->Projections()[0].Expression);
        ASSERT_TRUE(cast);
        auto type = NQumir::NAst::TMaybeType<TFloatType>(cast.Cast()->Type);
        ASSERT_TRUE(type);
        EXPECT_EQ(type.Cast()->Width, kind);
    }
    for (const auto* sql : {
        "SELECT CAST(x AS FLOAT(0)) FROM t", "SELECT CAST(x AS FLOAT(54)) FROM t",
        "SELECT CAST(x AS FLOAT(p)) FROM t",
    }) {
        SCOPED_TRACE(sql);
        EXPECT_FALSE(Build(sql, source));
    }
}

TEST(SqlBinding, UnsupportedSourceColumnTypeNamesTheColumn) {
    arrow::Int64Builder ints;
    ASSERT_TRUE(ints.Append(1).ok());
    auto listType = arrow::list(arrow::int64());
    arrow::ListBuilder lists(arrow::default_memory_pool(), std::make_shared<arrow::Int64Builder>(), listType);
    ASSERT_TRUE(lists.Append().ok());
    ASSERT_TRUE(static_cast<arrow::Int64Builder*>(lists.value_builder())->Append(1).ok());
    TTempDir dir;
    const auto path = (dir.Path() / "t.parquet").string();
    WriteParquet(path, arrow::RecordBatch::Make(
        arrow::schema({arrow::field("a", arrow::int64()), arrow::field("l", listType)}), 1,
        {ints.Finish().ValueOrDie(), lists.Finish().ValueOrDie()}));
    TParquetFile file(path);
    for (const auto* sql : {
        "SELECT a, l FROM t", "SELECT * FROM t", "SELECT a FROM t WHERE l IS NULL",
        "SELECT a FROM t GROUP BY a, l", "SELECT a FROM t ORDER BY l",
        "SELECT x.a FROM t AS x JOIN t AS y USING (l)",
    }) {
        SCOPED_TRACE(sql);
        auto plan = TryBuildSqlPlan(sql, file);
        ASSERT_FALSE(plan);
        EXPECT_EQ(std::string(plan.error().what()), "column \"l\" has unsupported type LIST");
    }
    EXPECT_TRUE(TryBuildSqlPlan("SELECT a FROM t", file));
}

// An INT96 timestamp is refused, not converted to microseconds with Arrow's inexact rules.
TEST(SqlBinding, Int96TimestampIsUnsupported) {
    arrow::TimestampBuilder stamps(arrow::timestamp(arrow::TimeUnit::NANO), arrow::default_memory_pool());
    ASSERT_TRUE(stamps.Append(1000).ok());
    auto table = arrow::Table::Make(arrow::schema({arrow::field("s", arrow::timestamp(arrow::TimeUnit::NANO))}),
        {stamps.Finish().ValueOrDie()});
    TTempDir dir;
    const auto path = (dir.Path() / "t.parquet").string();
    auto output = arrow::io::FileOutputStream::Open(path).ValueOrDie();
    ASSERT_TRUE(parquet::arrow::WriteTable(*table, arrow::default_memory_pool(), output, 1024,
        parquet::default_writer_properties(),
        parquet::ArrowWriterProperties::Builder().enable_deprecated_int96_timestamps()->build()).ok());
    ASSERT_TRUE(output->Close().ok());
    TParquetFile file(path);
    auto plan = TryBuildSqlPlan("SELECT s FROM t", file);
    ASSERT_FALSE(plan);
    EXPECT_EQ(std::string(plan.error().what()), "column \"s\" has unsupported type INT96");
}

TEST(CloneExpr, KeepsTheSharedOperandOfBetween) {
    using namespace NQumir::NAst;
    // The parser builds (&& (<= 30 x) (<= x 60)) with one node x.
    auto uses = [](const TExprPtr& between) {
        auto both = TMaybeNode<TBinaryExpr>(between).Cast();
        return std::pair{
            TMaybeNode<TBinaryExpr>(both->Left()).Cast()->Right(),
            TMaybeNode<TBinaryExpr>(both->Right()).Cast()->Left()};
    };
    auto source = ParseCondition("b * 2 BETWEEN 30 AND 60");
    auto [low, high] = uses(CloneExpr(source));
    EXPECT_EQ(low, high);
    EXPECT_NE(low, uses(source).first);
    // Equal subtrees that are separate nodes stay separate.
    auto [first, second] = uses(CloneExpr(ParseCondition("30 <= b * 2 AND b * 2 <= 60")));
    EXPECT_NE(first, second);
}

int main(int argc, char** argv) {
    ::testing::InitGoogleTest(&argc, argv);
    return RUN_ALL_TESTS();
}
