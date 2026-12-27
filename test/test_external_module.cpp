#include <gtest/gtest.h>

#include "mock_source.h"
#include "plan_runner.h"
#include "test_types.h"

#include <qdb/catalog/external_module.h>
#include <qdb/plan/build.h>
#include <qdb/plan/ops/sort.h>
#include <qdb/plan/ops/source.h>
#include <qdb/plan/passes/const_fold.h>
#include <qdb/plan/pipeline.h>
#include <qdb/plan/types/nullable.h>
#include <qdb/sql/parser.h>

#include <qumir/codegen/llvm/llvm_initializer.h>
#include <qumir/parser/type.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <memory>
#include <sstream>
#include <stdexcept>
#include <string>
#include <vector>

using namespace NQdb;
using namespace NQdb::NSql;
using namespace NQumir::NAst;

namespace {

std::vector<TSqlNodePtr> ParseAll(const std::string& sql) {
    std::istringstream in(sql);
    TTokenStream tokens(in);
    TParser parser(TestTypes(), DefaultMaxNesting);
    auto parsed = parser.ParseAll(tokens);
    if (!parsed) {
        throw std::runtime_error(parsed.error().ToString());
    }
    return std::move(*parsed);
}

void ApplyDefinitions(
    TExternalModuleCatalog& catalog,
    const std::vector<TSqlNodePtr>& statements)
{
    for (const auto& statement : statements) {
        if (auto module = NQdb::NSql::TMaybeNode<TSqlExternalModule>(statement)) {
            auto result = catalog.Apply(TestTypes(), *module.Cast());
            ASSERT_TRUE(result) << result.error().ToString();
        } else if (auto function =
                NQdb::NSql::TMaybeNode<TSqlExternalFunction>(statement)) {
            auto result = catalog.Apply(*function.Cast());
            ASSERT_TRUE(result) << result.error().ToString();
        }
    }
}

} // namespace

TEST(ExternalModuleCatalog, CreateIsLazyAndReplaceKeepsFunctions) {
    TExternalModuleCatalog catalog;
    auto first = ParseAll(
        "CREATE MODULE orbital LANGUAGE rust AS $$not valid rust$$;"
        "CREATE FUNCTION distance(DOUBLE) RETURNS DOUBLE "
        "SET MODULE TO orbital;");
    ApplyDefinitions(catalog, first);

    auto replacement = ParseAll(
        "CREATE OR REPLACE MODULE orbital LANGUAGE rust AS $$also deferred$$;");
    ApplyDefinitions(catalog, replacement);

    auto resolved = catalog.Snapshot(SharedTestTypes())->ResolveReturnType(
        "distance", {TestTypes().MakeFloat()});
    ASSERT_TRUE(resolved) << resolved.error().ToString();
    ASSERT_TRUE(*resolved);
    EXPECT_TRUE(TMaybeType<TFloatType>(**resolved));
}

TEST(ExternalModuleCatalog, RustFailureIsDeferredUntilModuleIsUsed) {
    TExternalModuleCatalog catalog;
    auto statements = ParseAll(
        "CREATE MODULE broken LANGUAGE rust AS $$not valid rust$$;"
        "CREATE FUNCTION broken_fn(DOUBLE) RETURNS DOUBLE "
        "SET MODULE TO broken SET SYMBOL TO broken_fn;");
    ApplyDefinitions(catalog, statements);

    NQumir::TLocation location{};
    auto call = NQumir::MakeIntrusive<TCallExpr>(
        location,
        NQumir::MakeIntrusive<TIdentExpr>(location, "broken_fn"),
        std::vector<TExprPtr>{NQumir::MakeIntrusive<TNumberExpr>(location, 1.0, TestTypes())});
    auto ast = NQumir::MakeIntrusive<TBlockExpr>(
        location, std::vector<TExprPtr>{call});
    auto composed = catalog.Snapshot(SharedTestTypes())->ComposeReferenced(ast);
    ASSERT_FALSE(composed);
    EXPECT_NE(composed.error().ToString().find("external module `broken'"),
        std::string::npos);
}

TEST(ExternalModuleCatalog, FunctionsAreOverloadedByArgumentTypes) {
    TExternalModuleCatalog catalog;
    auto statements = ParseAll(
        "CREATE MODULE math LANGUAGE rust AS $$$$;"
        "CREATE FUNCTION convert(DOUBLE) RETURNS DOUBLE "
        "SET MODULE TO math SET SYMBOL TO convert_f64;"
        "CREATE FUNCTION convert(INT) RETURNS INT "
        "SET MODULE TO math SET SYMBOL TO convert_i32;");
    ApplyDefinitions(catalog, statements);

    auto snapshot = catalog.Snapshot(SharedTestTypes());
    auto floating = snapshot->ResolveReturnType(
        "convert", {TestTypes().MakeFloat()});
    auto integer = snapshot->ResolveReturnType(
        "convert", {TestTypes().MakeInteger(TIntegerType::I32)});
    ASSERT_TRUE(floating);
    ASSERT_TRUE(integer);
    ASSERT_TRUE(*floating);
    ASSERT_TRUE(*integer);
    EXPECT_TRUE(TMaybeType<TFloatType>(**floating));
    EXPECT_TRUE(TMaybeType<TIntegerType>(**integer));

    auto duplicate = ParseAll(
        "CREATE FUNCTION convert(INT) RETURNS INT "
        "SET MODULE TO math SET SYMBOL TO another_symbol;");
    auto node = NQdb::NSql::TMaybeNode<TSqlExternalFunction>(duplicate.front());
    ASSERT_TRUE(node);
    EXPECT_FALSE(catalog.Apply(*node.Cast()));
}

TEST(ExternalModuleCatalog, RustFunctionRunsThroughSqlPlan) {
    NQumir::NCodeGen::TLLVMInitializer llvmInit;
    TExternalModuleCatalog catalog;
    auto statements = ParseAll(
        "CREATE MODULE orbital LANGUAGE rust AS $$\n"
        "#[repr(C)]\n"
        "pub struct OrbitVector { pub x: f64, pub y: f64, pub z: f64 }\n"
        "static mut VECTOR_CALLS: u64 = 0;\n"
        "#[no_mangle]\n"
        "pub extern \"C\" fn orbit_distance(x: f64, y: f64) -> f64 { x + y }\n"
        "#[no_mangle]\n"
        "pub extern \"C\" fn orbit_vector(x: f64) -> OrbitVector {\n"
        "    unsafe {\n"
        "        VECTOR_CALLS = VECTOR_CALLS.wrapping_add(1);\n"
        "        let value = x + VECTOR_CALLS as f64;\n"
        "        OrbitVector { x: value, y: value, z: value }\n"
        "    }\n"
        "}\n"
        "$$;"
        "CREATE FUNCTION orbit_distance(DOUBLE, DOUBLE) RETURNS DOUBLE "
        "SET MODULE TO orbital SET SYMBOL TO orbit_distance;"
        "CREATE FUNCTION orbit_vector(DOUBLE) RETURNS (DOUBLE, DOUBLE, DOUBLE) "
        "SET MODULE TO orbital SET SYMBOL TO orbit_vector;"
        "SELECT orbit_distance(x, 2) AS distance, "
        "orbit_vector(x) AS (vector_x, vector_y, vector_z), x + 0.0 "
        "FROM points ORDER BY x + 0.0 DESC, vector_y;");
    ApplyDefinitions(catalog, {statements[0], statements[1], statements[2]});

    NQumir::TLocation location{};
    auto probe = NQumir::MakeIntrusive<TBlockExpr>(
        location,
        std::vector<TExprPtr>{NQumir::MakeIntrusive<TCallExpr>(
            location,
            NQumir::MakeIntrusive<TIdentExpr>(location, "orbit_distance"),
            std::vector<TExprPtr>{
                NQumir::MakeIntrusive<TNumberExpr>(location, 1.0, TestTypes()),
                NQumir::MakeIntrusive<TNumberExpr>(location, 2.0, TestTypes())})});
    auto firstComposition = catalog.Snapshot(SharedTestTypes())->ComposeReferenced(probe);
    ASSERT_TRUE(firstComposition) << firstComposition.error().ToString();
    ASSERT_TRUE(*firstComposition);
    EXPECT_EQ(probe->Stmts.size(), 1);
    auto secondComposition = catalog.Snapshot(SharedTestTypes())->ComposeReferenced(probe);
    ASSERT_TRUE(secondComposition) << secondComposition.error().ToString();
    ASSERT_TRUE(*secondComposition);
    EXPECT_EQ(probe->Stmts.size(), 1);

    std::array<double, 2> values{40.0, 10.5};
    std::array<TColumn, 1> columns{
        TColumn{.Data = reinterpret_cast<char*>(values.data())},
    };
    TRowSet batch{
        .ColumnCount = 1,
        .RowCount = 2,
        .Columns = columns.data(),
        .RefCount = 1,
    };
    TMockSource source(
        {"x"}, {TestTypes().MakeFloat()}, {batch});
    auto snapshot = catalog.Snapshot(SharedTestTypes());
    auto annotation = NKernel::MakeAnnotationContext(TestTypes(), TestModuleBase(), snapshot, DefaultMaxNesting);
    TConstFolder folder(TestTypes(), annotation);
    auto plan = BuildPlan(TestTypes(), annotation, folder, statements[3], [&](NQumir::NAst::TTypeFactory& types, std::string_view table)
        -> std::expected<TOperatorPtr, NQumir::TError>
    {
        if (table != "points") {
            return std::unexpected(NQumir::TError("unknown test table"));
        }
        return NQumir::MakeIntrusive<TSourceOperator>(types, Borrow(source), std::string(table));
    });
    ASSERT_TRUE(plan) << plan.error().ToString();

    auto sort = TMaybeOp<TSortOperator>(*plan);
    ASSERT_TRUE(sort);
    ASSERT_EQ(sort.Cast()->Keys().size(), 2);
    EXPECT_EQ(sort.Cast()->Keys()[0].Column, "col4");
    EXPECT_EQ(sort.Cast()->Keys()[1].Column, "vector_y");

    AnnotateTypes(TestTypes(), *plan, annotation);
    EXPECT_EQ(sort.Cast()->Keys()[0].Column, "col4");
    EXPECT_EQ(sort.Cast()->Keys()[1].Column, "vector_y");
    ASSERT_TRUE(annotation.Resolver);
    auto resolvedWithCoercion = snapshot->ResolveReturnType(
        "orbit_distance",
        {
            TestTypes().MakeFloat(),
            TestTypes().MakeInteger(TIntegerType::I64),
        });
    ASSERT_TRUE(resolvedWithCoercion) << resolvedWithCoercion.error().ToString();
    ASSERT_TRUE(*resolvedWithCoercion);
    EXPECT_TRUE(TMaybeType<TFloatType>(**resolvedWithCoercion));
    auto* resolver = annotation.Resolver.get();
    AnnotateTypes(TestTypes(), *plan, annotation);
    EXPECT_EQ(annotation.Resolver.get(), resolver);
    ApplyPlanPasses(TestTypes(), *plan, {
        .EnableCbo = false,
        .Annotation = annotation,
    });
    auto* outputType = static_cast<const TStructType*>((*plan)->OutputColumns());
    ASSERT_TRUE(outputType);
    ASSERT_EQ(outputType->Fields.size(), 5);
    EXPECT_EQ(outputType->Fields[0].first, "distance");
    EXPECT_EQ(outputType->Fields[1].first, "vector_x");
    EXPECT_EQ(outputType->Fields[2].first, "vector_y");
    EXPECT_EQ(outputType->Fields[3].first, "vector_z");
    EXPECT_EQ(outputType->Fields[4].first, "col4");
    auto runtime = RunPlan(*plan, {}, &annotation);

    TRowSet output{};
    ASSERT_TRUE(runtime->Next(output));
    ASSERT_EQ(output.RowCount, 2);
    ASSERT_EQ(output.ColumnCount, 5);
    const auto* distance = reinterpret_cast<const double*>(output.Columns[0].Data);
    EXPECT_DOUBLE_EQ(distance[0], 42.0);
    EXPECT_DOUBLE_EQ(distance[1], 12.5);
    for (int column = 1; column < 4; ++column) {
        const auto* value = reinterpret_cast<const double*>(output.Columns[column].Data);
        EXPECT_DOUBLE_EQ(value[0], 41.0);
        EXPECT_DOUBLE_EQ(value[1], 12.5);
    }
    const auto* ordered = reinterpret_cast<const double*>(output.Columns[4].Data);
    EXPECT_DOUBLE_EQ(ordered[0], 40.0);
    EXPECT_DOUBLE_EQ(ordered[1], 10.5);
    Release(&output);
    EXPECT_FALSE(runtime->Next(output));
}

TEST(ExternalModuleCatalog, DerivedTableQualifiesStructAliasGroup) {
    NQumir::NCodeGen::TLLVMInitializer llvmInit;
    TExternalModuleCatalog catalog;
    auto statements = ParseAll(
        "CREATE MODULE orbital LANGUAGE rust AS $$\n"
        "#[repr(C)]\n"
        "pub struct OrbitVector { pub x: f64, pub y: f64, pub z: f64 }\n"
        "#[no_mangle]\n"
        "pub extern \"C\" fn orbit_vector(x: f64) -> OrbitVector {\n"
        "    OrbitVector { x, y: 2.0 * x, z: 3.0 * x }\n"
        "}\n"
        "$$;"
        "CREATE FUNCTION orbit_vector(DOUBLE) RETURNS (DOUBLE, DOUBLE, DOUBLE) "
        "SET MODULE TO orbital SET SYMBOL TO orbit_vector;"
        "SELECT d.vector_z, d.x FROM (SELECT x, orbit_vector(x) "
        "AS (vector_x, vector_y, vector_z) FROM points) d;"
        "SELECT d.vector_y FROM (SELECT DISTINCT orbit_vector(x) "
        "AS (vector_x, vector_y, vector_z) FROM points) d;");
    ApplyDefinitions(catalog, {statements[0], statements[1]});
    auto snapshot = catalog.Snapshot(SharedTestTypes());
    auto annotation = NKernel::MakeAnnotationContext(TestTypes(), TestModuleBase(), snapshot, DefaultMaxNesting);

    // Runs a query over points(x) = {1, 2, 1} and returns its rows sorted.
    auto run = [&](const TSqlNodePtr& statement) {
        std::vector<std::vector<double>> rows;
        std::array<double, 3> values{1.0, 2.0, 1.0};
        std::array<TColumn, 1> columns{
            TColumn{.Data = reinterpret_cast<char*>(values.data())},
        };
        TRowSet batch{
            .ColumnCount = 1,
            .RowCount = 3,
            .Columns = columns.data(),
            .RefCount = 1,
        };
        TMockSource source(
            {"x"}, {TestTypes().MakeFloat()}, {batch});
        TConstFolder folder(TestTypes(), annotation);
        auto plan = BuildPlan(TestTypes(), annotation, folder, statement, [&](NQumir::NAst::TTypeFactory& types, std::string_view table)
            -> std::expected<TOperatorPtr, NQumir::TError>
        {
            return NQumir::MakeIntrusive<TSourceOperator>(types, Borrow(source), std::string(table));
        });
        if (!plan) {
            ADD_FAILURE() << plan.error().ToString();
            return rows;
        }
        ApplyPlanPasses(TestTypes(), *plan, {
            .EnableCbo = false,
            .Annotation = annotation,
        });
        auto runtime = RunPlan(*plan, {}, &annotation);
        TRowSet output{};
        while (runtime->Next(output)) {
            for (int64_t row = 0; row < output.RowCount; ++row) {
                if (output.Selection && !output.Selection[row]) {
                    continue;
                }
                auto& cells = rows.emplace_back();
                for (int64_t column = 0; column < output.ColumnCount; ++column) {
                    cells.push_back(
                        reinterpret_cast<const double*>(output.Columns[column].Data)[row]);
                }
            }
            Release(&output);
        }
        std::ranges::sort(rows);
        return rows;
    };

    EXPECT_EQ(run(statements[2]),
        (std::vector<std::vector<double>>{{3.0, 1.0}, {3.0, 1.0}, {6.0, 2.0}}));
    EXPECT_EQ(run(statements[3]), (std::vector<std::vector<double>>{{2.0}, {4.0}}));
}

TEST(ExternalModuleCatalog, KumirFunctionsAreExportedAndRunWithoutCreateFunction) {
    NQumir::NCodeGen::TLLVMInitializer llvmInit;
    TExternalModuleCatalog catalog;
    auto statements = ParseAll(
        "CREATE MODULE math LANGUAGE kumir AS $$\n"
        "алг вещ kumir_abs(вещ x)\n"
        "нач\n"
        "    знач := sqrt(x ** 2)\n"
        "кон\n"
        "$$;"
        "SELECT kumir_abs(x) AS value FROM points;");
    ApplyDefinitions(catalog, {statements[0]});

    auto snapshot = catalog.Snapshot(SharedTestTypes());
    auto returnType = snapshot->ResolveReturnType(
        "kumir_abs", {TestTypes().MakeFloat()});
    ASSERT_TRUE(returnType) << returnType.error().ToString();
    ASSERT_TRUE(*returnType);
    EXPECT_TRUE(TMaybeType<TFloatType>(**returnType));

    std::array<double, 1> values{-3.0};
    std::array<TColumn, 1> columns{
        TColumn{.Data = reinterpret_cast<char*>(values.data())},
    };
    TRowSet batch{
        .ColumnCount = 1,
        .RowCount = 1,
        .Columns = columns.data(),
        .RefCount = 1,
    };
    TMockSource source(
        {"x"}, {TestTypes().MakeFloat()}, {batch});
    auto annotation = NKernel::MakeAnnotationContext(TestTypes(), TestModuleBase(), snapshot, DefaultMaxNesting);
    TConstFolder folder(TestTypes(), annotation);
    auto plan = BuildPlan(TestTypes(), annotation, folder, statements[1], [&](NQumir::NAst::TTypeFactory& types, std::string_view table)
        -> std::expected<TOperatorPtr, NQumir::TError>
    {
        if (table != "points") {
            return std::unexpected(NQumir::TError("unknown test table"));
        }
        return NQumir::MakeIntrusive<TSourceOperator>(types, Borrow(source), std::string(table));
    });
    ASSERT_TRUE(plan) << plan.error().ToString();

    AnnotateTypes(TestTypes(), *plan, annotation);
    ApplyPlanPasses(TestTypes(), *plan, {
        .EnableCbo = false,
        .Annotation = annotation,
    });
    auto runtime = RunPlan(*plan, {}, &annotation);

    TRowSet output{};
    ASSERT_TRUE(runtime->Next(output));
    ASSERT_EQ(output.RowCount, 1);
    ASSERT_EQ(output.ColumnCount, 1);
    const auto* result = reinterpret_cast<const double*>(output.Columns[0].Data);
    EXPECT_DOUBLE_EQ(result[0], 3.0);
    Release(&output);
    EXPECT_FALSE(runtime->Next(output));
}

TEST(ExternalModuleCatalog, OzlangFunctionsAreExportedAndRunWithoutCreateFunction) {
    NQumir::NCodeGen::TLLVMInitializer llvmInit;
    TExternalModuleCatalog catalog;
    auto statements = ParseAll(
        "CREATE MODULE math LANGUAGE ozlang AS $$\n"
        "(block\n"
        "  (fun oz_square ((var x f64)) -> f64\n"
        "    (block (return (* x x)))))\n"
        "$$;"
        "SELECT oz_square(x) AS value FROM points;");
    ApplyDefinitions(catalog, {statements[0]});

    std::array<double, 1> values{-3.0};
    std::array<TColumn, 1> columns{
        TColumn{.Data = reinterpret_cast<char*>(values.data())},
    };
    TRowSet batch{
        .ColumnCount = 1,
        .RowCount = 1,
        .Columns = columns.data(),
        .RefCount = 1,
    };
    TMockSource source(
        {"x"}, {TestTypes().MakeFloat()}, {batch});
    auto snapshot = catalog.Snapshot(SharedTestTypes());
    auto annotation = NKernel::MakeAnnotationContext(TestTypes(), TestModuleBase(), snapshot, DefaultMaxNesting);
    TConstFolder folder(TestTypes(), annotation);
    auto plan = BuildPlan(TestTypes(), annotation, folder, statements[1], [&](NQumir::NAst::TTypeFactory& types, std::string_view table)
        -> std::expected<TOperatorPtr, NQumir::TError>
    {
        return NQumir::MakeIntrusive<TSourceOperator>(types, Borrow(source), std::string(table));
    });
    ASSERT_TRUE(plan) << plan.error().ToString();

    AnnotateTypes(TestTypes(), *plan, annotation);
    ApplyPlanPasses(TestTypes(), *plan, {
        .EnableCbo = false,
        .Annotation = annotation,
    });
    auto runtime = RunPlan(*plan, {}, &annotation);

    TRowSet output{};
    ASSERT_TRUE(runtime->Next(output));
    ASSERT_EQ(output.RowCount, 1);
    ASSERT_EQ(output.ColumnCount, 1);
    const auto* result = reinterpret_cast<const double*>(output.Columns[0].Data);
    EXPECT_DOUBLE_EQ(result[0], 9.0);
    Release(&output);
    EXPECT_FALSE(runtime->Next(output));
}

// The VM runs no external module code; it refuses the query before the
// module's bitcode is built, so even invalid Rust source is never compiled.
TEST(ExternalModuleCatalog, VmBackendRejectsExternalModules) {
    TExternalModuleCatalog catalog;
    auto statements = ParseAll(
        "CREATE MODULE broken LANGUAGE rust AS $$not valid rust$$;"
        "CREATE FUNCTION broken_fn(DOUBLE) RETURNS DOUBLE "
        "SET MODULE TO broken SET SYMBOL TO broken_fn;"
        "SELECT broken_fn(x) AS value FROM points;");
    ApplyDefinitions(catalog, {statements[0], statements[1]});

    std::array<double, 1> values{2.0};
    std::array<TColumn, 1> columns{
        TColumn{.Data = reinterpret_cast<char*>(values.data())},
    };
    TRowSet batch{
        .ColumnCount = 1,
        .RowCount = 1,
        .Columns = columns.data(),
        .RefCount = 1,
    };
    TMockSource source(
        {"x"}, {TestTypes().MakeFloat()}, {batch});
    auto snapshot = catalog.Snapshot(SharedTestTypes());
    auto annotation = NKernel::MakeAnnotationContext(TestTypes(), TestModuleBase(), snapshot, DefaultMaxNesting);
    TConstFolder folder(TestTypes(), annotation);
    auto plan = BuildPlan(TestTypes(), annotation, folder, statements[2], [&](NQumir::NAst::TTypeFactory& types, std::string_view table)
        -> std::expected<TOperatorPtr, NQumir::TError>
    {
        return NQumir::MakeIntrusive<TSourceOperator>(types, Borrow(source), std::string(table));
    });
    ASSERT_TRUE(plan) << plan.error().ToString();
    AnnotateTypes(TestTypes(), *plan, annotation);
    ApplyPlanPasses(TestTypes(), *plan, {
        .EnableCbo = false,
        .Annotation = annotation,
    });

    NScheduler::TSettings settings;
    settings.Kernel.Backend = EKernelBackend::Vm;
    try {
        RunPlan(*plan, settings, &annotation);
        FAIL() << "the vm backend ran an external module";
    } catch (const NQumir::TError& error) {
        EXPECT_NE(std::string(error.what()).find("does not run external modules"),
            std::string::npos) << error.what();
    }
}

TEST(ExternalModuleCatalog, StddevArgumentTypesExternalFunctions) {
    NQumir::NCodeGen::TLLVMInitializer llvmInit;
    TExternalModuleCatalog catalog;
    auto statements = ParseAll(
        "CREATE MODULE math LANGUAGE ozlang AS $$\n"
        "(block\n"
        "  (fun oz_square ((var x f64)) -> f64\n"
        "    (block (return (* x x)))))\n"
        "$$;"
        "SELECT stddev_samp(oz_square(x)) AS deviation FROM points;");
    ApplyDefinitions(catalog, {statements[0]});

    std::array<double, 3> values{1.0, 2.0, 3.0};
    std::array<TColumn, 1> columns{
        TColumn{.Data = reinterpret_cast<char*>(values.data())},
    };
    TRowSet batch{
        .ColumnCount = 1,
        .RowCount = 3,
        .Columns = columns.data(),
        .RefCount = 1,
    };
    TMockSource source(
        {"x"}, {TestTypes().MakeFloat()}, {batch});
    auto build = [&](const NKernel::TAnnotationContext& annotation) {
        TConstFolder folder(TestTypes(), annotation);
        return BuildPlan(TestTypes(), annotation, folder, statements[1], [&](NQumir::NAst::TTypeFactory& types, std::string_view table)
            -> std::expected<TOperatorPtr, NQumir::TError>
        {
            return NQumir::MakeIntrusive<TSourceOperator>(types, Borrow(source), std::string(table));
        });
    };
    // The aggregate argument is typed while the plan is built, so the builder
    // needs the catalog that declares the function.
    auto untyped = build(TestAnnotation());
    ASSERT_FALSE(untyped);
    EXPECT_NE(untyped.error().ToString().find("oz_square"), std::string::npos)
        << untyped.error().ToString();

    auto snapshot = catalog.Snapshot(SharedTestTypes());
    auto annotation = NKernel::MakeAnnotationContext(TestTypes(), TestModuleBase(), snapshot, DefaultMaxNesting);
    auto plan = build(annotation);
    ASSERT_TRUE(plan) << plan.error().ToString();
    ApplyPlanPasses(TestTypes(), *plan, {
        .EnableCbo = false,
        .Annotation = annotation,
    });
    auto runtime = RunPlan(*plan, {}, &annotation);

    TRowSet output{};
    ASSERT_TRUE(runtime->Next(output));
    ASSERT_EQ(output.RowCount, 1);
    ASSERT_EQ(output.ColumnCount, 1);
    const auto* result = reinterpret_cast<const double*>(output.Columns[0].Data);
    // stddev_samp of {1, 4, 9}.
    EXPECT_NEAR(result[0], std::sqrt(49.0 / 3.0), 1e-9);
    Release(&output);
    EXPECT_FALSE(runtime->Next(output));
}

TEST(ExternalModuleCatalog, DistinctStructProjectionNamesFieldsByColumnAliases) {
    TExternalModuleCatalog catalog;
    auto statements = ParseAll(
        "CREATE MODULE orbital LANGUAGE rust AS $$$$;"
        "CREATE FUNCTION orbit_vector(DOUBLE) RETURNS (DOUBLE, DOUBLE, DOUBLE) "
        "SET MODULE TO orbital;"
        "SELECT DISTINCT orbit_vector(x) AS (vector_x, vector_y, vector_z) "
        "FROM points;");
    ApplyDefinitions(catalog, {statements[0], statements[1]});

    TMockSource source(
        TMockColumns{},
        {{"x", TestTypes().MakeFloat()}});
    auto build = [&](const TSqlNodePtr& statement) {
        const auto annotation = NKernel::MakeAnnotationContext(
            TestTypes(), TestModuleBase(), catalog.Snapshot(SharedTestTypes()), DefaultMaxNesting);
        TConstFolder folder(TestTypes(), annotation);
        return BuildPlan(TestTypes(), annotation, folder, statement, [&](NQumir::NAst::TTypeFactory& types, std::string_view table)
            -> std::expected<TOperatorPtr, NQumir::TError>
        {
            if (table != "points") {
                return std::unexpected(NQumir::TError("unknown test table"));
            }
            return NQumir::MakeIntrusive<TSourceOperator>(types, Borrow(source), std::string(table));
        });
    };

    auto aliased = build(statements[2]);
    ASSERT_TRUE(aliased) << aliased.error().ToString();
    AnnotateTypes(TestTypes(), *aliased,
        NKernel::MakeAnnotationContext(
            TestTypes(), TestModuleBase(), catalog.Snapshot(SharedTestTypes()), DefaultMaxNesting));
    auto* output = static_cast<const TStructType*>((*aliased)->OutputColumns());
    ASSERT_TRUE(output);
    ASSERT_EQ(output->Fields.size(), 3u);
    EXPECT_EQ(output->Fields[0].first, "vector_x");
    EXPECT_EQ(output->Fields[1].first, "vector_y");
    EXPECT_EQ(output->Fields[2].first, "vector_z");
}

TEST(ExternalModuleCatalog, RustFunctionRunsInFilter) {
    NQumir::NCodeGen::TLLVMInitializer llvmInit;
    TExternalModuleCatalog catalog;
    auto statements = ParseAll(
        "CREATE MODULE predicates LANGUAGE rust AS $$\n"
        "#[no_mangle]\n"
        "pub extern \"C\" fn is_large(x: f64, limit: f64) -> bool { x > limit }\n"
        "$$;"
        "CREATE FUNCTION is_large(DOUBLE, DOUBLE) RETURNS BOOL "
        "SET MODULE TO predicates SET SYMBOL TO is_large;"
        "SELECT x FROM points WHERE is_large(x, 10.0);");
    ApplyDefinitions(catalog, {statements[0], statements[1]});

    std::array<double, 4> values{5.0, 10.0, 10.5, 42.0};
    std::array<uint8_t, 1> valid{0b00000111};
    std::array<TColumn, 1> columns{
        TColumn{
            .Data = reinterpret_cast<char*>(values.data()),
            .Mask = valid.data(),
        },
    };
    TRowSet batch{
        .ColumnCount = 1,
        .RowCount = 4,
        .Columns = columns.data(),
        .RefCount = 1,
    };
    TMockSource source(
        {"x"},
        {MakeNullableType(TestTypes(), TestTypes().MakeFloat())},
        {batch});
    const auto annotation = NKernel::MakeAnnotationContext(
        TestTypes(), TestModuleBase(), catalog.Snapshot(SharedTestTypes()), DefaultMaxNesting);
    TConstFolder folder(TestTypes(), annotation);
    auto plan = BuildPlan(TestTypes(), annotation, folder, statements[2], [&](NQumir::NAst::TTypeFactory& types, std::string_view table)
        -> std::expected<TOperatorPtr, NQumir::TError>
    {
        if (table != "points") {
            return std::unexpected(NQumir::TError("unknown test table"));
        }
        return NQumir::MakeIntrusive<TSourceOperator>(types, Borrow(source), std::string(table));
    });
    ASSERT_TRUE(plan) << plan.error().ToString();

    ApplyPlanPasses(TestTypes(), *plan, {
        .EnableCbo = false,
        .Annotation = annotation,
    });
    auto runtime = RunPlan(*plan, {}, &annotation);

    std::vector<double> selected;
    TRowSet output{};
    while (runtime->Next(output)) {
        const auto* data = reinterpret_cast<const double*>(output.Columns[0].Data);
        for (int64_t row = 0; row < output.RowCount; ++row) {
            if (!output.Selection || output.Selection[row]) {
                selected.push_back(data[row]);
            }
        }
        Release(&output);
    }
    EXPECT_EQ(selected, (std::vector<double>{10.5}));
}

int main(int argc, char** argv) {
    ::testing::InitGoogleTest(&argc, argv);
    return RUN_ALL_TESTS();
}
