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

const NQumir::NAst::TStructType& RowType(const TOperatorPtr& op)
{
    return *static_cast<const NQumir::NAst::TStructType*>(op->OutputColumns());
}

// The rows, of up to two columns, that the pipeline of one planned step makes from its plan data.
template <class TPlanned>
TRowsOf<int64_t, int64_t> RunStep(EPipelineStepKind kind, const TPlanned& planned, TRowSet batch)
{
    TKernelCompiler compiler({.Types = SharedTestTypes(), .Annotation = TestAnnotation()});
    const auto kernel = NTest::CompileStepKernel(compiler, kind, planned.Spec);
    return AllRows<int64_t, int64_t>(
        {NTest::ExecuteStageKernel(kernel, batch, NTest::StepWords(kernel, planned.Plan))}, {0, 1});
}

} // namespace

TEST(ProjectE2E, FilterRebuildsFromPlanDataAndSlot) {
    struct TCase {
        const char* Sql;
        bool KeptInputColumns;
        TRowsOf<int64_t, int64_t> Rows;
    };
    const std::vector<TCase> cases = {
        // Only y is output, so the plan keeps a column subset.
        {"(rel project (rel filter (rel source \"L\") (> x (: 2 i64))) (y y))", true,
            {{20, std::nullopt}, {30, std::nullopt}}},
        {"(rel filter (rel source \"L\") (> x (: 2 i64)))", false, {{3, 20}, {5, 30}}},
    };
    for (const auto& testCase : cases) {
        SCOPED_TRACE(testCase.Sql);
        TBatch data(I64({1, 3, 5, 2}), I64({10, 20, 30, 40}));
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

        EXPECT_EQ(RunStep(EPipelineStepKind::Filter, planned, data), testCase.Rows);
    }
}

TEST(ProjectE2E, ProjectRebuildsFromPlanDataAndSlot) {
    struct TCase {
        const char* Sql;
        TRowsOf<int64_t, int64_t> Rows;
    };
    const std::vector<TCase> cases = {
        {"(rel project (rel source \"L\") (y y) (c (+ x y)))", {{10, 11}, {20, 23}, {30, 35}, {40, 42}}},
        {"(rel project (rel source \"L\") (y y) (x x))", {{10, 1}, {20, 3}, {30, 5}, {40, 2}}},
    };
    for (const auto& testCase : cases) {
        SCOPED_TRACE(testCase.Sql);
        TBatch data(I64({1, 3, 5, 2}), I64({10, 20, 30, 40}));
        NQdb::TMockSource src({"x", "y"});
        auto root = ParseRel(testCase.Sql, src);
        auto project = TMaybeOp<TProjectOperator>(root);
        ASSERT_TRUE(project);

        auto planned = PlanProjectStage(
            TestTypes(), *project.Cast(), RowType(project.Cast()->Input()), TestAnnotation(), nullptr, false);
        EXPECT_EQ(planned.Plan.Columns.size(), 2u);

        EXPECT_EQ(RunStep(EPipelineStepKind::Project, planned, data), testCase.Rows);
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
    TBatch data = TBatch(I32({2, 1, 1, 2}), I64({7, 8, 9, 10})).Select({0, 1, 1, 0});
    TRowSet batch = data;
    batch.Columns[0].Dictionary = &dictionary;
    auto rowType = TestTypes().MakeStruct({
        {"s", NQumir::NRegistry::QumirDbNamedType(TestTypes(), "DictString")},
        {"k", TestTypes().MakeInteger()},
    });

    auto decode = PlanDictDecodeStage(
        TestTypes(), *static_cast<const NQumir::NAst::TStructType*>(rowType), TestAnnotation(), nullptr);
    const auto kernel = NTest::CompileProjectKernel(
        TKernelCompiler({.Types = SharedTestTypes(), .Annotation = TestAnnotation()}), decode.Spec);
    batch = NTest::ExecuteStageKernel(kernel, batch, NTest::StepWords(kernel, decode.Plan));

    EXPECT_EQ((Rows<std::string, int64_t>(batch)), (TRowsOf<std::string, int64_t>{{"abc", 8}, {"abc", 9}}));
    EXPECT_EQ(batch.Selection, nullptr);
    ASSERT_EQ(batch.Columns[0].OffsetWidth, 8);
    const auto* offsets = static_cast<const int64_t*>(batch.Columns[0].Offsets);
    EXPECT_EQ((std::vector<int64_t>{offsets, offsets + 3}), (std::vector<int64_t>{0, 3, 6}));
    Release(&batch);
}

// A DECIMAL with precision <= 18 is a plain i64 to kernels (#426); its conversion
// kernels take the scale as an argument.
TEST(ProjectE2E, Decimal64KernelsConvertI64Storage) {
    constexpr int64_t big = 9007199254740993;
    const std::vector<int64_t> values = {1050, -150, big, -big, 0};
    TMockTable src({"v", "big"}, TBatch(I64(values), Dec({20, 2}, values)));

    auto plan = RunPlan(ParseRel(
        "(rel project (rel source \"L\") "
        "(up (call qdb_decimal64_scale_up v (: 2 i64))) "
        "(f (call qdb_decimal64_to_f64 v (: 2 i64))) "
        "(i (call qdb_decimal64_to_i64 v (: 2 i64))) "
        "(n (call qdb_decimal64_to_i32 v (: 2 i64))) "
        "(w (call qdb_decimal64_narrow big)) "
        "(d (call qdb_decimal64_div_i64 v (: 4 i64))))",
        src));

    using TLimits = std::numeric_limits<int32_t>;
    EXPECT_EQ((AllRows<int64_t, double, int64_t, int32_t, int64_t, int64_t>(plan->TakeOutputs())),
        (TRowsOf<int64_t, double, int64_t, int32_t, int64_t, int64_t>{
            {105000, 10.5, 11, 11, 1050, 262},
            {-15000, -1.5, -2, -2, -150, -37},
            {big * 100, 90071992547409.93, 90071992547410, TLimits::max(), big, 2251799813685248},
            {-big * 100, -90071992547409.93, -90071992547410, TLimits::min(), -big, -2251799813685248},
            {0, 0.0, 0, 0, 0, 0},
        }));
}

int main(int argc, char** argv) {
    ::testing::InitGoogleTest(&argc, argv);
    NQumir::NCodeGen::TLLVMInitializer initializer;
    return RUN_ALL_TESTS();
}
