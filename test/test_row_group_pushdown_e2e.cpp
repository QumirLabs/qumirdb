#include <gtest/gtest.h>
#include "mock_source.h"

#include "plan_runner.h"
#include "sql_plan.h"
#include "test_util.h"
#include "test_types.h"

#include <qdb/io/parquet/source.h>
#include <qdb/plan/build.h>
#include <qdb/plan/ops/source.h>
#include <qdb/plan/pipeline.h>
#include <qdb/sql/parser.h>

#include <qumir/codegen/llvm/llvm_initializer.h>
#include <qumir/parser/ast.h>

#include <arrow/api.h>
#include <arrow/io/api.h>
#include <parquet/arrow/writer.h>

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <limits>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <variant>
#include <vector>

namespace {

using namespace NQdb;

void CheckArrow(const arrow::Status& status) {
    if (!status.ok()) {
        throw std::runtime_error(status.ToString());
    }
}

void WriteFixture(const std::string& path, bool storeDecimalAsInteger = false) {
    arrow::Int64Builder id;
    arrow::Int32Builder signedValue;
    arrow::UInt32Builder unsignedValue;
    arrow::DoubleBuilder floatValue;
    arrow::FloatBuilder realValue;
    arrow::Int64Builder nullableValue;
    arrow::Decimal128Builder decimalValue(arrow::decimal128(15, 2));
    arrow::Decimal128Builder wideValue(arrow::decimal128(38, 6));

    CheckArrow(id.AppendValues({0, 1, 2, 3, 4, 5}));
    CheckArrow(signedValue.AppendValues({0, 1, 100, 101, 0, 1}));
    CheckArrow(unsignedValue.AppendValues(
        {1, 2, 100, 101, 4000000000U, 4000000001U}));
    CheckArrow(floatValue.AppendValues(
        {0.5, 1.5, 100.5, 101.5, -10.0, -9.0}));
    CheckArrow(realValue.AppendValues(
        {0.5f, 1.5f, 100.5f, 101.5f, -10.0f, -9.0f}));
    CheckArrow(nullableValue.AppendNull());
    CheckArrow(nullableValue.AppendNull());
    CheckArrow(nullableValue.Append(100));
    CheckArrow(nullableValue.AppendNull());
    CheckArrow(nullableValue.Append(1));
    CheckArrow(nullableValue.Append(2));
    for (int64_t unscaled : {50, 150, 10050, 10150, -1000, -900}) {
        CheckArrow(decimalValue.Append(arrow::Decimal128(unscaled)));
    }
    const arrow::Decimal128 unit =
        arrow::Decimal128::FromString("1000000000000000000000000000000").ValueOrDie();
    for (int64_t row = 0; row < 6; ++row) {
        CheckArrow(wideValue.Append(unit * arrow::Decimal128(row - 2)));
    }

    auto schema = arrow::schema({
        arrow::field("id", arrow::int64(), false),
        arrow::field("signed_value", arrow::int32(), false),
        arrow::field("unsigned_value", arrow::uint32(), false),
        arrow::field("float_value", arrow::float64(), false),
        arrow::field("real_value", arrow::float32(), false),
        arrow::field("nullable_value", arrow::int64(), true),
        arrow::field("decimal_value", arrow::decimal128(15, 2), false),
        arrow::field("wide_value", arrow::decimal128(38, 6), false),
    });
    auto batch = arrow::RecordBatch::Make(schema, 6, {
        id.Finish().ValueOrDie(),
        signedValue.Finish().ValueOrDie(),
        unsignedValue.Finish().ValueOrDie(),
        floatValue.Finish().ValueOrDie(),
        realValue.Finish().ValueOrDie(),
        nullableValue.Finish().ValueOrDie(),
        decimalValue.Finish().ValueOrDie(),
        wideValue.Finish().ValueOrDie(),
    });
    auto output = arrow::io::FileOutputStream::Open(path).ValueOrDie();
    auto table = arrow::Table::FromRecordBatches({batch}).ValueOrDie();
    parquet::WriterProperties::Builder properties;
    if (storeDecimalAsInteger) {
        properties.enable_store_decimal_as_integer();
    }
    CheckArrow(parquet::arrow::WriteTable(
        *table, arrow::default_memory_pool(), output, /*chunk_size*/ 2,
        properties.build()));
    CheckArrow(output->Close());
}

// Two rows per row group; the values sit around the f32 grid points above 2^24.
void WriteLargeRealFixture(const std::string& path) {
    arrow::Int64Builder id;
    arrow::FloatBuilder real;
    CheckArrow(id.AppendValues({0, 1, 2, 3, 4, 5, 6, 7}));
    CheckArrow(real.AppendValues({
        16777216.0f, 16777216.0f, 16777220.0f, 16777220.0f,
        16777218.0f, 33554432.0f, 1.0f, 100.0f}));
    auto schema = arrow::schema({
        arrow::field("id", arrow::int64(), false),
        arrow::field("real_value", arrow::float32(), false),
    });
    auto batch = arrow::RecordBatch::Make(schema, 8, {
        id.Finish().ValueOrDie(), real.Finish().ValueOrDie()});
    auto output = arrow::io::FileOutputStream::Open(path).ValueOrDie();
    auto table = arrow::Table::FromRecordBatches({batch}).ValueOrDie();
    CheckArrow(parquet::arrow::WriteTable(
        *table, arrow::default_memory_pool(), output, /*chunk_size*/ 2));
    CheckArrow(output->Close());
}

NQumir::TIntrusivePtr<TSourceOperator> FindSource(const TOperatorPtr& node) {
    if (auto source = TMaybeOp<TSourceOperator>(node)) {
        return source.Cast();
    }
    for (const auto& child : node->Inputs()) {
        if (auto source = FindSource(child)) {
            return source;
        }
    }
    return nullptr;
}

// The plan of `sql` over the tables `sources`, optimized without the cost-based passes.
TOperatorPtr BuildOptimizedPlan(
    std::string_view sql,
    const std::unordered_map<std::string, ITable*>& sources)
{
    auto plan = BuildSqlPlan(sql, sources);
    ApplyPlanPasses(TestTypes(), plan, {.EnableCbo = false, .Annotation = TestAnnotation()});
    return plan;
}

TOperatorPtr BuildOptimizedPlan(std::string_view sql, TParquetFile& source) {
    return BuildOptimizedPlan(sql, {{"t", &source}});
}

std::vector<int64_t> ReadIds(TTestRuntime& runtime) {
    std::vector<int64_t> ids;
    TRowSet rows{};
    while (runtime.Next(rows)) {
        const auto* values = reinterpret_cast<const int64_t*>(rows.Columns[0].Data);
        for (int64_t row = 0; row < rows.RowCount; ++row) {
            if (!rows.Selection || rows.Selection[row]) {
                ids.push_back(values[row]);
            }
        }
        Release(&rows);
    }
    std::ranges::sort(ids);
    return ids;
}

struct TRunResult {
    std::vector<int64_t> Ids;
    std::string Diagnostics;
};

TRunResult RunQuery(
    const std::string& path,
    std::string_view sql,
    bool enablePruning,
    bool autoTasks = false)
{
    TParquetFile source(path);
    auto plan = BuildOptimizedPlan(sql, source);
    auto sourceOp = FindSource(plan);
    if (!sourceOp) {
        throw std::runtime_error("test plan has no parquet source");
    }
    if (!sourceOp->RowGroupPredicate()) {
        throw std::runtime_error("row-group predicate was not attached");
    }
    if (!enablePruning) {
        sourceOp->SetRowGroupPredicate(nullptr);
    }

    std::ostringstream diagnostics;
    NScheduler::TSettings settings;
    settings.ScanSplit.MaxScanTasks = 3;
    if (autoTasks) {
        settings.Scheduler.Mode = NScheduler::EExecutionMode::ThreadedScheduler;
        settings.Scheduler.WorkerCount = 4;
        settings.ScanSplit.MaxScanTasks = 0;
        settings.ScanSplit.TargetRowsPerTask = 1;
        settings.ScanSplit.TargetBytesPerTask = 0;
    }
    settings.Instrumentation.RowGroupPredicate = enablePruning;
    settings.Instrumentation.Output = &diagnostics;

    if (autoTasks) {
        const auto projectedGroups = source.ScanRowGroups(
            std::unordered_set<std::string>{"id", "signed_value"});
        int64_t projectedBytes = 0;
        for (size_t rg = 0; rg < projectedGroups.size(); ++rg) {
            if (!enablePruning || rg == 1) {
                projectedBytes += projectedGroups[rg].ByteSize;
            }
        }
        auto lowered = NScheduler::LowerPlanToGraph(plan, SharedTestTypes(), settings, &diagnostics, TestAnnotation());
        const auto lanes = std::ranges::count_if(
            lowered.Graph->Nodes(), [](const auto& node) {
                return !ScanLaneLabel(*node).empty();
            });
        EXPECT_EQ(lanes, enablePruning ? 1 : 3);
        EXPECT_NE(diagnostics.str().find(" bytes=" + std::to_string(projectedBytes)),
            std::string::npos);
    }
    auto runtime = RunPlan(plan, settings);
    return {.Ids = ReadIds(*runtime), .Diagnostics = diagnostics.str()};
}

void ExpectSameAsFullScan(
    const std::string& path,
    std::string_view sql,
    const std::vector<int64_t>& expected)
{
    const auto pruned = RunQuery(path, sql, true);
    const auto full = RunQuery(path, sql, false);
    EXPECT_EQ(pruned.Ids, full.Ids);
    EXPECT_EQ(pruned.Ids, expected);
    EXPECT_NE(pruned.Diagnostics.find("may_be_true=0"), std::string::npos);
}

} // namespace

TEST(RowGroupPushdownE2E, MatchesFullScanAcrossParquetPhysicalTypes) {
    TTempDir tempDir;
    const std::string path =
        (tempDir.Path() / "physical-types.parquet").string();
    WriteFixture(path);

    ExpectSameAsFullScan(
        path,
        "SELECT id FROM t WHERE signed_value > 50",
        {2, 3});
    ExpectSameAsFullScan(
        path,
        "SELECT id FROM t WHERE unsigned_value > 3000000000",
        {4, 5});
    ExpectSameAsFullScan(
        path,
        "SELECT id FROM t WHERE float_value < 0.0",
        {4, 5});
    ExpectSameAsFullScan(
        path,
        "SELECT id FROM t WHERE real_value < 0.0",
        {4, 5});
    ExpectSameAsFullScan(
        path,
        "SELECT id FROM t WHERE real_value > 50",
        {2, 3});
    ExpectSameAsFullScan(
        path,
        "SELECT id FROM t WHERE real_value = 101.5",
        {3});
    ExpectSameAsFullScan(
        path,
        "SELECT id FROM t WHERE real_value + real_value < 0",
        {4, 5});
    ExpectSameAsFullScan(
        path,
        "SELECT id FROM t WHERE real_value * real_value > 10000",
        {2, 3});
    ExpectSameAsFullScan(
        path,
        "SELECT id FROM t WHERE nullable_value > 50",
        {2});
    ExpectSameAsFullScan(
        path,
        "SELECT id FROM t WHERE signed_value + 0 BETWEEN 50 AND 200",
        {2, 3});
}

// DECIMAL statistics are read from every Parquet storage: INT64 and
// FIXED_LEN_BYTE_ARRAY(16) with store_decimal_as_integer, FLBA(7) and FLBA(16)
// without it.
TEST(RowGroupPushdownE2E, PrunesDecimalColumnsOfEveryStorage) {
    TTempDir tempDir;
    for (const bool asInteger : {false, true}) {
        const std::string path = (tempDir.Path() /
            (asInteger ? "decimal-int.parquet" : "decimal-flba.parquet")).string();
        WriteFixture(path, asInteger);
        ExpectSameAsFullScan(
            path,
            "SELECT id FROM t WHERE decimal_value > 50.5",
            {2, 3});
        ExpectSameAsFullScan(
            path,
            "SELECT id FROM t WHERE decimal_value <= -9.5",
            {4});
        ExpectSameAsFullScan(
            path,
            "SELECT id FROM t WHERE decimal_value < 100",
            {0, 1, 4, 5});
        ExpectSameAsFullScan(
            path,
            "SELECT id FROM t WHERE wide_value < 0",
            {0, 1});
    }
}

TEST(RowGroupPushdownE2E, F32ColumnVsIntegerLiteralAbove2Pow24) {
    TTempDir tempDir;
    const std::string path = (tempDir.Path() / "large-real.parquet").string();
    WriteLargeRealFixture(path);

    // The kernel compares in f64, so 16777217 and 16777219 are not f32 grid points.
    ExpectSameAsFullScan(
        path, "SELECT id FROM t WHERE real_value < 16777217", {0, 1, 6, 7});
    ExpectSameAsFullScan(
        path, "SELECT id FROM t WHERE real_value > 16777219", {2, 3, 5});
    ExpectSameAsFullScan(
        path, "SELECT id FROM t WHERE real_value > 16777217", {2, 3, 4, 5});
    ExpectSameAsFullScan(
        path, "SELECT id FROM t WHERE real_value <= 16777217.5", {0, 1, 6, 7});
    ExpectSameAsFullScan(
        path, "SELECT id FROM t WHERE real_value >= 16777219.5", {2, 3, 5});
}

TEST(RowGroupPushdownE2E, AllPrunedProducesAnEmptyScan) {
    TTempDir tempDir;
    const std::string path =
        (tempDir.Path() / "empty-scan.parquet").string();
    WriteFixture(path);

    const auto pruned = RunQuery(
        path, "SELECT id FROM t WHERE signed_value > 1000", true);
    const auto full = RunQuery(
        path, "SELECT id FROM t WHERE signed_value > 1000", false);
    EXPECT_TRUE(pruned.Ids.empty());
    EXPECT_EQ(pruned.Ids, full.Ids);
    EXPECT_NE(pruned.Diagnostics.find("rg=0 may_be_true=0"), std::string::npos);
    EXPECT_NE(pruned.Diagnostics.find("rg=1 may_be_true=0"), std::string::npos);
    EXPECT_NE(pruned.Diagnostics.find("rg=2 may_be_true=0"), std::string::npos);
}

TEST(RowGroupPushdownE2E, AutoScanTasksUseSurvivingRowGroups) {
    TTempDir tempDir;
    const std::string path = (tempDir.Path() / "auto-scan.parquet").string();
    WriteFixture(path);
    constexpr std::string_view sql =
        "SELECT id FROM t WHERE signed_value > 50";
    const auto pruned = RunQuery(path, sql, true, true);
    const auto full = RunQuery(path, sql, false, true);
    EXPECT_EQ(pruned.Ids, (std::vector<int64_t>{2, 3}));
    EXPECT_EQ(pruned.Ids, full.Ids);
    EXPECT_NE(pruned.Diagnostics.find("scan_tasks=auto max_tasks=1 tasks=1"),
        std::string::npos);
    EXPECT_NE(full.Diagnostics.find("scan_tasks=auto max_tasks=3 tasks=3"),
        std::string::npos);
}

TEST(RowGroupPushdownE2E, AutoJoinRunsWithUnequalSourceWidths) {
    TTempDir tempDir;
    const std::string path = (tempDir.Path() / "auto-join.parquet").string();
    WriteFixture(path);
    TParquetFile file(path);
    // The id filter prunes r to one row group, so the join inputs differ in width.
    auto plan = BuildOptimizedPlan(
        "SELECT l.id FROM l JOIN r ON l.signed_value = r.signed_value "
        "WHERE r.id >= 2 AND r.id <= 3",
        {{"l", &file}, {"r", &file}});
    NScheduler::TSettings settings;
    settings.Scheduler.Mode = NScheduler::EExecutionMode::ThreadedScheduler;
    settings.Scheduler.WorkerCount = 2;
    settings.ScanSplit.TargetRowsPerTask = 1;
    settings.ScanSplit.TargetBytesPerTask = 0;
    settings.HashShuffle.PartitionCount = 2;
    auto lowered = NScheduler::LowerPlanToGraph(plan, SharedTestTypes(), settings, nullptr, TestAnnotation());
    std::unordered_map<std::string, size_t> lanes;
    for (const auto& node : lowered.Graph->Nodes()) {
        if (const auto label = ScanLaneLabel(*node); !label.empty()) {
            ++lanes[std::string(label)];
        }
    }
    EXPECT_EQ(lanes.at("source l"), 2u);
    EXPECT_EQ(lanes.at("source r"), 1u);
    auto threaded = RunPlan(plan, settings);
    EXPECT_EQ(ReadIds(*threaded), (std::vector<int64_t>{2, 3}));
    NScheduler::TSettings serialSettings;
    serialSettings.Scheduler.Mode = NScheduler::EExecutionMode::SingleThreadedScheduler;
    auto serial = RunPlan(plan, serialSettings);
    EXPECT_EQ(ReadIds(*serial), (std::vector<int64_t>{2, 3}));
}

// A runtime filter's key range skips a row group only when the statistics of
// an integer column bound it outside the range.
TEST(RowGroupPushdownE2E, KeyRangeSkipsRowGroupsByIntegerStatistics) {
    TTempDir tempDir;
    const std::string path = (tempDir.Path() / "key-range.parquet").string();
    WriteFixture(path);
    TParquetFile file(path);
    constexpr auto lowest = std::numeric_limits<int64_t>::min();
    constexpr auto highest = std::numeric_limits<int64_t>::max();

    // signed_value has {0, 1}, {100, 101}, {0, 1}.
    EXPECT_FALSE(file.MayContainIntegers(0, "signed_value", 2, 99));
    EXPECT_FALSE(file.MayContainIntegers(0, "signed_value", -5, -1));
    EXPECT_TRUE(file.MayContainIntegers(0, "signed_value", -5, 0));
    EXPECT_TRUE(file.MayContainIntegers(1, "signed_value", 101, 500));
    EXPECT_FALSE(file.MayContainIntegers(1, "signed_value", 102, 500));
    // unsigned_value has {4000000000, 4000000001} in row group 2.
    EXPECT_TRUE(file.MayContainIntegers(2, "unsigned_value", 4000000001, 4000000001));
    EXPECT_FALSE(file.MayContainIntegers(2, "unsigned_value", 0, 3999999999));
    // A range of no keys meets no row group with bounds.
    EXPECT_FALSE(file.MayContainIntegers(1, "id", highest, lowest));
    // NULLs alone, other types and unknown columns or row groups stay.
    EXPECT_TRUE(file.MayContainIntegers(0, "nullable_value", 5, 5));
    EXPECT_TRUE(file.MayContainIntegers(0, "float_value", 1000, 2000));
    // decimal_value is unscaled {50, 150}, {10050, 10150}, {-1000, -900};
    // wide_value bounds do not fit i64.
    EXPECT_FALSE(file.MayContainIntegers(0, "decimal_value", 151, 10049));
    EXPECT_TRUE(file.MayContainIntegers(1, "decimal_value", 10150, 10200));
    EXPECT_FALSE(file.MayContainIntegers(2, "decimal_value", -899, 0));
    EXPECT_TRUE(file.MayContainIntegers(0, "wide_value", 0, 0));
    const std::string integerPath = (tempDir.Path() / "key-range-int64.parquet").string();
    WriteFixture(integerPath, /*storeDecimalAsInteger=*/true);
    EXPECT_FALSE(TParquetFile(integerPath).MayContainIntegers(0, "decimal_value", 151, 10049));
    EXPECT_TRUE(file.MayContainIntegers(0, "missing", 1000, 2000));
    EXPECT_TRUE(file.MayContainIntegers(3, "signed_value", 1000, 2000));
}

// The scan lanes of the probe side get the filter of its build keys {100, 101}
// on the source column of the key, which is not l's first projected column.
TEST(RowGroupPushdownE2E, RuntimeFilterKeyRangeBindsProbeScan) {
    TTempDir tempDir;
    const std::string path = (tempDir.Path() / "runtime-filter.parquet").string();
    WriteFixture(path);
    TParquetFile file(path);
    auto plan = BuildSqlPlan(
        "SELECT l.id FROM l JOIN r ON l.unsigned_value = r.unsigned_value "
        "WHERE r.id >= 2 AND r.id <= 3",
        std::unordered_map<std::string, ITable*>{{"l", &file}, {"r", &file}});
    ApplyPlanPasses(TestTypes(), plan,
        {.EnableCbo = false, .ForceRuntimeFilters = true, .Annotation = TestAnnotation()});
    NScheduler::TSettings settings;
    settings.Scheduler.Mode = NScheduler::EExecutionMode::ThreadedScheduler;
    settings.Scheduler.WorkerCount = 2;
    settings.ScanSplit.TargetRowsPerTask = 1;
    settings.ScanSplit.TargetBytesPerTask = 0;
    auto lowered = NScheduler::LowerPlanToGraph(plan, SharedTestTypes(), settings, nullptr, TestAnnotation());
    size_t filteredLanes = 0;
    size_t rangeLanes = 0;
    for (const auto& node : lowered.NodeSpecs) {
        if (!node) {
            continue;
        }
        if (const auto* scan = std::get_if<NScheduler::TParquetScanNode>(&node->Body);
            scan && scan->Morsels && !scan->Morsels->RuntimeFilters.empty())
        {
            EXPECT_EQ(scan->Morsels->RuntimeFilters, (std::vector<NScheduler::TScanRuntimeFilterSpec>{
                {.Filter = 0, .Key = 0, .Column = "unsigned_value"}}));
            ++filteredLanes;
        }
        if (const auto* build = std::get_if<NScheduler::TRuntimeFilterBuildNode>(&node->Body);
            build && build->KeyRanges)
        {
            ++rangeLanes;
        }
    }
    const auto probeLanes = std::ranges::count_if(lowered.Graph->Nodes(), [](const auto& node) {
        return node->DebugLabel == "source l";
    });
    EXPECT_GT(probeLanes, 1);
    EXPECT_EQ(static_cast<std::ptrdiff_t>(filteredLanes), probeLanes);
    EXPECT_GT(rangeLanes, 0u);
    auto runtime = RunPlan(plan, settings);
    EXPECT_EQ(ReadIds(*runtime), (std::vector<int64_t>{2, 3}));
}

int main(int argc, char** argv) {
    ::testing::InitGoogleTest(&argc, argv);
    NQumir::NCodeGen::TLLVMInitializer initializer;
    return RUN_ALL_TESTS();
}
