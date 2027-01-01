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
#include <qdb/plan/ops/filter.h>
#include <qdb/io/io.h>
#include <qdb/modules/qumirdb.h>
#include <qdb/modules/qumirdb_runtime.h>
#include <qdb/plan/ops/project.h>
#include <qdb/plan/ops/source.h>
#include <qdb/plan/passes/column_pruning.h>
#include <qdb/plan/passes/typing.h>
#include <qdb/plan/types/decimal.h>
#include <qdb/lang/sexp/parser.h>

#include <algorithm>
#include <array>
#include <cstdlib>
#include <limits>
#include <memory>
#include <optional>
#include <sstream>
#include <stdexcept>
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
        return {.ColumnCount = 2, .RowCount = 4, .Columns = Columns.data(), .RefCount = 1};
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

const NQumir::NAst::TStructType& RowType(const TOperatorPtr& op)
{
    return *static_cast<const NQumir::NAst::TStructType*>(op->OutputColumns());
}

// The rows of the batch the pipeline of one planned step makes from its plan data.
template <class TPlanned>
std::vector<std::vector<int64_t>> RunStep(EPipelineStepKind kind, const TPlanned& planned, TRowSet batch)
{
    TKernelCompiler compiler({.Types = SharedTestTypes(), .Annotation = TestAnnotation()});
    const auto kernel = NTest::CompileStepKernel(compiler, kind, planned.Spec);
    return SelectedRows(NTest::ExecuteStageKernel(kernel, batch, NTest::StepWords(kernel, planned.Plan)));
}

} // namespace

TEST(ProjectE2E, FilterRebuildsFromPlanDataAndSlot) {
    struct TCase {
        const char* Sql;
        bool KeptInputColumns;
        std::vector<std::vector<int64_t>> Rows;
    };
    const std::vector<TCase> cases = {
        // Only y is output, so the plan keeps a column subset.
        {"(rel project (rel filter (rel source \"L\") (> x (: 2 i64))) (y y))", true, {{20}, {30}}},
        {"(rel filter (rel source \"L\") (> x (: 2 i64)))", false, {{3, 20}, {5, 30}}},
    };
    for (const auto& testCase : cases) {
        SCOPED_TRACE(testCase.Sql);
        TTwoColumns data;
        NQdb::TMockSource src({"x", "y"});
        auto root = ParseRel(testCase.Sql, src);
        if (auto project = TMaybeOp<TProjectOperator>(root)) {
            root = project.Cast()->Input();
        }
        auto filter = TMaybeOp<TFilterOperator>(root);
        ASSERT_TRUE(filter);

        auto planned = PlanFilterStage(
            TestTypes(), *filter.Cast(), RowType(filter.Cast()->Input()), TestAnnotation(), nullptr);
        EXPECT_EQ(static_cast<bool>(planned.Plan.KeptInputColumns), testCase.KeptInputColumns);

        EXPECT_EQ(RunStep(EPipelineStepKind::Filter, planned, data.Batch()), testCase.Rows);
    }
}

TEST(ProjectE2E, ProjectRebuildsFromPlanDataAndSlot) {
    struct TCase {
        const char* Sql;
        std::vector<std::vector<int64_t>> Rows;
    };
    const std::vector<TCase> cases = {
        {"(rel project (rel source \"L\") (y y) (c (+ x y)))", {{10, 11}, {20, 23}, {30, 35}, {40, 42}}},
        {"(rel project (rel source \"L\") (y y) (x x))", {{10, 1}, {20, 3}, {30, 5}, {40, 2}}},
    };
    for (const auto& testCase : cases) {
        SCOPED_TRACE(testCase.Sql);
        TTwoColumns data;
        NQdb::TMockSource src({"x", "y"});
        auto root = ParseRel(testCase.Sql, src);
        auto project = TMaybeOp<TProjectOperator>(root);
        ASSERT_TRUE(project);

        auto planned = PlanProjectStage(
            TestTypes(), *project.Cast(), RowType(project.Cast()->Input()), TestAnnotation(), nullptr, false);
        EXPECT_EQ(planned.Plan.Columns.size(), 2u);

        EXPECT_EQ(RunStep(EPipelineStepKind::Project, planned, data.Batch()), testCase.Rows);
    }
}

// A decode copies the entries of the rows the batch selects: the others become empty
// strings and copy no bytes.
TEST(ProjectE2E, DictDecodeCopiesOnlyTheSelectedRows) {
    const std::string bytes = "abchello";
    const std::array<int64_t, 4> entries = {0, 0, 3, 8};
    const TStringDictionary dictionary{
        .Size = 3, .Offsets = entries.data(),
        .Data = reinterpret_cast<const uint8_t*>(bytes.data()), .Hashes = nullptr, .Codes = nullptr};
    std::array<int32_t, 4> codes = {2, 1, 1, 2};
    std::array<int64_t, 4> keys = {7, 8, 9, 10};
    std::array<uint8_t, 4> selection = {0, 1, 1, 0};
    std::array<TColumn, 2> columns = {
        TColumn{.Data = reinterpret_cast<char*>(codes.data()), .Dictionary = &dictionary},
        TColumn{.Data = reinterpret_cast<char*>(keys.data())},
    };
    TRowSet batch{.ColumnCount = 2, .RowCount = 4, .Columns = columns.data(),
        .Selection = selection.data(), .RefCount = 1};
    auto rowType = TestTypes().MakeStruct({
        {"s", NQumir::NRegistry::QumirDbNamedType(TestTypes(), "DictString")},
        {"k", TestTypes().MakeInteger()},
    });

    auto decode = PlanDictDecodeStage(
        TestTypes(), *static_cast<const NQumir::NAst::TStructType*>(rowType), TestAnnotation(), nullptr);
    const auto kernel = NTest::CompileProjectKernel(
        TKernelCompiler({.Types = SharedTestTypes(), .Annotation = TestAnnotation()}), decode.Spec);
    batch = NTest::ExecuteStageKernel(kernel, batch, NTest::StepWords(kernel, decode.Plan));

    ASSERT_EQ(batch.ColumnCount, 2);
    ASSERT_EQ(batch.RowCount, 2);
    const auto& strings = batch.Columns[0];
    ASSERT_EQ(strings.OffsetWidth, 8);
    const auto* offsets = static_cast<const int64_t*>(strings.Offsets);
    EXPECT_EQ((std::vector<int64_t>{offsets, offsets + 3}), (std::vector<int64_t>{0, 3, 6}));
    EXPECT_EQ(std::string(strings.Data, 6), "abcabc");
    EXPECT_EQ(batch.Selection, nullptr);
    const auto* kept = reinterpret_cast<const int64_t*>(batch.Columns[1].Data);
    EXPECT_EQ((std::vector<int64_t>{kept, kept + 2}), (std::vector<int64_t>{8, 9}));
    Release(&batch);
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
    TRowSet batch{.ColumnCount = 2, .RowCount = 5, .Columns = cols.data(), .RefCount = 1};
    NQdb::TMockSource src(
        {"v", "big"},
        {TestTypes().MakeInteger(), MakeDecimalType(TestTypes(), {20, 2})},
        {batch});

    auto plan = RunPlan(ParseRel(
        "(rel project (rel source \"L\") "
        "(up (call qdb_decimal64_scale_up v (: 2 i64))) "
        "(f (call qdb_decimal64_to_f64 v (: 2 i64))) "
        "(i (call qdb_decimal64_to_i64 v (: 2 i64))) "
        "(n (call qdb_decimal64_to_i32 v (: 2 i64))) "
        "(w (call qdb_decimal64_narrow big)) "
        "(d (call qdb_decimal64_div_i64 v (: 4 i64))))",
        src));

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

TEST(RuntimeAbs, IntegerMinThrows) {
    EXPECT_EQ(qdb_abs_i32(-7), 7);
    EXPECT_EQ(qdb_abs_i64(-7), 7);
    EXPECT_THROW(
        qdb_abs_i32(std::numeric_limits<int32_t>::min()),
        NQumir::TError);
    EXPECT_THROW(
        qdb_abs_i64(std::numeric_limits<int64_t>::min()),
        NQumir::TError);
}

int main(int argc, char** argv) {
    ::testing::InitGoogleTest(&argc, argv);
    NQumir::NCodeGen::TLLVMInitializer initializer;
    return RUN_ALL_TESTS();
}
