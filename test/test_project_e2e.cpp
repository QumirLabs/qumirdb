#include <gtest/gtest.h>
#include "mock_source.h"

#include <qumir/codegen/llvm/llvm_initializer.h>
#include <qumir/parser/core/lexer.h>
#include <qumir/parser/core/parser.h>
#include <qumir/parser/type.h>

#include "plan_runner.h"
#include "stage_kernel_test_util.h"
#include "test_types.h"
#include "test_util.h"
#include <qdb/exec/planner_helpers.h>
#include <qdb/exec/project_exec.h>
#include <qdb/plan/ops/filter.h>
#include <qdb/io/io.h>
#include <qdb/modules/qumirdb_runtime.h>
#include <qdb/plan/build.h>
#include <qdb/plan/ops/project.h>
#include <qdb/plan/ops/source.h>
#include <qdb/plan/passes/column_pruning.h>
#include <qdb/plan/passes/typing.h>
#include <qdb/plan/pipeline.h>
#include <qdb/plan/types/decimal.h>
#include <qdb/plan/types/dict_string.h>
#include <qdb/plan/types/nullable.h>
#include <qdb/sexp/parser.h>
#include <qdb/sql/parser.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdlib>
#include <limits>
#include <memory>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <unordered_map>
#include <utility>
#include <vector>

using namespace NQdb;
using namespace NQdb::NSexp;
using namespace NQumir::NAst::NCore;
using namespace NQumir::NAst;

namespace {


TOperatorPtr ParseRel(const std::string& sexp, ITable& src)
{
    TRelParserOptions opts;
    opts.SourceFactory = [&](std::string_view path, NQumir::TLocation) -> TOperatorPtr {
        return NQumir::MakeIntrusive<TSourceOperator>(TestTypes(), Borrow(src), std::string(path));
    };
    NCore::TParser parser(TestTypes());
    for (auto& [name, fn] : MakeRelParsers(std::move(opts))) {
        parser.NodeParsers[name] = std::move(fn);
    }
    std::istringstream in(sexp);
    NCore::TTokenStream ts(in);
    auto parsed = parser.Parse(ts);
    if (!parsed) throw std::runtime_error(parsed.error().ToString());
    auto root = NQumir::StaticPointerCast<IOperator>(*parsed);
    AnnotateTypes(TestTypes(), root, TestAnnotation());
    ApplyColumnPruning(TestTypes(), root);
    return root;
}

std::unique_ptr<TTestRuntime> Plan(
    const std::string& sexp,
    ITable& src,
    NScheduler::TSettings schedulerSettings = {})
{
    return RunPlan(ParseRel(sexp, src), schedulerSettings);
}

std::unique_ptr<TTestRuntime> SqlPlan(
    const std::string& sql,
    const std::unordered_map<std::string, ITable*>& sources,
    NScheduler::TSettings settings = {},
    bool optimize = false)
{
    std::istringstream in(sql);
    NSql::TTokenStream ts(in);
    NSql::TParser parser(TestTypes(), DefaultMaxNesting);
    auto parsed = parser.Parse(ts);
    if (!parsed) {
        throw std::runtime_error(parsed.error().ToString());
    }
    auto root = BuildPlan(TestTypes(), TestAnnotation(), *parsed, [&](NQumir::NAst::TTypeFactory& types, std::string_view table)
        -> std::expected<TOperatorPtr, NQumir::TError>
    {
        auto it = sources.find(std::string(table));
        if (it == sources.end()) {
            return std::unexpected(NQumir::TError(
                "unknown test table: " + std::string(table)));
        }
        return NQumir::MakeIntrusive<TSourceOperator>(types, Borrow(*it->second), std::string(table));
    });
    if (!root) {
        throw std::runtime_error(root.error().ToString());
    }
    if (optimize) {
        ApplyPlanPasses(TestTypes(), *root, {.Annotation = TestAnnotation()});
    } else {
        AnnotateTypes(TestTypes(), *root, TestAnnotation());
        ApplyColumnPruning(TestTypes(), *root);
    }
    return RunPlan(*root, settings);
}


} // namespace

TEST(ProjectE2E, NamedStructProjectionFreezesItsFlattenedLayout) {
    auto i64 = TestTypes().MakeInteger();
    auto structure = TestTypes().MakeNamed("Pair", TestTypes().MakeStruct(
        std::vector<std::pair<std::string, TTypePtr>>{{"first", i64}, {"second", i64}}));
    TMockSource source(TMockColumns{}, {{"x", i64}, {"pair", structure}});
    auto input = NQumir::MakeIntrusive<TSourceOperator>(TestTypes(), Borrow(source), "t");
    TOperatorPtr plan = NQumir::MakeIntrusive<TProjectOperator>(TestTypes(), input, std::vector<TProjectionSpec>{
        {.Name = "unused", .Expression = NQumir::MakeIntrusive<TIdentExpr>(NQumir::TLocation{}, "x")},
        {.Expression = NQumir::MakeIntrusive<TIdentExpr>(NQumir::TLocation{}, "pair"),
            .ImplicitName = true},
    });
    AnnotateTypes(TestTypes(), plan, TestAnnotation());
    ASSERT_EQ(plan->OutputColumns()->Fields.size(), 3);

    // Pruning the leading column must not renumber the struct's colN outputs
    // that consumers already reference.
    auto project = TMaybeOp<TProjectOperator>(plan);
    ASSERT_TRUE(project);
    EXPECT_EQ(project.Cast()->Projections()[1].ColumnAliases,
        (std::vector<std::string>{"col1", "col2"}));
    TColumnSet demand{"col2"};
    ApplyColumnPruning(TestTypes(), plan, &demand, nullptr);
    AnnotateTypes(TestTypes(), plan, TestAnnotation());
    ASSERT_EQ(project.Cast()->Projections().size(), 1);
    EXPECT_FALSE(project.Cast()->Projections()[0].ImplicitName);
    ASSERT_EQ(plan->OutputColumns()->Fields.size(), 2);
    EXPECT_EQ(plan->OutputColumns()->Fields[0].first, "col1");
    EXPECT_EQ(plan->OutputColumns()->Fields[1].first, "col2");
}

namespace {

struct TTwoColumns {
    std::array<int64_t, 4> X = {1, 3, 5, 2};
    std::array<int64_t, 4> Y = {10, 20, 30, 40};
    std::array<TColumn, 2> Columns{
        TColumn{.Data = reinterpret_cast<char*>(X.data())},
        TColumn{.Data = reinterpret_cast<char*>(Y.data())},
    };

    TRowSet Batch()
    {
        return {.Columns = Columns.data(), .ColumnCount = 2, .RowCount = 4, .RefCount = 1};
    }
};

// The values of the rows a batch selects, column by column; releases the batch.
std::vector<std::vector<int64_t>> SelectedRows(TRowSet batch)
{
    std::vector<std::vector<int64_t>> rows;
    for (int64_t row = 0; row < batch.RowCount; ++row) {
        if (batch.Selection && !batch.Selection[row]) {
            continue;
        }
        auto& values = rows.emplace_back();
        for (int64_t column = 0; column < batch.ColumnCount; ++column) {
            values.push_back(reinterpret_cast<const int64_t*>(batch.Columns[column].Data)[row]);
        }
    }
    Release(&batch);
    return rows;
}

std::vector<std::vector<int64_t>> RunProcess(const TUnaryStreamProcess& process, TRowSet batch)
{
    TUnaryStreamingKernelState state;
    process(batch, state);
    return SelectedRows(batch);
}

// The rows of the view a filter stage kernel makes from plan data and its slot.
std::vector<std::vector<int64_t>> RunFilter(
    const TGeneratedKernel& kernel, const TFilterPlanData& plan, TRowSet batch)
{
    return SelectedRows(NTest::ExecuteStageKernel(
        {.Slot = kernel.Slot}, batch, FilterStageWords(plan.KeptInputColumns)));
}

} // namespace

TEST(ProjectE2E, FilterRebuildsFromPlanDataAndSlot) {
    TTwoColumns data;
    NQdb::TMockSource src({"x", "y"});
    // Only y is output, so the plan keeps a column subset.
    auto root = ParseRel("(rel project (rel filter (rel source \"L\") (> x (: 2 i64))) (y y))", src);
    auto project = TMaybeOp<TProjectOperator>(root);
    ASSERT_TRUE(project);
    auto filter = TMaybeOp<TFilterOperator>(project.Cast()->Input());
    ASSERT_TRUE(filter);

    std::vector<TGeneratedKernel> kernels;
    auto built = BuildFilterPlan(TestTypes(), *filter.Cast(),
        filter.Cast()->Input()->OutputColumns(), {.Types = SharedTestTypes(), .Annotation = TestAnnotation(), .Sink = &kernels});
    ASSERT_EQ(kernels.size(), 1u);
    EXPECT_EQ(built.Plan.Kernel, 0u);
    EXPECT_TRUE(built.Plan.KeptInputColumns);

    EXPECT_EQ(RunFilter(kernels[built.Plan.Kernel], built.Plan, data.Batch()),
        (std::vector<std::vector<int64_t>>{{20}, {30}}));
}

TEST(ProjectE2E, ProjectRebuildsFromPlanDataAndSlot) {
    TTwoColumns data;
    NQdb::TMockSource src({"x", "y"});
    auto root = ParseRel("(rel project (rel source \"L\") (y y) (c (+ x y)))", src);
    auto project = TMaybeOp<TProjectOperator>(root);
    ASSERT_TRUE(project);

    std::vector<TGeneratedKernel> kernels;
    auto built = BuildProjectPlan(TestTypes(), *project.Cast(),
        project.Cast()->Input()->OutputColumns(), {.Types = SharedTestTypes(), .Annotation = TestAnnotation(), .Sink = &kernels});
    ASSERT_EQ(kernels.size(), 1u);
    ASSERT_TRUE(built.Plan.Kernel);
    EXPECT_EQ(built.Plan.Columns.size(), 2u);

    const auto& kernel = kernels[*built.Plan.Kernel];
    auto rebuilt = MakeProjectProcess(
        built.Plan, BindProject(kernel.Slot, kernel.RuntimeContext));
    EXPECT_EQ(RunProcess(rebuilt, data.Batch()), (std::vector<std::vector<int64_t>>{
        {10, 11}, {20, 23}, {30, 35}, {40, 42}}));
}

TEST(ProjectE2E, FilterKeepAllRebuildsFromPlanDataAndSlot) {
    TTwoColumns data;
    NQdb::TMockSource src({"x", "y"});
    auto root = ParseRel("(rel filter (rel source \"L\") (> x (: 2 i64)))", src);
    auto filter = TMaybeOp<TFilterOperator>(root);
    ASSERT_TRUE(filter);

    std::vector<TGeneratedKernel> kernels;
    auto built = BuildFilterPlan(TestTypes(), *filter.Cast(),
        filter.Cast()->Input()->OutputColumns(), {.Types = SharedTestTypes(), .Annotation = TestAnnotation(), .Sink = &kernels});
    ASSERT_EQ(kernels.size(), 1u);
    EXPECT_FALSE(built.Plan.KeptInputColumns);

    EXPECT_EQ(RunFilter(kernels[built.Plan.Kernel], built.Plan, data.Batch()),
        (std::vector<std::vector<int64_t>>{{3, 20}, {5, 30}}));
}

// A decode copies the entries of the rows the batch selects: the others become empty
// strings and copy no bytes.
TEST(ProjectE2E, DictDecodeCopiesOnlyTheSelectedRows) {
    const std::string bytes = "abchello";
    const std::array<int64_t, 4> entries = {0, 0, 3, 8};
    const TStringDictionary dictionary{
        .Size = 3, .Offsets = entries.data(),
        .Data = reinterpret_cast<const uint8_t*>(bytes.data()), .Hashes = nullptr, .Unique = true};
    std::array<int32_t, 4> codes = {2, 1, 1, 2};
    std::array<int64_t, 4> keys = {7, 8, 9, 10};
    std::array<uint8_t, 4> selection = {0, 1, 1, 0};
    std::array<TColumn, 2> columns = {
        TColumn{.Data = reinterpret_cast<char*>(codes.data()), .Dictionary = &dictionary},
        TColumn{.Data = reinterpret_cast<char*>(keys.data())},
    };
    TRowSet batch{.Columns = columns.data(), .ColumnCount = 2, .RowCount = 4,
        .Selection = selection.data(), .RefCount = 1};
    auto rowType = TestTypes().MakeStruct({
        {"s", MakeDictStringType(TestTypes())},
        {"k", TestTypes().MakeInteger()},
    });

    std::vector<TGeneratedKernel> kernels;
    auto decode = BuildDictDecodePlan(TestTypes(), rowType,
        {.Types = SharedTestTypes(), .Annotation = TestAnnotation(), .Sink = &kernels});
    ASSERT_EQ(kernels.size(), 1u);
    const auto& kernel = kernels[*decode.Plan.Kernel];
    auto process = MakeProjectProcess(decode.Plan, BindProject(kernel.Slot, kernel.RuntimeContext));
    TUnaryStreamingKernelState state;
    process(batch, state);

    ASSERT_EQ(batch.ColumnCount, 2);
    const auto& strings = batch.Columns[0];
    ASSERT_EQ(strings.OffsetWidth, 8);
    const auto* offsets = static_cast<const int64_t*>(strings.Offsets);
    EXPECT_EQ((std::vector<int64_t>{offsets, offsets + 5}), (std::vector<int64_t>{0, 0, 3, 6, 6}));
    EXPECT_EQ(std::string(strings.Data, 6), "abcabc");
    EXPECT_EQ(batch.Selection, selection.data());
    EXPECT_EQ(batch.Columns[1].Data, reinterpret_cast<char*>(keys.data()));
    Release(&batch);
}

TEST(ProjectE2E, ProjectWithoutComputedColumnsRebuildsFromPlanData) {
    TTwoColumns data;
    NQdb::TMockSource src({"x", "y"});
    auto root = ParseRel("(rel project (rel source \"L\") (y y) (x x))", src);
    auto project = TMaybeOp<TProjectOperator>(root);
    ASSERT_TRUE(project);

    auto built = BuildProjectPlan(TestTypes(), *project.Cast(),
        project.Cast()->Input()->OutputColumns(), {});
    EXPECT_FALSE(built.Plan.Kernel);

    auto rebuilt = MakeProjectProcess(built.Plan, TKernelCompiler::TProjectDispatch{});
    EXPECT_EQ(RunProcess(rebuilt, data.Batch()),
        (std::vector<std::vector<int64_t>>{{10, 1}, {20, 3}, {30, 5}, {40, 2}}));
}

TEST(ProjectE2E, IdentZeroCopyPlusComputed) {
    std::array<double, 3> x = {10.0, 20.0, 4.0};
    std::array<double, 3> z = {0.5, 0.25, 0.75};
    std::array<double, 3> w = {7.0, 8.0, 9.0}; // unused column -> pruned away
    std::array<TColumn, 3> cols = {
        TColumn{.Data = reinterpret_cast<char*>(x.data())},
        TColumn{.Data = reinterpret_cast<char*>(z.data())},
        TColumn{.Data = reinterpret_cast<char*>(w.data())},
    };
    TRowSet batch{.Columns = cols.data(), .ColumnCount = 3, .RowCount = 3, .RefCount = 1};
    NQdb::TMockSource src({"x", "z", "w"},
        {TestTypes().MakeFloat(), TestTypes().MakeFloat(),
         TestTypes().MakeFloat()},
        {batch});

    // kept_x is a zero-copy ident; c is computed x * (2.0 - z).
    auto plan = Plan(
        "(rel project (rel source \"L\") (kept_x x) (c (* x (- (: 2.0 f64) z))))", src);

    // Output schema: kept_x (f64), c (f64).
    auto* outType = static_cast<const TStructType*>(plan->OutputType());
    ASSERT_EQ(outType->Fields.size(), 2u);
    EXPECT_EQ(outType->Fields[0].first, "kept_x");
    EXPECT_EQ(outType->Fields[1].first, "c");
    EXPECT_TRUE(TMaybeType<TFloatType>(outType->Fields[1].second));

    TRowSet out{};
    ASSERT_TRUE(plan->Next(out));
    ASSERT_EQ(out.ColumnCount, 2);
    ASSERT_EQ(out.RowCount, 3);
    const auto* keptX = reinterpret_cast<const double*>(out.Columns[0].Data);
    const auto* c = reinterpret_cast<const double*>(out.Columns[1].Data);
    // kept_x is zero-copy: points into the input column.
    EXPECT_EQ(out.Columns[0].Data, reinterpret_cast<const char*>(x.data()));
    for (int i = 0; i < 3; ++i) {
        EXPECT_DOUBLE_EQ(keptX[i], x[i]);
        EXPECT_DOUBLE_EQ(c[i], x[i] * (2.0 - z[i]));
    }
    Release(&out);
    EXPECT_FALSE(plan->Next(out));
}

TEST(ProjectE2E, NormalizesBareNullIfBranchBeforeProjectKernel) {
    std::array<int64_t, 4> values = {1, 4, 2, 5};
    std::array<TColumn, 1> cols = {
        TColumn{.Data = reinterpret_cast<char*>(values.data())},
    };
    TRowSet batch{.Columns = cols.data(), .ColumnCount = 1, .RowCount = 4, .RefCount = 1};
    NQdb::TMockSource src({"value"}, {TestTypes().MakeInteger()}, {batch});

    auto plan = Plan(
        "(rel project (rel source \"L\") "
        "(maybe_value (if (< value (: 3 i64)) value (call qdb_sql_null))))",
        src);

    auto* outType = static_cast<const TStructType*>(plan->OutputType());
    ASSERT_EQ(outType->Fields.size(), 1u);
    ASSERT_TRUE(IsNullableType(outType->Fields[0].second));
    EXPECT_TRUE(TMaybeType<TIntegerType>(UnwrapNullableType(outType->Fields[0].second)));

    TRowSet out{};
    ASSERT_TRUE(plan->Next(out));
    ASSERT_EQ(out.ColumnCount, 1);
    ASSERT_EQ(out.RowCount, 4);
    ASSERT_NE(out.Columns[0].Mask, nullptr);
    const auto* maybeValue = reinterpret_cast<const int64_t*>(out.Columns[0].Data);
    EXPECT_TRUE(IsValid(out.Columns[0], 0));
    EXPECT_FALSE(IsValid(out.Columns[0], 1));
    EXPECT_TRUE(IsValid(out.Columns[0], 2));
    EXPECT_FALSE(IsValid(out.Columns[0], 3));
    EXPECT_EQ(maybeValue[0], values[0]);
    EXPECT_EQ(maybeValue[2], values[2]);
    Release(&out);
    EXPECT_FALSE(plan->Next(out));
}

TEST(ProjectE2E, NormalizesBareNullStringIfBranchBeforeProjectKernel) {
    std::array<int64_t, 4> flags = {0, 1, 0, 1};
    const std::string labels = "abcd";
    std::array<int64_t, 5> offsets = {0, 1, 2, 3, 4};
    std::array<TColumn, 2> cols = {
        TColumn{.Data = reinterpret_cast<char*>(flags.data())},
        TColumn{
            .Data = const_cast<char*>(labels.data()),
            .Offsets = offsets.data(),
            .OffsetWidth = 8,
        },
    };
    TRowSet batch{.Columns = cols.data(), .ColumnCount = 2, .RowCount = 4, .RefCount = 1};
    NQdb::TMockSource src(
        {"flag", "label"},
        {TestTypes().MakeInteger(), TestTypes().Make<TStringType>()},
        {batch});

    auto plan = Plan(
        "(rel project (rel source \"L\") "
        "(maybe_label (if (call qdb_is_true (== flag (: 0 i64))) "
        "label (call qdb_sql_null))))",
        src);

    auto* outType = static_cast<const TStructType*>(plan->OutputType());
    ASSERT_EQ(outType->Fields.size(), 1u);
    ASSERT_TRUE(IsNullableType(outType->Fields[0].second));
    EXPECT_TRUE(TMaybeType<TStringType>(UnwrapNullableType(outType->Fields[0].second)));

    TRowSet out{};
    ASSERT_TRUE(plan->Next(out));
    ASSERT_EQ(out.ColumnCount, 1);
    ASSERT_EQ(out.RowCount, 4);
    ASSERT_NE(out.Columns[0].Mask, nullptr);
    EXPECT_TRUE(IsValid(out.Columns[0], 0));
    EXPECT_FALSE(IsValid(out.Columns[0], 1));
    EXPECT_TRUE(IsValid(out.Columns[0], 2));
    EXPECT_FALSE(IsValid(out.Columns[0], 3));
    Release(&out);
    EXPECT_FALSE(plan->Next(out));
}

TEST(ProjectE2E, StringLiteralIsNotFlattenedAsStringViewStruct) {
    NQdb::TMockSource src({"value"});
    auto plan = SqlPlan("SELECT 's' AS sale_type FROM t", {{"t", &src}});

    auto* outType = static_cast<const TStructType*>(plan->OutputType());
    ASSERT_EQ(outType->Fields.size(), 1u);
    EXPECT_EQ(outType->Fields[0].first, "sale_type");
    EXPECT_TRUE(TMaybeType<TStringType>(outType->Fields[0].second));
}

// DECIMAL(7,2) and its results here have at most 18 digits: all are plain i64.
TEST(ProjectE2E, DecimalProjectComputesWithI64Storage) {
    std::array<int64_t, 3> amount = {1000, 1250, 2500}; // 10.00, 12.50, 25.00
    std::array<TColumn, 1> cols = {
        TColumn{.Data = reinterpret_cast<char*>(amount.data())},
    };
    TRowSet batch{.Columns = cols.data(), .ColumnCount = 1, .RowCount = 3, .RefCount = 1};
    NQdb::TMockSource src({"amount"}, {MakeDecimalType(TestTypes(), {7, 2})}, {batch});

    auto plan = Plan(
        "(rel project (rel source \"L\") "
        "(plus_one (+ amount 1)) "
        "(twice (* amount 2)) "
        "(half (/ amount 2)))",
        src);

    auto* outType = static_cast<const TStructType*>(plan->OutputType());
    ASSERT_EQ(outType->Fields.size(), 3u);
    EXPECT_TRUE(NQdb::IsDecimalType(outType->Fields[0].second));
    EXPECT_TRUE(NQdb::IsDecimalType(outType->Fields[1].second));
    EXPECT_TRUE(NQdb::IsDecimalType(outType->Fields[2].second));

    TRowSet out{};
    ASSERT_TRUE(plan->Next(out));
    ASSERT_EQ(out.ColumnCount, 3);
    ASSERT_EQ(out.RowCount, 3);
    const auto* plusOne = reinterpret_cast<const int64_t*>(out.Columns[0].Data);
    const auto* twice = reinterpret_cast<const int64_t*>(out.Columns[1].Data);
    const auto* half = reinterpret_cast<const int64_t*>(out.Columns[2].Data);
    EXPECT_EQ(plusOne[0], 1100);
    EXPECT_EQ(plusOne[1], 1350);
    EXPECT_EQ(plusOne[2], 2600);
    EXPECT_EQ(twice[0], 2000);
    EXPECT_EQ(twice[1], 2500);
    EXPECT_EQ(twice[2], 5000);
    EXPECT_EQ(half[0], 500);
    EXPECT_EQ(half[1], 625);
    EXPECT_EQ(half[2], 1250);
    Release(&out);
    EXPECT_FALSE(plan->Next(out));
}

// A DECIMAL with precision <= 18 is a plain i64 to kernels (#426); its conversion
// kernels take the scale as an argument.
TEST(ProjectE2E, Decimal64KernelsConvertI64Storage) {
    std::array<int64_t, 5> values = {1050, -150, 9007199254740993, -9007199254740993, 0};
    std::array<qdb_bin_int, 5> wide{};
    for (size_t r = 0; r < values.size(); ++r) {
        wide[r] = {
            .Lo = static_cast<uint64_t>(values[r]),
            .Hi = values[r] < 0 ? ~uint64_t{0} : 0,
        };
    }
    std::array<TColumn, 2> cols = {
        TColumn{.Data = reinterpret_cast<char*>(values.data())},
        TColumn{.Data = reinterpret_cast<char*>(wide.data())},
    };
    TRowSet batch{.Columns = cols.data(), .ColumnCount = 2, .RowCount = 5, .RefCount = 1};
    NQdb::TMockSource src(
        {"v", "big"},
        {TestTypes().MakeInteger(), MakeDecimalType(TestTypes(), {20, 2})},
        {batch});

    auto plan = Plan(
        "(rel project (rel source \"L\") "
        "(up (call qdb_decimal64_scale_up v (: 2 i64))) "
        "(f (call qdb_decimal64_to_f64 v (: 2 i64))) "
        "(i (call qdb_decimal64_to_i64 v (: 2 i64))) "
        "(n (call qdb_decimal64_to_i32 v (: 2 i64))) "
        "(w (call qdb_decimal64_narrow big)) "
        "(d (call qdb_decimal64_div_i64 v (: 4 i64))))",
        src);

    TRowSet out{};
    ASSERT_TRUE(plan->Next(out));
    ASSERT_EQ(out.ColumnCount, 6);
    ASSERT_EQ(out.RowCount, 5);
    const auto* up = reinterpret_cast<const int64_t*>(out.Columns[0].Data);
    const auto* f = reinterpret_cast<const double*>(out.Columns[1].Data);
    const auto* i = reinterpret_cast<const int64_t*>(out.Columns[2].Data);
    const auto* n = reinterpret_cast<const int32_t*>(out.Columns[3].Data);
    const auto* w = reinterpret_cast<const int64_t*>(out.Columns[4].Data);
    const auto* d = reinterpret_cast<const int64_t*>(out.Columns[5].Data);
    const std::array<double, 5> expectedF = {
        10.5, -1.5, std::strtod("90071992547409.93", nullptr),
        std::strtod("-90071992547409.93", nullptr), 0.0,
    };
    const std::array<int64_t, 5> expectedI = {11, -2, 90071992547410, -90071992547410, 0};
    const std::array<int32_t, 5> expectedN = {
        11, -2, std::numeric_limits<int32_t>::max(), std::numeric_limits<int32_t>::min(), 0,
    };
    const std::array<int64_t, 5> expectedD = {262, -37, 2251799813685248, -2251799813685248, 0};
    for (int r = 0; r < 5; ++r) {
        EXPECT_EQ(up[r], values[r] * 100) << r;
        EXPECT_EQ(f[r], expectedF[r]) << r;
        EXPECT_EQ(i[r], expectedI[r]) << r;
        EXPECT_EQ(n[r], expectedN[r]) << r;
        EXPECT_EQ(w[r], values[r]) << r;
        EXPECT_EQ(d[r], expectedD[r]) << r;
    }
    Release(&out);
    EXPECT_FALSE(plan->Next(out));
}

TEST(ProjectE2E, Decimal64FromF64RoundsHalfAwayFromZero) {
    std::array<double, 5> values = {1.25, -1.25, 0.04, -0.05, 2.5};
    std::array<TColumn, 1> cols = {
        TColumn{.Data = reinterpret_cast<char*>(values.data())},
    };
    TRowSet batch{.Columns = cols.data(), .ColumnCount = 1, .RowCount = 5, .RefCount = 1};
    NQdb::TMockSource src({"x"}, {TestTypes().MakeFloat()}, {batch});

    auto plan = Plan(
        "(rel project (rel source \"L\") "
        "(d (call qdb_decimal64_from_f64 x (: 1 i64) (: 18 i64))))",
        src);

    TRowSet out{};
    ASSERT_TRUE(plan->Next(out));
    ASSERT_EQ(out.RowCount, 5);
    const auto* d = reinterpret_cast<const int64_t*>(out.Columns[0].Data);
    const std::array<int64_t, 5> expected = {13, -13, 0, -1, 25};
    for (int r = 0; r < 5; ++r) {
        EXPECT_EQ(d[r], expected[r]) << r;
    }
    Release(&out);
    EXPECT_FALSE(plan->Next(out));
}

// The dividend is scaled up in i128; the DECIMAL(17,10) quotient is narrowed to i64.
TEST(ProjectE2E, DecimalDecimalDivisionScalesUpInI128) {
    std::array<int64_t, 3> amount = {1000, 1250, 2500}; // 10.00, 12.50, 25.00
    std::array<int64_t, 3> divisor = {200, 250, 500}; // 2.00, 2.50, 5.00
    std::array<TColumn, 2> cols = {
        TColumn{.Data = reinterpret_cast<char*>(amount.data())},
        TColumn{.Data = reinterpret_cast<char*>(divisor.data())},
    };
    TRowSet batch{.Columns = cols.data(), .ColumnCount = 2, .RowCount = 3, .RefCount = 1};
    NQdb::TMockSource src(
        {"amount", "divisor"},
        {MakeDecimalType(TestTypes(), {7, 2}),
         MakeDecimalType(TestTypes(), {7, 2})},
        {batch});

    auto plan = Plan(
        "(rel project (rel source \"L\") (ratio (/ amount divisor)))",
        src);

    auto* outType = static_cast<const TStructType*>(plan->OutputType());
    ASSERT_EQ(outType->Fields.size(), 1u);
    auto spec = NQdb::DecimalSpecOf(outType->Fields[0].second);
    ASSERT_TRUE(spec.has_value());
    EXPECT_EQ(spec->Precision, 17);
    EXPECT_EQ(spec->Scale, 10);

    TRowSet out{};
    ASSERT_TRUE(plan->Next(out));
    ASSERT_EQ(out.ColumnCount, 1);
    ASSERT_EQ(out.RowCount, 3);
    const auto* ratio = reinterpret_cast<const int64_t*>(out.Columns[0].Data);
    for (int i = 0; i < 3; ++i) {
        EXPECT_EQ(ratio[i], 50000000000);
    }
    Release(&out);
    EXPECT_FALSE(plan->Next(out));
}

TEST(ProjectE2E, DecimalRemainderAlignsScalesAndKeepsDividendSign) {
    // 7.50, -7.50, 7.25 at scale 2; 0.300, 2.000, -2.000 at scale 3.
    std::array<int64_t, 3> amount = {750, -750, 725};
    std::array<int64_t, 3> divisor = {300, 2000, -2000};
    std::array<TColumn, 2> cols = {
        TColumn{.Data = reinterpret_cast<char*>(amount.data())},
        TColumn{.Data = reinterpret_cast<char*>(divisor.data())},
    };
    TRowSet batch{.Columns = cols.data(), .ColumnCount = 2, .RowCount = 3, .RefCount = 1};
    NQdb::TMockSource src(
        {"amount", "divisor"},
        {MakeDecimalType(TestTypes(), {10, 2}),
         MakeDecimalType(TestTypes(), {5, 3})},
        {batch});

    auto plan = Plan(
        "(rel project (rel source \"L\") "
        "(by_int (% amount 2)) "
        "(by_decimal (% amount divisor)))",
        src);

    auto* outType = static_cast<const TStructType*>(plan->OutputType());
    ASSERT_EQ(outType->Fields.size(), 2u);
    auto byIntSpec = NQdb::DecimalSpecOf(outType->Fields[0].second);
    ASSERT_TRUE(byIntSpec.has_value());
    EXPECT_EQ(byIntSpec->Precision, 10);
    EXPECT_EQ(byIntSpec->Scale, 2);
    auto byDecimalSpec = NQdb::DecimalSpecOf(outType->Fields[1].second);
    ASSERT_TRUE(byDecimalSpec.has_value());
    EXPECT_EQ(byDecimalSpec->Precision, 11);
    EXPECT_EQ(byDecimalSpec->Scale, 3);

    TRowSet out{};
    ASSERT_TRUE(plan->Next(out));
    ASSERT_EQ(out.ColumnCount, 2);
    ASSERT_EQ(out.RowCount, 3);
    const auto* byInt = reinterpret_cast<const int64_t*>(out.Columns[0].Data);
    const auto* byDecimal = reinterpret_cast<const int64_t*>(out.Columns[1].Data);
    // 1.50, -1.50, 1.25
    const std::array<int64_t, 3> expectedByInt = {150, -150, 125};
    // 7.500 % 0.300 = 0.000, -7.500 % 2.000 = -1.500, 7.250 % -2.000 = 1.250
    const std::array<int64_t, 3> expectedByDecimal = {0, -1500, 1250};
    for (int i = 0; i < 3; ++i) {
        EXPECT_EQ(byInt[i], expectedByInt[i]) << i;
        EXPECT_EQ(byDecimal[i], expectedByDecimal[i]) << i;
    }
    Release(&out);
    EXPECT_FALSE(plan->Next(out));
}

// The sum of DECIMAL(7,2) values is a DECIMAL(38,2) in i128, and so is the quotient.
TEST(ProjectE2E, DecimalAverageShapeDividesSumByCount) {
    std::array<int64_t, 3> keys = {1, 1, 1};
    std::array<int64_t, 3> amount = {1000, 2000, 3000}; // 10.00, 20.00, 30.00
    std::array<TColumn, 2> cols = {
        TColumn{.Data = reinterpret_cast<char*>(keys.data())},
        TColumn{.Data = reinterpret_cast<char*>(amount.data())},
    };
    TRowSet batch{.Columns = cols.data(), .ColumnCount = 2, .RowCount = 3, .RefCount = 1};
    NQdb::TMockSource src(
        {"k", "amount"},
        {TestTypes().MakeInteger(), MakeDecimalType(TestTypes(), {7, 2})},
        {batch});

    auto plan = Plan(
        "(rel project "
        "  (rel aggregate (rel source \"L\") (keys k) "
        "    (agg s sum amount) (agg c count)) "
        "  (k k) (avg (/ s c)))",
        src);

    auto* outType = static_cast<const TStructType*>(plan->OutputType());
    ASSERT_EQ(outType->Fields.size(), 2u);
    EXPECT_TRUE(NQdb::IsDecimalType(outType->Fields[1].second));

    TRowSet out{};
    ASSERT_TRUE(plan->Next(out));
    ASSERT_EQ(out.ColumnCount, 2);
    ASSERT_EQ(out.RowCount, 1);
    EXPECT_EQ(reinterpret_cast<const int64_t*>(out.Columns[0].Data)[0], 1);
    const auto* avg = reinterpret_cast<const qdb_bin_int*>(out.Columns[1].Data);
    EXPECT_EQ(avg[0].Lo, 2000u);
    EXPECT_EQ(avg[0].Hi, 0u);
    Release(&out);
    EXPECT_FALSE(plan->Next(out));
}

TEST(ProjectE2E, NullableDecimalProjectPropagatesValidity) {
    std::array<int64_t, 3> amount = {1000, 1250, 2500}; // 10.00, NULL by mask, 25.00
    std::array<uint8_t, 1> mask = {0b00000101};
    std::array<TColumn, 1> cols = {
        TColumn{
            .Data = reinterpret_cast<char*>(amount.data()),
            .Mask = mask.data(),
        },
    };
    TRowSet batch{.Columns = cols.data(), .ColumnCount = 1, .RowCount = 3, .RefCount = 1};
    NQdb::TMockSource src(
        {"amount"},
        {MakeNullableType(TestTypes(), MakeDecimalType(TestTypes(), {7, 2}))},
        {batch});

    auto plan = Plan(
        "(rel project (rel source \"L\") (plus_one (+ amount 1)))",
        src);

    auto* outType = static_cast<const TStructType*>(plan->OutputType());
    ASSERT_EQ(outType->Fields.size(), 1u);
    ASSERT_TRUE(NQdb::IsNullableType(outType->Fields[0].second));
    EXPECT_TRUE(NQdb::IsDecimalType(NQdb::UnwrapNullableType(outType->Fields[0].second)));

    TRowSet out{};
    ASSERT_TRUE(plan->Next(out));
    ASSERT_EQ(out.ColumnCount, 1);
    ASSERT_EQ(out.RowCount, 3);
    ASSERT_NE(out.Columns[0].Mask, nullptr);
    const auto* plusOne = reinterpret_cast<const int64_t*>(out.Columns[0].Data);
    EXPECT_TRUE(IsValid(out.Columns[0], 0));
    EXPECT_FALSE(IsValid(out.Columns[0], 1));
    EXPECT_TRUE(IsValid(out.Columns[0], 2));
    EXPECT_EQ(plusOne[0], 1100);
    EXPECT_EQ(plusOne[2], 2600);
    Release(&out);
    EXPECT_FALSE(plan->Next(out));
}

TEST(ProjectE2E, DecimalDivisionByZeroIsNull) {
    std::array<int64_t, 3> amount = {1000, 1250, 2500}; // 10.00, 12.50, 25.00
    std::array<int64_t, 3> divisor = {0, 250, 500}; // 0.00, 2.50, 5.00
    std::array<int64_t, 3> count = {2, 0, 5};
    std::array<TColumn, 3> cols = {
        TColumn{.Data = reinterpret_cast<char*>(amount.data())},
        TColumn{.Data = reinterpret_cast<char*>(divisor.data())},
        TColumn{.Data = reinterpret_cast<char*>(count.data())},
    };
    TRowSet batch{.Columns = cols.data(), .ColumnCount = 3, .RowCount = 3, .RefCount = 1};
    NQdb::TMockSource src(
        {"amount", "divisor", "cnt"},
        {MakeDecimalType(TestTypes(), {7, 2}),
         MakeDecimalType(TestTypes(), {7, 2}),
         TestTypes().MakeInteger()},
        {batch});

    auto plan = Plan(
        "(rel project (rel source \"L\") "
        "(ratio (/ amount divisor)) "
        "(share (/ amount cnt)))",
        src);

    auto* outType = static_cast<const TStructType*>(plan->OutputType());
    ASSERT_EQ(outType->Fields.size(), 2u);
    EXPECT_TRUE(NQdb::IsNullableType(outType->Fields[0].second));
    EXPECT_TRUE(NQdb::IsNullableType(outType->Fields[1].second));

    TRowSet out{};
    ASSERT_TRUE(plan->Next(out));
    ASSERT_EQ(out.ColumnCount, 2);
    ASSERT_EQ(out.RowCount, 3);
    const auto* ratio = reinterpret_cast<const int64_t*>(out.Columns[0].Data);
    const auto* share = reinterpret_cast<const int64_t*>(out.Columns[1].Data);
    EXPECT_FALSE(IsValid(out.Columns[0], 0));
    EXPECT_TRUE(IsValid(out.Columns[0], 1));
    EXPECT_TRUE(IsValid(out.Columns[0], 2));
    EXPECT_EQ(ratio[1], 50000000000); // 5.0000000000
    EXPECT_EQ(ratio[2], 50000000000);
    EXPECT_TRUE(IsValid(out.Columns[1], 0));
    EXPECT_FALSE(IsValid(out.Columns[1], 1));
    EXPECT_TRUE(IsValid(out.Columns[1], 2));
    EXPECT_EQ(share[0], 500); // 5.00
    EXPECT_EQ(share[2], 500);
    Release(&out);
    EXPECT_FALSE(plan->Next(out));
}

TEST(FilterE2E, DecimalFilterAlignsIntegerLiteralScale) {
    std::array<int64_t, 3> amount = {1000, 1250, 2500}; // 10.00, 12.50, 25.00
    std::array<TColumn, 1> cols = {
        TColumn{.Data = reinterpret_cast<char*>(amount.data())},
    };
    TRowSet batch{.Columns = cols.data(), .ColumnCount = 1, .RowCount = 3, .RefCount = 1};
    NQdb::TMockSource src({"amount"}, {MakeDecimalType(TestTypes(), {7, 2})}, {batch});

    auto plan = Plan("(rel filter (rel source \"L\") (> amount 12))", src);

    TRowSet out{};
    ASSERT_TRUE(plan->Next(out));
    ASSERT_NE(out.Selection, nullptr);
    EXPECT_EQ(
        std::vector<uint8_t>(out.Selection, out.Selection + out.RowCount),
        (std::vector<uint8_t>{0, 0xff, 0xff}));
    Release(&out);
    EXPECT_FALSE(plan->Next(out));
}

TEST(FilterE2E, NullableDecimalDivisionComparesWithFloatLiteral) {
    std::array<int64_t, 3> a = {8, 10, 1};
    std::array<int64_t, 3> b = {10, 10, 2};
    std::array<uint8_t, 1> bMask = {0b00000011};
    std::array<TColumn, 2> cols = {
        TColumn{.Data = reinterpret_cast<char*>(a.data())},
        TColumn{.Data = reinterpret_cast<char*>(b.data()), .Mask = bMask.data()},
    };
    TRowSet batch{.Columns = cols.data(), .ColumnCount = 2, .RowCount = 3, .RefCount = 1};
    auto nullableI64 = MakeNullableType(TestTypes(), TestTypes().MakeInteger());
    NQdb::TMockSource src({"a", "b"}, {nullableI64, nullableI64}, {batch});

    auto plan = Plan(
        "(rel filter (rel source \"L\") "
        "  (< (/ (cast a <named DECIMAL [17 2]>) "
        "        (cast b <named DECIMAL [17 2]>)) 0.9))",
        src);

    TRowSet out{};
    ASSERT_TRUE(plan->Next(out));
    ASSERT_NE(out.Selection, nullptr);
    EXPECT_EQ(
        std::vector<uint8_t>(out.Selection, out.Selection + out.RowCount),
        (std::vector<uint8_t>{0xff, 0, 0}));
    Release(&out);
    EXPECT_FALSE(plan->Next(out));
}

// DECIMAL(15,2) is stored in i64 and DECIMAL(19,6) in i128: the difference widens.
TEST(FilterE2E, DecimalAbsDivisionComparesWithFloatLiteral) {
    std::array<int64_t, 3> sumSales = {1000, 1950, 3000}; // 10.00, 19.50, 30.00
    std::array<qdb_bin_int, 3> avgSales = {{
        {.Lo = 20000000, .Hi = 0}, // 20.000000
        {.Lo = 20000000, .Hi = 0}, // 20.000000
        {.Lo = 20000000, .Hi = 0}, // 20.000000
    }};
    std::array<TColumn, 2> cols = {
        TColumn{.Data = reinterpret_cast<char*>(sumSales.data())},
        TColumn{.Data = reinterpret_cast<char*>(avgSales.data())},
    };
    TRowSet batch{.Columns = cols.data(), .ColumnCount = 2, .RowCount = 3, .RefCount = 1};
    NQdb::TMockSource src(
        {"sum_sales", "avg_sales"},
        {MakeDecimalType(TestTypes(), {15, 2}),
         MakeDecimalType(TestTypes(), {19, 6})},
        {batch});

    auto plan = Plan(R"qdb(
(rel filter (rel source "L")
  (> (/ (call abs (- sum_sales avg_sales)) avg_sales)
     0.10000000000000001))
)qdb", src);

    TRowSet out{};
    ASSERT_TRUE(plan->Next(out));
    ASSERT_NE(out.Selection, nullptr);
    EXPECT_EQ(
        std::vector<uint8_t>(out.Selection, out.Selection + out.RowCount),
        (std::vector<uint8_t>{0xff, 0, 0xff}));
    Release(&out);
    EXPECT_FALSE(plan->Next(out));
}

TEST(FilterE2E, FloatAbsDivisionComparesWithFloatLiteral) {
    std::array<double, 3> sumSales = {
        10.0,
        19.5,
        30.0,
    };
    std::array<double, 3> avgSales = {
        20.0,
        20.0,
        20.0,
    };
    std::array<TColumn, 2> cols = {
        TColumn{.Data = reinterpret_cast<char*>(sumSales.data())},
        TColumn{.Data = reinterpret_cast<char*>(avgSales.data())},
    };
    TRowSet batch{.Columns = cols.data(), .ColumnCount = 2, .RowCount = 3, .RefCount = 1};
    NQdb::TMockSource src(
        {"sum_sales", "avg_sales"},
        {TestTypes().MakeFloat(),
         TestTypes().MakeFloat()},
        {batch});

    auto plan = Plan(R"qdb(
(rel filter (rel source "L")
  (> (/ (call abs (- sum_sales avg_sales)) avg_sales)
     0.10000000000000001))
)qdb", src);

    TRowSet out{};
    ASSERT_TRUE(plan->Next(out));
    ASSERT_NE(out.Selection, nullptr);
    EXPECT_EQ(
        std::vector<uint8_t>(out.Selection, out.Selection + out.RowCount),
        (std::vector<uint8_t>{0xff, 0, 0xff}));
    Release(&out);
    EXPECT_FALSE(plan->Next(out));
}

TEST(FilterE2E, NullableFloatAbsDivisionComparesWithFloatLiteral) {
    std::array<double, 4> sumSales = {
        10.0,
        19.5,
        30.0,
        50.0,
    };
    std::array<double, 4> avgSales = {
        20.0,
        20.0,
        20.0,
        50.0,
    };
    std::array<uint8_t, 1> sumMask = {0b00000111};
    std::array<uint8_t, 1> avgMask = {0b00001111};
    std::array<TColumn, 2> cols = {
        TColumn{.Data = reinterpret_cast<char*>(sumSales.data()), .Mask = sumMask.data()},
        TColumn{.Data = reinterpret_cast<char*>(avgSales.data()), .Mask = avgMask.data()},
    };
    TRowSet batch{.Columns = cols.data(), .ColumnCount = 2, .RowCount = 4, .RefCount = 1};
    auto nullableF64 = MakeNullableType(TestTypes(), TestTypes().MakeFloat());
    NQdb::TMockSource src(
        {"sum_sales", "avg_sales"},
        {nullableF64, nullableF64},
        {batch});

    auto plan = Plan(R"qdb(
(rel filter (rel source "L")
  (> (/ (call abs (- sum_sales avg_sales)) avg_sales)
     0.10000000000000001))
)qdb", src);

    TRowSet out{};
    ASSERT_TRUE(plan->Next(out));
    ASSERT_NE(out.Selection, nullptr);
    EXPECT_EQ(
        std::vector<uint8_t>(out.Selection, out.Selection + out.RowCount),
        (std::vector<uint8_t>{0xff, 0, 0xff, 0}));
    Release(&out);
    EXPECT_FALSE(plan->Next(out));
}

TEST(ProjectE2E, FloatAbsClearsNegativeZero) {
    std::array<double, 2> values = {
        -0.0,
        -2.5,
    };
    std::array<TColumn, 1> cols = {
        TColumn{.Data = reinterpret_cast<char*>(values.data())},
    };
    TRowSet batch{.Columns = cols.data(), .ColumnCount = 1, .RowCount = 2, .RefCount = 1};
    NQdb::TMockSource src(
        {"v"},
        {TestTypes().MakeFloat()},
        {batch});

    auto plan = Plan(R"qdb(
(rel project (rel source "L")
  (a (call abs v)))
)qdb", src);

    TRowSet out{};
    ASSERT_TRUE(plan->Next(out));
    ASSERT_EQ(out.RowCount, 2);
    const auto* absValues = reinterpret_cast<const double*>(out.Columns[0].Data);
    EXPECT_FALSE(std::signbit(absValues[0]));
    EXPECT_EQ(absValues[0], 0.0);
    EXPECT_EQ(absValues[1], 2.5);
    Release(&out);
    EXPECT_FALSE(plan->Next(out));
}

TEST(RuntimeAbs, IntegerMinThrows) {
    EXPECT_EQ(qdb_abs_i32(-7), 7);
    EXPECT_EQ(qdb_abs_i64(-7), 7);
    EXPECT_THROW(
        qdb_abs_i32(std::numeric_limits<int32_t>::min()),
        std::overflow_error);
    EXPECT_THROW(
        qdb_abs_i64(std::numeric_limits<int64_t>::min()),
        std::overflow_error);
}

TEST(RuntimeAbs, DecimalMinThrows) {
    qdb_bin_int minValue{.Lo = 0, .Hi = uint64_t{1} << 63};
    EXPECT_THROW(qdb_decimal_neg(minValue), std::overflow_error);
}

TEST(FilterE2E, DecimalOutlierPredicateCombinesWithIntegerConjuncts) {
    std::array<int64_t, 4> year = {1999, 2000, 2000, 2001};
    std::array<qdb_bin_int, 4> sumSales = {{
        {.Lo = 500, .Hi = 0},      // 5.00
        {.Lo = 1000, .Hi = 0},     // 10.00
        {.Lo = 3000, .Hi = 0},     // 30.00
        {.Lo = 5000, .Hi = 0},     // 50.00
    }};
    std::array<qdb_bin_int, 4> avgSales = {{
        {.Lo = 5000000, .Hi = 0},  // 5.000000
        {.Lo = 20000000, .Hi = 0}, // 20.000000
        {.Lo = 20000000, .Hi = 0}, // 20.000000
        {.Lo = 50000000, .Hi = 0}, // 50.000000
    }};
    std::array<TColumn, 3> cols = {
        TColumn{.Data = reinterpret_cast<char*>(year.data())},
        TColumn{.Data = reinterpret_cast<char*>(sumSales.data())},
        TColumn{.Data = reinterpret_cast<char*>(avgSales.data())},
    };
    TRowSet batch{.Columns = cols.data(), .ColumnCount = 3, .RowCount = 4, .RefCount = 1};
    NQdb::TMockSource src(
        {"y", "sum_sales", "avg_sales"},
        {TestTypes().MakeInteger(),
         MakeDecimalType(TestTypes(), {15, 2}),
         MakeDecimalType(TestTypes(), {19, 6})},
        {batch});

    auto plan = Plan(R"qdb(
(rel filter (rel source "L")
  (&& (&&
    (> (/ (call abs (- sum_sales avg_sales)) avg_sales)
       0.10000000000000001)
    (== y 2000))
    (> avg_sales 0)))
)qdb", src);

    TRowSet out{};
    ASSERT_TRUE(plan->Next(out));
    ASSERT_NE(out.Selection, nullptr);
    EXPECT_EQ(
        std::vector<uint8_t>(out.Selection, out.Selection + out.RowCount),
        (std::vector<uint8_t>{0, 0xff, 0xff, 0}));
    Release(&out);
    EXPECT_FALSE(plan->Next(out));
}

TEST(FilterE2E, DecimalOutlierPredicateWithCaseNull) {
    std::array<int64_t, 4> year = {1999, 2000, 2000, 2001};
    std::array<qdb_bin_int, 4> sumSales = {{
        {.Lo = 500, .Hi = 0},      // 5.00
        {.Lo = 1000, .Hi = 0},     // 10.00
        {.Lo = 3000, .Hi = 0},     // 30.00
        {.Lo = 5000, .Hi = 0},     // 50.00
    }};
    std::array<qdb_bin_int, 4> avgSales = {{
        {.Lo = 5000000, .Hi = 0},  // 5.000000
        {.Lo = 20000000, .Hi = 0}, // 20.000000
        {.Lo = 20000000, .Hi = 0}, // 20.000000
        {.Lo = 50000000, .Hi = 0}, // 50.000000
    }};
    std::array<TColumn, 3> cols = {
        TColumn{.Data = reinterpret_cast<char*>(year.data())},
        TColumn{.Data = reinterpret_cast<char*>(sumSales.data())},
        TColumn{.Data = reinterpret_cast<char*>(avgSales.data())},
    };
    TRowSet batch{.Columns = cols.data(), .ColumnCount = 3, .RowCount = 4, .RefCount = 1};
    NQdb::TMockSource src(
        {"y", "sum_sales", "avg_sales"},
        {TestTypes().MakeInteger(),
         MakeDecimalType(TestTypes(), {15, 2}),
         MakeDecimalType(TestTypes(), {19, 6})},
        {batch});

    auto plan = Plan(R"qdb(
(rel filter (rel source "L")
  (&& (&&
    (== y 2000)
    (> avg_sales 0))
    (> (if
        (call qdb_is_true (> avg_sales 0))
        (/ (call abs (- sum_sales avg_sales)) avg_sales)
        (call qdb_sql_null))
      0.10000000000000001)))
)qdb", src);

    TRowSet out{};
    ASSERT_TRUE(plan->Next(out));
    ASSERT_NE(out.Selection, nullptr);
    EXPECT_EQ(
        std::vector<uint8_t>(out.Selection, out.Selection + out.RowCount),
        (std::vector<uint8_t>{0, 0xff, 0xff, 0}));
    Release(&out);
    EXPECT_FALSE(plan->Next(out));
}

TEST(FilterE2E, PublishesSelectionFromUnaryStreamingShell) {
    std::array<int64_t, 4> values = {0, 1, 2, 3};
    std::array<TColumn, 1> cols = {
        TColumn{.Data = reinterpret_cast<char*>(values.data())},
    };
    TRowSet batch{.Columns = cols.data(), .ColumnCount = 1, .RowCount = 4, .RefCount = 1};
    NQdb::TMockSource src({"value"}, {TestTypes().MakeInteger()}, {batch});

    auto plan = Plan("(rel filter (rel source \"L\") (> value 1))", src);

    TRowSet out{};
    ASSERT_TRUE(plan->Next(out));
    ASSERT_NE(out.Selection, nullptr);
    EXPECT_EQ(
        std::vector<uint8_t>(out.Selection, out.Selection + out.RowCount),
        (std::vector<uint8_t>{0, 0, 0xff, 0xff}));
    Release(&out);
    EXPECT_FALSE(plan->Next(out));
}

TEST(FilterE2E, NormalizesBareNullIfBranchBeforeFilterKernel) {
    std::array<int64_t, 4> values = {1, 4, 2, 5};
    std::array<TColumn, 1> cols = {
        TColumn{.Data = reinterpret_cast<char*>(values.data())},
    };
    TRowSet batch{.Columns = cols.data(), .ColumnCount = 1, .RowCount = 4, .RefCount = 1};
    NQdb::TMockSource src({"value"}, {TestTypes().MakeInteger()}, {batch});

    auto plan = Plan(
        "(rel filter (rel source \"L\") "
        "(if (< value (: 3 i64)) #t (call qdb_sql_null)))",
        src);

    TRowSet out{};
    ASSERT_TRUE(plan->Next(out));
    ASSERT_NE(out.Selection, nullptr);
    EXPECT_EQ(
        std::vector<uint8_t>(out.Selection, out.Selection + out.RowCount),
        (std::vector<uint8_t>{0xff, 0, 0xff, 0}));
    Release(&out);
    EXPECT_FALSE(plan->Next(out));
}

TEST(ProjectE2E, SchedulerRuntimeRunsUnaryPipeline) {
    std::array<int64_t, 4> values = {0, 1, 2, 3};
    std::array<int64_t, 4> payload = {10, 11, 12, 13};
    std::array<TColumn, 2> cols = {
        TColumn{.Data = reinterpret_cast<char*>(values.data())},
        TColumn{.Data = reinterpret_cast<char*>(payload.data())},
    };
    TRowSet batch{
        .Columns = cols.data(),
        .ColumnCount = 2,
        .RowCount = 4,
        .RefCount = 1,
    };
    NQdb::TMockSource src(
        {"value", "payload"},
        {TestTypes().MakeInteger(), TestTypes().MakeInteger()},
        {batch});
    NScheduler::TSettings settings;
    settings.Scheduler.Mode = NScheduler::EExecutionMode::ThreadedScheduler;
    settings.Scheduler.WorkerCount = 2;

    auto plan = Plan(
        "(rel project (rel filter (rel source \"L\") (> value 1)) "
        "(value value) (shifted (+ payload 100)))",
        src,
        settings);

    TRowSet out{};
    ASSERT_TRUE(plan->Next(out));
    ASSERT_EQ(out.ColumnCount, 2);
    ASSERT_EQ(out.RowCount, 4);
    ASSERT_NE(out.Selection, nullptr);
    EXPECT_EQ(
        std::vector<uint8_t>(out.Selection, out.Selection + out.RowCount),
        (std::vector<uint8_t>{0, 0, 0xff, 0xff}));
    const auto* outValue = reinterpret_cast<const int64_t*>(out.Columns[0].Data);
    const auto* shifted = reinterpret_cast<const int64_t*>(out.Columns[1].Data);
    for (int i = 0; i < 4; ++i) {
        EXPECT_EQ(outValue[i], values[i]);
        EXPECT_EQ(shifted[i], payload[i] + 100);
    }
    Release(&out);
    EXPECT_FALSE(plan->Next(out));
}

TEST(ProjectE2E, SchedulerRuntimeRunsLimitTail) {
    std::array<int64_t, 3> first = {0, 1, 2};
    std::array<int64_t, 3> second = {3, 4, 5};
    std::array<TColumn, 1> firstCols = {
        TColumn{.Data = reinterpret_cast<char*>(first.data())},
    };
    std::array<TColumn, 1> secondCols = {
        TColumn{.Data = reinterpret_cast<char*>(second.data())},
    };
    TRowSet firstBatch{
        .Columns = firstCols.data(),
        .ColumnCount = 1,
        .RowCount = 3,
        .RefCount = 1,
    };
    TRowSet secondBatch{
        .Columns = secondCols.data(),
        .ColumnCount = 1,
        .RowCount = 3,
        .RefCount = 1,
    };
    NQdb::TMockSource src(
        {"value"},
        {TestTypes().MakeInteger()},
        {firstBatch, secondBatch});
    NScheduler::TSettings settings;
    settings.Scheduler.Mode = NScheduler::EExecutionMode::ThreadedScheduler;
    settings.Scheduler.WorkerCount = 2;

    auto plan = Plan(
        "(rel limit (rel project (rel source \"L\") (value value)) "
        "(limit 3) (offset 1))",
        src,
        settings);

    std::vector<int64_t> got;
    TRowSet out{};
    while (plan->Next(out)) {
        const auto* values = reinterpret_cast<const int64_t*>(out.Columns[0].Data);
        for (int64_t row = 0; row < out.RowCount; ++row) {
            if (!out.Selection || out.Selection[row]) {
                got.push_back(values[row]);
            }
        }
        Release(&out);
    }
    EXPECT_EQ(got, (std::vector<int64_t>{1, 2, 3}));
}

int main(int argc, char** argv) {
    ::testing::InitGoogleTest(&argc, argv);
    NQumir::NCodeGen::TLLVMInitializer initializer;
    return RUN_ALL_TESTS();
}
