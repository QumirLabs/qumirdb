#include <qdb/scheduler/connections/local.h>
#include <qdb/scheduler/tasks/runtime_adapter.h>
#include "mock_source.h"
#include "plan_runner.h"
#include "stage_kernel_test_util.h"
#include "test_types.h"

#include <qdb/exec/instrumentation/operator.h>
#include <qdb/io/row_layouts.h>
#include <qdb/kernel/compiler.h>
#include <qdb/kernel/builder.h>
#include <qdb/kernel/spec.h>
#include <qdb/plan/build.h>
#include <qdb/plan/ops/aggregate.h>
#include <qdb/plan/ops/join.h>
#include <qdb/plan/ops/project.h>
#include <qdb/plan/ops/source.h>
#include <qdb/plan/ops/union.h>
#include <qdb/plan/passes/column_pruning.h>
#include <qdb/plan/passes/typing.h>
#include <qdb/plan/types/decimal.h>
#include <qdb/plan/types/nullable.h>
#include <qdb/scheduler/instrumentation/task.h>
#include <qdb/lang/sql/parser.h>

#include <qumir/codegen/llvm/llvm_initializer.h>

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <numeric>
#include <sstream>
#include <thread>
#include <unordered_map>

using namespace NQdb;
using namespace NQdb::NScheduler;
using namespace NQumir::NAst;
using namespace NQumir::NAst::NLiterals;

namespace {

std::shared_ptr<TKernelSlot> MeasurementKernel() {
    // Prepared code may be shared; every test owns its mutable counters.
    return TKernelCompiler({.Types = SharedTestTypes(), .Annotation = TestAnnotation()}).CompileInstrumentation();
}

// Table `u` is `second` when given: a plan that reads two tables has several scan lanes.
TOperatorPtr SqlPlan(const std::string& sql, ITable& source, ITable* second = nullptr) {
    std::istringstream input(sql);
    NSql::TTokenStream tokens(input);
    NSql::TParser parser(TestTypes(), DefaultMaxNesting);
    auto parsed = parser.Parse(tokens);
    if (!parsed) {
        throw parsed.error();
    }
    auto plan = BuildPlan(TestTypes(), TestAnnotation(), *parsed, [&](NQumir::NAst::TTypeFactory& types, std::string_view table)
        -> std::expected<TOperatorPtr, NQumir::TError>
    {
        return NQumir::MakeIntrusive<TSourceOperator>(
            types, Borrow(second && table == "u" ? *second : source), std::string(table));
    });
    if (!plan) {
        throw plan.error();
    }
    AnnotateTypes(TestTypes(), *plan, TestAnnotation());
    ApplyColumnPruning(TestTypes(), *plan);
    return *plan;
}

uint64_t StageSum(const std::string& text, const std::string& kind, const std::string& field) {
    uint64_t total = 0;
    std::istringstream lines(text);
    std::string line;
    while (std::getline(lines, line)) {
        if (!line.starts_with("operator-stage ") || line.find(" kind=" + kind + " ") == std::string::npos) {
            continue;
        }
        auto begin = line.find(" " + field + "=");
        if (begin == std::string::npos) {
            throw std::runtime_error("missing instrumentation field " + field);
        }
        total += std::stoull(line.substr(begin + field.size() + 2));
    }
    return total;
}

} // namespace

TEST(OperatorInstrumentation, ResolvesLogicalAndPhysicalColumnWidths) {
    auto schema = TestTypes().MakeStruct(std::vector<std::pair<std::string, TTypePtr>>{
        {"decimal", MakeNullableType(TestTypes(), MakeDecimalType(TestTypes(), {18, 2}))},
        {"binint", BinIntStorageType(TestTypes())},
        {"date", TestTypes().MakeNamed("DATE", TestTypes().MakeInteger(TIntegerType::I32))},
        {"boolean", TestTypes().Make<TBoolType>()},
        {"text", MakeNullableType(TestTypes(), TestTypes().Make<TStringType>())},
        {"float", TestTypes().MakeFloat()},
    });
    // DECIMAL(18,2) is stored in i64.
    EXPECT_EQ(InstrumentationColumnWidths(schema), (std::vector<int64_t>{8, 16, 4, 1, -1, 8}));
    // Bool is bit-packed in row sets and strings carry no width.
    const auto layouts = RowLayouts(schema);
    ASSERT_EQ(layouts.size(), 6u);
    const std::vector<std::pair<int32_t, bool>> expected{{8, false}, {16, false}, {4, false}, {0, true}, {0, false}, {8, false}};
    for (size_t i = 0; i < layouts.size(); ++i) {
        EXPECT_EQ(layouts[i].Width, expected[i].first) << i;
        EXPECT_EQ(layouts[i].Bitmap, expected[i].second) << i;
    }
    EXPECT_THROW(RowLayouts(TestTypes().MakeInteger(TIntegerType::I32)), std::logic_error);
    auto unsupported = TestTypes().MakeStruct(std::vector<std::pair<std::string, TTypePtr>>{
        {"bad", TestTypes().MakeStruct(std::vector<std::pair<std::string, TTypePtr>>{})},
    });
    EXPECT_THROW(RowLayouts(unsupported), std::logic_error);
}

TEST(OperatorInstrumentation, RowLayoutsUnwrapNamedNullableChains) {
    auto named = [](TTypePtr type) {
        return TestTypes().MakeNamed("ALIAS", std::move(type));
    };
    auto schema = TestTypes().MakeStruct(std::vector<std::pair<std::string, TTypePtr>>{
        {"flag", named(MakeNullableType(TestTypes(), TestTypes().Make<TBoolType>()))},
        {"text", named(MakeNullableType(TestTypes(), TestTypes().Make<TStringType>()))},
    });
    const auto layouts = RowLayouts(schema);
    ASSERT_EQ(layouts.size(), 2u);
    EXPECT_TRUE(layouts[0].Bitmap);
    EXPECT_EQ(layouts[0].Width, 0);
    EXPECT_FALSE(layouts[1].Bitmap);
    EXPECT_EQ(layouts[1].Width, 0);
}

TEST(OperatorInstrumentation, CountsSelectedNonNullPayloadAndBothOffsetWidths) {
    auto kernel = MeasurementKernel();
    std::array<int32_t, 4> values = {10, 20, 30, 40};
    std::array<int32_t, 5> narrow = {0, 1, 4, 4, 9};
    std::array<int64_t, 5> wide = {0, 1, 4, 4, 9};
    std::array<uint8_t, 4> selection = {0, 2, 1, 255};
    uint8_t numericMask = 0b01011000;
    uint8_t stringMask = 0b00001110;
    char strings[] = "abcdefghi";
    for (const bool large : {false, true}) {
        TColumn columns[] = {
            {.Data = reinterpret_cast<char*>(values.data()), .Mask = &numericMask, .MaskBitOffset = 3},
            {.Data = strings, .Mask = &stringMask, .MaskBitOffset = 1,
                .Offsets = large ? static_cast<void*>(wide.data()) : static_cast<void*>(narrow.data()),
                .OffsetWidth = static_cast<uint8_t>(large ? 8 : 4)},
        };
        TRowSet batch{.ColumnCount = 2, .RowCount = 4, .Columns = columns,
            .Selection = selection.data(), .RefCount = 1};
        TRowSetInstrumentation counters{.Kernel = kernel, .Widths = {4, -1}};
        counters.Add(batch);
        EXPECT_EQ(counters.Rows, 3u);
        EXPECT_EQ(counters.Bytes, 11u);
        batch.Selection = nullptr;
        counters.Add(batch);
        EXPECT_EQ(counters.Rows, 7u);
        EXPECT_EQ(counters.Bytes, 27u);
        batch.RowCount = 0;
        counters.Add(batch);
        EXPECT_EQ(counters.Rows, 7u);
    }
}

TEST(OperatorInstrumentation, BackpressureRetriesDoNotCountFailedPushOrEmptyFetch) {
    auto kernel = MeasurementKernel();
    TOneToOneConnection connection(1);
    connection.Resize(1, 1);
    int64_t value = 42;
    TColumn column{.Data = reinterpret_cast<char*>(&value)};
    TRowSet batch{.ColumnCount = 1, .RowCount = 1, .Columns = &column, .RefCount = 1};
    TRowSetInstrumentation sent{.Kernel = kernel, .Widths = {8}};
    TRowSetInstrumentation received{.Kernel = kernel, .Widths = {8}};
    TOutputPort output{.Connection = &connection, .Instrumentation = &sent};
    TInputPort input{.Connection = &connection, .Instrumentation = &received};
    auto first = batch;
    EXPECT_TRUE(output.Push(std::move(first)));
    auto second = batch;
    EXPECT_FALSE(output.Push(std::move(second)));
    EXPECT_EQ(sent.Rows, 1u);
    TRowSet fetched{};
    EXPECT_EQ(input.Fetch(fetched), EFetchResult::OK);
    Release(&fetched);
    EXPECT_EQ(input.Fetch(fetched), EFetchResult::NO_DATA);
    EXPECT_EQ(received.Rows, 1u);
    EXPECT_EQ(received.Bytes, 8u);
    EXPECT_TRUE(output.Push(std::move(second)));
    EXPECT_EQ(sent.Rows, 2u);
    EXPECT_EQ(input.Fetch(fetched), EFetchResult::OK);
    Release(&fetched);
}

TEST(OperatorInstrumentation, CountsSwissGrowthAfterAnotherTableMovesToRows) {
    // A grouping-sets operator observes a table per set; a row-layout table
    // must not hide the doublings of a swiss one. Set (k, j) folds the input in
    // rows that never grow, set (k) its 100 groups in a swiss table of 8 slots.
    auto nullableI64 = MakeNullableType(TestTypes(), TestTypes().MakeInteger());
    const auto& inputType = *TestTypes().MakeStruct({
        {TAggregateOperator::GroupingIdColumn, TestTypes().MakeInteger(TIntegerType::I32)},
        {"k", nullableI64},
        {"j", nullableI64},
    });
    const std::vector<std::string> keys = {TAggregateOperator::GroupingIdColumn, "k", "j"};
    auto spec = NKernel::BuildAggregateKernelSpec(
        TestTypes(), TestAnnotation(), inputType, keys, {{.Name = "n", .Func = "count"}});
    spec.AggregateRowLayout = true;
    const auto mergeSpec = NKernel::BuildAggregateKernelSpec(
        TestTypes(), TestAnnotation(), *static_cast<const TStructType*>(spec.OutputSchema), keys,
        {{.Name = "n", .Func = "sum", .Arg = NQumir::MakeIntrusive<TIdentExpr>(NQumir::TLocation{}, "n")}});
    const auto kernels = TKernelCompiler({.Types = SharedTestTypes(), .Annotation = TestAnnotation()})
        .CompileGroupingSetsAggregate(spec, mergeSpec);
    TOperatorInstrumentation counters;
    counters.Kernel = MeasurementKernel();
    std::array<int64_t, 100> k;
    std::iota(k.begin(), k.end(), 0);
    std::array<int64_t, 100> j{};
    std::array columns{
        TColumn{.Data = reinterpret_cast<char*>(k.data())},
        TColumn{.Data = reinterpret_cast<char*>(j.data())},
    };
    const auto words = GroupingSetsStageWords(
        {{0, 1}, {0}}, 2, {.Layout = EAggregateTableLayout::Row, .InitialGroups = 1024},
        kernels.Sets.StringMetadataBuffers, {.InitialCapacity = 8}, kernels.Merge.StringMetadataBuffers);
    for (auto& output : NTest::RunStageKernel(kernels.Slot, words,
             {TRowSet{.ColumnCount = 2, .RowCount = 100, .Columns = columns.data(), .RefCount = 1}}, &counters))
    {
        Release(&output);
    }
    EXPECT_TRUE(counters.RowLayout);
    EXPECT_GT(counters.Rehashes, 0u);
    EXPECT_EQ(counters.Rehashes, counters.HashGrowthEvents);
}

TEST(OperatorInstrumentation, StringStateMemoryCountsOnlyTheGroupsAfterRehash) {
    // The string reducer buffers are indexed by dense group; a rehash leaves
    // the entries past Size uninitialized, so measuring up to the capacity
    // summed garbage. The same groups with strings 8 bytes longer must
    // measure exactly 8 bytes more per group.
    constexpr int64_t groups = 200000;
    auto measure = [](int64_t length) {
        const auto& inputType = *TestTypes().MakeStruct({{"k", TestTypes().Make<TStringType>()},
            {"s", TestTypes().Make<TStringType>()}});
        auto spec = NKernel::BuildAggregateKernelSpec(TestTypes(), TestAnnotation(), inputType, {"k"}, {{.Name = "m",
            .Func = "min", .Arg = NQumir::MakeIntrusive<TIdentExpr>(NQumir::TLocation{}, "s")}});
        auto kernels = NTest::CompileAggregateKernel(TKernelCompiler({.Types = SharedTestTypes(), .Annotation = TestAnnotation()}), spec);
        TOperatorInstrumentation counters;
        counters.Kernel = MeasurementKernel();
        std::string keys;
        std::vector<int64_t> keyOffsets(groups + 1);
        for (int64_t i = 0; i < groups; ++i) {
            keyOffsets[i] = keys.size();
            keys += "key-" + std::to_string(i);
        }
        keyOffsets[groups] = keys.size();
        std::string data(static_cast<size_t>(groups * length), 'x');
        std::vector<int64_t> offsets(groups + 1);
        for (int64_t i = 0; i <= groups; ++i) {
            offsets[i] = i * length;
        }
        TColumn columns[] = {{.Data = keys.data(), .Offsets = keyOffsets.data(), .OffsetWidth = 8},
            {.Data = data.data(), .Offsets = offsets.data(), .OffsetWidth = 8}};
        auto outputs = NTest::RunStageKernel(kernels.Slot,
            NTest::AggregateWords(kernels, {.InitialCapacity = 8}),
            {TRowSet{.ColumnCount = 2, .RowCount = groups, .Columns = columns, .RefCount = 1}}, &counters);
        EXPECT_EQ(counters.Groups, static_cast<uint64_t>(groups));
        EXPECT_GT(counters.Rehashes, 0u);
        for (auto& output : outputs) {
            Release(&output);
        }
        return counters.HashMemoryPeakBytes;
    };
    const auto shortStrings = measure(8);
    const auto longStrings = measure(16);
    EXPECT_EQ(longStrings - shortStrings, static_cast<uint64_t>(groups * 8));
}

TEST(OperatorInstrumentation, DisabledPlanHasNoMeasurementProgramOrCounters) {
    TMockSource source({"k"});
    auto plan = SqlPlan("SELECT k FROM t", source);
    auto lowered = LowerPlanToGraph(plan, SharedTestTypes(), {}, nullptr, TestAnnotation());
    for (const auto& kernel : lowered.Kernels) {
        EXPECT_NE(kernel.Name, "instrumentation");
    }
    for (const auto& node : lowered.Graph->Nodes()) {
        EXPECT_EQ(node->Instrumentation, nullptr);
    }
}

TEST(OperatorInstrumentation, ReportsFilterAggregateCardinalitiesInBothSchedulers) {
    for (const auto mode : {EExecutionMode::SingleThreadedScheduler, EExecutionMode::ThreadedScheduler}) {
        std::array<int64_t, 100> keys;
        std::array<int64_t, 100> values;
        for (size_t i = 0; i < keys.size(); ++i) {
            keys[i] = i % 10;
            values[i] = i;
        }
        TColumn columns[] = {{.Data = reinterpret_cast<char*>(keys.data())},
            {.Data = reinterpret_cast<char*>(values.data())}};
        TRowSet batch{.ColumnCount = 2, .RowCount = 100, .Columns = columns, .RefCount = 1};
        TMockSource source({"k", "v"}, {batch});
        auto plan = SqlPlan("SELECT k, SUM(v) AS s FROM t WHERE v >= 10 GROUP BY k", source);
        TSettings settings;
        settings.Scheduler.Mode = mode;
        settings.Scheduler.WorkerCount = 2;
        settings.HashShuffle.PartitionCount = 4;
        std::ostringstream instrumentation;
        settings.Instrumentation.Operators = true;
        settings.Instrumentation.Output = &instrumentation;
        auto runtime = RunPlan(plan, settings);
        TRowSet output{};
        size_t groups = 0;
        while (runtime->Next(output)) {
            groups += output.RowCount;
            for (int64_t i = 0; i < output.RowCount; ++i) {
                const auto key = reinterpret_cast<int64_t*>(output.Columns[0].Data)[i];
                const auto sum = reinterpret_cast<int64_t*>(output.Columns[1].Data)[i];
                EXPECT_EQ(sum, 450 + key * 9);
            }
            Release(&output);
        }
        EXPECT_EQ(groups, 10u);
        EXPECT_EQ(StageSum(instrumentation.str(), "source", "rows_out"), 100u);
        // The scan lane runs in the filter's task and counts the rows it read.
        EXPECT_EQ(StageSum(instrumentation.str(), "source", "task_rows_max"), 100u);
        EXPECT_EQ(StageSum(instrumentation.str(), "filter", "rows_out"), 90u);
        EXPECT_EQ(StageSum(instrumentation.str(), "aggregate", "groups"), 10u);
        EXPECT_EQ(StageSum(instrumentation.str(), "aggregate", "rows_in"), 90u);
        EXPECT_EQ(StageSum(instrumentation.str(), "aggregate", "rows_out"), 10u);
        EXPECT_NE(instrumentation.str().find("partition_skew="), std::string::npos);
    }
}

TEST(OperatorInstrumentation, WindowRetainsItsInputUpToItsOutput) {
    for (const auto mode : {EExecutionMode::SingleThreadedScheduler, EExecutionMode::ThreadedScheduler}) {
        std::array<int64_t, 4> keys = {1, 2, 1, 2};
        std::array<int64_t, 4> values = {5, 3, 2, 4};
        TColumn columns[] = {{.Data = reinterpret_cast<char*>(keys.data())},
            {.Data = reinterpret_cast<char*>(values.data())}};
        TRowSet batch{.ColumnCount = 2, .RowCount = 4, .Columns = columns, .RefCount = 1};
        TMockSource source({"k", "v"}, {batch, batch});
        auto plan = SqlPlan("SELECT k, v, SUM(v) OVER (PARTITION BY k ORDER BY v) AS s FROM t", source);
        TSettings settings;
        settings.Scheduler.Mode = mode;
        settings.Scheduler.WorkerCount = 2;
        settings.HashShuffle.PartitionCount = 1;
        std::ostringstream instrumentation;
        settings.Instrumentation.Operators = true;
        settings.Instrumentation.Output = &instrumentation;
        auto runtime = RunPlan(plan, settings);
        TRowSet output{};
        while (runtime->Next(output)) {
            Release(&output);
        }
        // Eight rows: two columns in, three out.
        EXPECT_EQ(StageSum(instrumentation.str(), "window", "retained_input_peak_bytes"), 128u);
        EXPECT_EQ(StageSum(instrumentation.str(), "window", "retained_input_bytes"), 0u);
        EXPECT_EQ(StageSum(instrumentation.str(), "window", "materialized_bytes"), 192u);
    }
}

// The carries between the lanes of a window over key ranges are no rows of the query.
TEST(OperatorInstrumentation, WindowRangesCountOnlyTheRowsOfTheirInput) {
    for (const auto mode : {EExecutionMode::SingleThreadedScheduler, EExecutionMode::ThreadedScheduler}) {
        std::array<int64_t, 200> keys;
        std::array<int64_t, 200> values;
        for (size_t i = 0; i < keys.size(); ++i) {
            keys[i] = i;
            values[i] = i % 7 + 1;
        }
        TColumn first[] = {{.Data = reinterpret_cast<char*>(keys.data())},
            {.Data = reinterpret_cast<char*>(values.data())}};
        TColumn second[] = {{.Data = reinterpret_cast<char*>(keys.data() + 100)},
            {.Data = reinterpret_cast<char*>(values.data() + 100)}};
        TMockSource t({"k", "v"}, {{.ColumnCount = 2, .RowCount = 100, .Columns = first, .RefCount = 1}});
        TMockSource u({"k", "v"}, {{.ColumnCount = 2, .RowCount = 100, .Columns = second, .RefCount = 1}});
        auto plan = SqlPlan(
            "SELECT k, SUM(v) OVER (ORDER BY k) AS s FROM (SELECT k, v FROM t UNION ALL SELECT k, v FROM u)", t, &u);
        TSettings settings;
        settings.Scheduler.Mode = mode;
        settings.Scheduler.WorkerCount = 2;
        settings.HashShuffle.PartitionCount = 3;
        settings.Window.RangePartition = EWindowRangeMode::On;
        std::ostringstream instrumentation;
        settings.Instrumentation.Operators = true;
        settings.Instrumentation.Output = &instrumentation;
        auto runtime = RunPlan(plan, settings);
        std::unordered_map<int64_t, int64_t> sums;
        TRowSet output{};
        while (runtime->Next(output)) {
            for (int64_t i = 0; i < output.RowCount; ++i) {
                sums[reinterpret_cast<int64_t*>(output.Columns[0].Data)[i]] =
                    reinterpret_cast<int64_t*>(output.Columns[1].Data)[i];
            }
            Release(&output);
        }
        ASSERT_EQ(sums.size(), 200u);
        int64_t expected = 0;
        for (size_t i = 0; i < keys.size(); ++i) {
            expected += values[i];
            EXPECT_EQ(sums[i], expected);
        }
        EXPECT_NE(instrumentation.str().find("window-route"), std::string::npos);
        EXPECT_EQ(StageSum(instrumentation.str(), "window", "rows_in"), 200u);
        EXPECT_EQ(StageSum(instrumentation.str(), "window", "rows_out"), 200u);
    }
}

TEST(OperatorInstrumentation, StreamingResidualsKeepCountersAcrossFinalization) {
    for (const auto mode : {EExecutionMode::SingleThreadedScheduler, EExecutionMode::ThreadedScheduler}) {
        for (const auto joinType : {EJoinType::Left, EJoinType::Right, EJoinType::LeftSemi}) {
            const size_t joined = joinType == EJoinType::LeftSemi ? 2 : 4;
            std::array<int64_t, 4> leftKeys = {1, 1, 2, 3};
            std::array<int64_t, 4> leftValues = {10, 30, 20, 40};
            std::array<int64_t, 4> rightKeys = {1, 1, 2, 4};
            std::array<int64_t, 4> rightValues = {5, 15, 25, 50};
            TColumn leftColumns[] = {{.Data = reinterpret_cast<char*>(leftKeys.data())},
                {.Data = reinterpret_cast<char*>(leftValues.data())}};
            TColumn rightColumns[] = {{.Data = reinterpret_cast<char*>(rightKeys.data())},
                {.Data = reinterpret_cast<char*>(rightValues.data())}};
            TRowSet leftBatch{.ColumnCount = 2, .RowCount = 4, .Columns = leftColumns, .RefCount = 1};
            TRowSet rightBatch{.ColumnCount = 2, .RowCount = 4, .Columns = rightColumns, .RefCount = 1};
            TMockSource left({"lk", "lv"}, {leftBatch});
            TMockSource right({"rk", "rv"}, {rightBatch});
            auto residual = NKernel::NOz::Bin("<"_op, NKernel::NOz::Ident("lv"), NKernel::NOz::Ident("rv"));
            auto plan = NQumir::MakeIntrusive<TJoinOperator>(TestTypes(),
                NQumir::MakeIntrusive<TSourceOperator>(TestTypes(), Borrow(left), "l"),
                NQumir::MakeIntrusive<TSourceOperator>(TestTypes(), Borrow(right), "r"),
                std::vector<TJoinKey>{{"lk", "rk"}}, joinType, std::move(residual));
            AnnotateTypes(TestTypes(), plan, TestAnnotation());
            ApplyColumnPruning(TestTypes(), plan);
            TSettings settings;
            settings.Scheduler.Mode = mode;
            settings.Scheduler.WorkerCount = 2;
            settings.HashShuffle.PartitionCount = 1;
            // The row table would take the SEMI join.
            settings.Join.Table = EJoinTableKind::Symmetric;
            std::ostringstream instrumentation;
            settings.Instrumentation.Operators = true;
            settings.Instrumentation.Output = &instrumentation;
            auto runtime = RunPlan(plan, settings);
            TRowSet output{};
            size_t rows = 0;
            while (runtime->Next(output)) {
                rows += output.RowCount;
                Release(&output);
            }
            EXPECT_EQ(rows, joined);
            EXPECT_EQ(StageSum(instrumentation.str(), "source", "rows_out"), 8u);
            EXPECT_EQ(StageSum(instrumentation.str(), "join", "rows_in"), 8u);
            EXPECT_EQ(StageSum(instrumentation.str(), "join", "rows_out"), joined);
            // The keys of the build side; the counters outlive the freed tables.
            EXPECT_EQ(StageSum(instrumentation.str(), "join", "groups"), 3u);
            EXPECT_EQ(StageSum(instrumentation.str(), "join", "rehashes"), 0u);
            // The join gives its batches back when it finishes.
            EXPECT_EQ(StageSum(instrumentation.str(), "join", "retained_input_bytes"), 0u);
            EXPECT_GT(StageSum(instrumentation.str(), "join", "retained_input_peak_bytes"), 0u);
            EXPECT_GT(StageSum(instrumentation.str(), "join", "hash_memory_peak_bytes"), 0u);
        }
    }
}

TEST(OperatorInstrumentation, UnionShufflesKeepTheirOwnInputSchemas) {
    for (const auto mode : {EExecutionMode::SingleThreadedScheduler, EExecutionMode::ThreadedScheduler}) {
        std::array<int64_t, 100> keys;
        std::array<int64_t, 100> values;
        for (size_t i = 0; i < keys.size(); ++i) {
            keys[i] = i % 10;
            values[i] = i;
        }
        TColumn columns[] = {{.Data = reinterpret_cast<char*>(keys.data())},
            {.Data = reinterpret_cast<char*>(values.data())}};
        TRowSet batch{.ColumnCount = 2, .RowCount = 100, .Columns = columns, .RefCount = 1};
        TMockSource first({"k", "v"}, {batch});
        std::array<int64_t, 10> matches;
        std::iota(matches.begin(), matches.end(), 0);
        TColumn matchColumn{.Data = reinterpret_cast<char*>(matches.data())};
        TRowSet matchBatch{.ColumnCount = 1, .RowCount = 10, .Columns = &matchColumn, .RefCount = 1};
        TMockSource second({"r"}, {matchBatch});
        TMockSource third({"k", "v"}, {batch});
        TMockSource fourth({"r"}, {matchBatch});
        auto branch = [](ITable& firstInput, ITable& secondInput) -> TOperatorPtr {
            auto inputs = NQumir::MakeIntrusive<TJoinOperator>(TestTypes(),
                NQumir::MakeIntrusive<TSourceOperator>(TestTypes(), Borrow(firstInput), "t"),
                NQumir::MakeIntrusive<TSourceOperator>(TestTypes(), Borrow(secondInput), "u"),
                std::vector<TJoinKey>{{"k", "r"}}, EJoinType::Inner, nullptr);
            auto grouped = NQumir::MakeIntrusive<TAggregateOperator>(TestTypes(), inputs,
                std::vector<std::string>{"k"}, std::vector<TAggregateSpec>{
                    {.Name = "s", .Func = "sum", .Arg = NQumir::MakeIntrusive<TIdentExpr>(NQumir::TLocation{}, "v")}});
            return NQumir::MakeIntrusive<TProjectOperator>(TestTypes(), grouped,
                std::vector<TProjectionSpec>{
                    {.Name = "s", .Expression = NQumir::MakeIntrusive<TIdentExpr>(NQumir::TLocation{}, "s")}});
        };
        auto plan = NQumir::MakeIntrusive<TUnionAllOperator>(TestTypes(), std::vector<TOperatorPtr>{
            branch(first, second), branch(third, fourth)});
        AnnotateTypes(TestTypes(), plan, TestAnnotation());
        ApplyColumnPruning(TestTypes(), plan);
        TSettings settings;
        settings.Scheduler.Mode = mode;
        settings.Scheduler.WorkerCount = 2;
        settings.HashShuffle.PartitionCount = 4;
        std::ostringstream instrumentation;
        settings.Instrumentation.Operators = true;
        settings.Instrumentation.Output = &instrumentation;
        auto runtime = RunPlan(plan, settings);
        std::unordered_map<int64_t, size_t> counts;
        TRowSet output{};
        while (runtime->Next(output)) {
            ASSERT_EQ(output.ColumnCount, 1);
            for (int64_t i = 0; i < output.RowCount; ++i) {
                ++counts[reinterpret_cast<int64_t*>(output.Columns[0].Data)[i]];
            }
            Release(&output);
        }
        ASSERT_EQ(counts.size(), 10u);
        for (int64_t key = 0; key < 10; ++key) {
            EXPECT_EQ(counts[450 + key * 10], 2u);
        }
        EXPECT_EQ(StageSum(instrumentation.str(), "source", "rows_out"), 220u);
    }
}

// An open output has room for the rows that it takes until the byte target. The
// selected rows give their size: the dropped ones may be much longer.
TEST(OperatorInstrumentation, ShuffleSizesItsOutputsForTheRowsTheyTake) {
    constexpr size_t outputs = 2;
    auto check = [&](size_t columns, size_t rows, size_t batches, size_t length,
        size_t droppedLength, size_t targetBytes)
    {
        SCOPED_TRACE(columns);
        // Both rows of every other pair are dropped if they have another length.
        std::string data;
        std::vector<int32_t> offsets = {0};
        std::vector<uint8_t> selection;
        for (size_t row = 0; row < rows; ++row) {
            const bool keep = length == droppedLength || row % 4 < 2;
            data.append(keep ? length : droppedLength, 'x');
            offsets.push_back(static_cast<int32_t>(data.size()));
            selection.push_back(keep ? 0xff : 0);
        }
        const auto selected = static_cast<size_t>(std::count(selection.begin(), selection.end(), 0xff));
        std::vector<TColumn> strings(columns,
            {.Data = data.data(), .Offsets = offsets.data(), .OffsetWidth = 4});
        TTaskNode node;
        node.Instrumentation = std::make_unique<TOperatorInstrumentation>();
        node.Instrumentation->Kernel = MeasurementKernel();
        node.Instrumentation->Inputs.reserve(1);
        const std::vector<TValueLayout> layouts(columns);
        TOneToOneConnection input(1);
        input.Resize(1, 1);
        input.SetRowLayouts(layouts);
        std::vector<std::unique_ptr<TGatherConnection>> output;
        std::vector<TOutputPort> ports;
        for (size_t partition = 0; partition < outputs; ++partition) {
            output.push_back(std::make_unique<TGatherConnection>(1));
            output.back()->SetRowLayouts(layouts);
            ports.push_back(TOutputPort{.Connection = output.back().get()});
        }
        auto code = std::make_shared<THashShuffleCode>(
            [](TRowSet* batch, uint64_t* hashes) {
                std::iota(hashes, hashes + batch->RowCount, uint64_t{0});
                return true;
            }, layouts, 16384, 16384, targetBytes);
        THashShuffleTask task(code, TInputPort{.Connection = &input}, std::move(ports));
        node.Task = &task;
        TTaskInstrumentationSetup setup(node);
        task.ConfigureInstrumentation(setup);
        // The byte target counts the strings and their offsets, not the hash.
        const size_t rowBytes = columns * (length + sizeof(int64_t));
        const size_t hashedBytes = rowBytes + sizeof(uint64_t);
        for (size_t batch = 1; batch <= batches; ++batch) {
            ASSERT_TRUE(input.Push(0, TRowSet{.ColumnCount = static_cast<int64_t>(columns),
                .RowCount = static_cast<int64_t>(rows), .Columns = strings.data(),
                .Selection = selection.data(), .RefCount = 1}));
            ASSERT_EQ(task.Execute(), ETaskResult::OK);
            ASSERT_EQ(node.Instrumentation->Output.Rows, 0u);
            const size_t room = node.Instrumentation->RetainedInputBytes;
            EXPECT_GE(room, outputs * targetBytes);
            EXPECT_LE(room, batch * selected * hashedBytes
                + outputs * targetBytes * 17 / 16 * hashedBytes / rowBytes);
        }
        input.Finish(0);
        EXPECT_EQ(task.Execute(), ETaskResult::FINISHED);
        for (auto& connection : output) {
            TRowSet rowSet{};
            ASSERT_EQ(connection->Fetch(0, rowSet), EFetchResult::OK);
            EXPECT_EQ(static_cast<size_t>(rowSet.RowCount), batches * selected / outputs);
            Release(&rowSet);
        }
    };
    check(8, 128, 1, 500, 500, 1 << 20);
    check(1, 1024, 4, 10, 4000, 1 << 16);
}

// Two selected rows of a 160000-byte input go to two partitions. The shuffle
// copies them and releases the input: it retains the buffers of its open
// outputs, sized for the output target, and then its pending outputs.
TEST(OperatorInstrumentation, ShuffleAccountsTheBuffersOfItsOpenOutputs) {
    for (size_t retentionBudget : {1048576u, 1u}) {
        SCOPED_TRACE(retentionBudget);
        TTaskNode node;
        node.Instrumentation = std::make_unique<TOperatorInstrumentation>();
        node.Instrumentation->Kernel = MeasurementKernel();
        node.Instrumentation->Inputs.reserve(1);
        std::array<int64_t, 10000> keys;
        std::array<int64_t, 10000> values;
        std::array<uint8_t, 10000> selected{};
        for (size_t i = 0; i < keys.size(); ++i) {
            keys[i] = i % 2;
            values[i] = i;
        }
        selected[9998] = selected[9999] = 0xff;
        TColumn columns[] = {{.Data = reinterpret_cast<char*>(keys.data())},
            {.Data = reinterpret_cast<char*>(values.data())}};
        TRowSet batch{.ColumnCount = 2, .RowCount = 10000, .Columns = columns,
            .Selection = selected.data(), .RefCount = 1};
        auto i64 = TestTypes().MakeInteger();
        auto schema = TestTypes().MakeStruct(std::vector<std::pair<std::string, TTypePtr>>{
            {"k", i64}, {"v", i64}});
        auto hash = TKernelCompiler({.Types = SharedTestTypes(), .Annotation = TestAnnotation()}).CompileAggregateHash(*schema, {"k"});
        std::vector<uint64_t> hashes(10000);
        ASSERT_TRUE(hash(&batch, hashes.data()));
        ASSERT_NE(hashes[9998] % 4, hashes[9999] % 4);
        auto code = std::make_shared<THashShuffleCode>(hash, RowLayouts(schema), 16384, 65536, retentionBudget);
        TOneToOneConnection input(1);
        input.Resize(1, 1);
        std::vector<std::unique_ptr<TGatherConnection>> output;
        std::vector<TOutputPort> ports;
        input.SetRowLayouts(RowLayouts(schema));
        for (size_t partition = 0; partition < 4; ++partition) {
            output.push_back(std::make_unique<TGatherConnection>(1));
            output.back()->SetRowLayouts(RowLayouts(schema));
            ports.push_back(TOutputPort{.Connection = output.back().get()});
        }
        THashShuffleTask task(code, TInputPort{.Connection = &input}, std::move(ports));
        node.Task = &task;
        TTaskInstrumentationSetup setup(node);
        task.ConfigureInstrumentation(setup);
        ASSERT_TRUE(input.Push(0, std::move(batch)));
        input.Finish(0);
        EXPECT_EQ(task.Execute(), ETaskResult::OK);
        EXPECT_EQ(node.Instrumentation->Inputs[0].Rows, 2u);
        // A 1 MiB target opens two outputs of 16384 rows: two columns and the
        // hash, 8 bytes each. A one-byte target emits each row at once: two
        // pending one-row outputs of 16 bytes.
        const bool open = retentionBudget > 1;
        const uint64_t expectedPeak = open ? 2u * 16384u * 24u : 32u;
        EXPECT_EQ(node.Instrumentation->Output.Rows, open ? 0u : 2u);
        EXPECT_EQ(node.Instrumentation->RetainedInputBytes, open ? expectedPeak : 0u);
        EXPECT_EQ(task.Execute(), ETaskResult::FINISHED);
        EXPECT_EQ(node.Instrumentation->Output.Rows, 2u);
        EXPECT_EQ(node.Instrumentation->RetainedInputBytes, 0u);
        EXPECT_EQ(node.Instrumentation->RetainedInputPeakBytes, expectedPeak);
        EXPECT_EQ(node.Instrumentation->BuildMemoryPeakBytes, expectedPeak);
        for (size_t partition = 0; partition < 4; ++partition) {
            TRowSet rowSet{};
            while (output[partition]->Fetch(0, rowSet) == EFetchResult::OK) {
                EXPECT_EQ(rowSet.RowCount, 1);
                EXPECT_EQ(rowSet.Selection, nullptr);
                Release(&rowSet);
            }
        }
    }
}

namespace {

TRowSet* ObservingKernelBatch = nullptr;

void* ObservingKernelCreate(const TKernelParams* params) {
    return const_cast<TKernelParams*>(params);
}

// Keeps its batch while it builds a table of three keys, then drops both.
int64_t ObservingKernelExecute(void*, int64_t port, TRowSet* input, TRowSet*) {
    if (port == KernelNoInput) {
        return KernelNeedInput;
    }
    if (input) {
        ObservingKernelBatch = qdb_kernel_keep(input);
        qdb_observe_retained(ObservingKernelBatch, 0);
        qdb_observe_build_table(0, 3, 8, 100);
        return KernelNeedInput;
    }
    qdb_observe_hash_released(0);
    qdb_observe_released(ObservingKernelBatch, 0);
    qdb_kernel_release(ObservingKernelBatch);
    return KernelFinished;
}

} // namespace

TEST(OperatorInstrumentation, KernelsReportToTheCountersOfTheirTask) {
    std::array<int64_t, 4> values{1, 2, 3, 4};
    TColumn column{.Data = reinterpret_cast<char*>(values.data())};
    TOneToOneConnection input(1);
    TOneToOneConnection output(1);
    auto slot = std::make_shared<TKernelSlot>();
    slot->Fns = {
        reinterpret_cast<void*>(&ObservingKernelCreate),
        reinterpret_cast<void*>(&ObservingKernelExecute),
    };
    TKernelTask task(
        std::make_shared<TKernelCode>(TKernelCode{.Slot = slot, .Words = {-1}}),
        {TInputPort{.Connection = &input}}, TOutputPort{.Connection = &output});
    TTaskNode node;
    node.Task = &task;
    node.Instrumentation = std::make_unique<TOperatorInstrumentation>();
    node.Instrumentation->Kernel = MeasurementKernel();
    auto schema = TestTypes().MakeStruct(std::vector<std::pair<std::string, TTypePtr>>{
        {"v", TestTypes().MakeInteger()}});
    input.SetRowLayouts(RowLayouts(schema));
    output.SetRowLayouts(RowLayouts(schema));
    TTaskInstrumentationSetup setup(node);
    task.ConfigureInstrumentation(setup);
    ASSERT_TRUE(input.Push(0, TRowSet{.ColumnCount = 1, .RowCount = 4, .Columns = &column, .RefCount = 1}));
    TExecutionState state(1);
    TExecutionContext context{.State = &state};

    EXPECT_EQ(ExecuteTask(node, context), ETaskResult::NEED_DATA);
    const auto& counters = *node.Instrumentation;
    EXPECT_EQ(counters.RetainedInputBytes, 32u);
    EXPECT_EQ(counters.Groups, 3u);
    EXPECT_EQ(counters.HashCapacity, 8u);
    input.Finish(0);
    EXPECT_EQ(ExecuteTask(node, context), ETaskResult::FINISHED);
    EXPECT_EQ(counters.RetainedInputBytes, 0u);
    EXPECT_EQ(counters.RetainedInputPeakBytes, 32u);
    EXPECT_EQ(counters.HashMemoryPeakBytes, 100u);
    EXPECT_EQ(counters.BuildMemoryPeakBytes, 132u);
    // Outside its task a kernel reports to no one.
    qdb_observe_build_table(0, 5, 16, 1000);
    EXPECT_EQ(counters.Groups, 3u);
}

TEST(OperatorInstrumentation, KernelsReportTheirHashTables) {
    auto i64 = TestTypes().MakeInteger();
    const auto& inputType = *TestTypes().MakeStruct({{"k", i64}});
    auto spec = NKernel::BuildAggregateKernelSpec(TestTypes(), TestAnnotation(), inputType, {"k"}, {{.Name = "n", .Func = "count"}});
    const auto kernels = NTest::CompileAggregateKernel(TKernelCompiler({.Types = SharedTestTypes(), .Annotation = TestAnnotation()}), spec);
    std::array<int64_t, 100> keys;
    std::iota(keys.begin(), keys.end(), 0);
    TColumn first{.Data = reinterpret_cast<char*>(keys.data())};
    TColumn second{.Data = reinterpret_cast<char*>(keys.data() + 50)};
    TOneToOneConnection input(2);
    TOneToOneConnection output(1);
    // The aggregate stage, with a swiss table of 16 slots: one SSE2 group.
    TKernelTask task(
        std::make_shared<TKernelCode>(TKernelCode{
            .Slot = kernels.Slot,
            .Words = NTest::AggregateWords(kernels, {.InitialCapacity = 16})}),
        {TInputPort{.Connection = &input}}, TOutputPort{.Connection = &output});
    TTaskNode node;
    node.Task = &task;
    node.Instrumentation = std::make_unique<TOperatorInstrumentation>();
    node.Instrumentation->Kernel = MeasurementKernel();
    TExecutionState state(1);
    TExecutionContext context{.State = &state};

    // The call without input builds no table yet.
    EXPECT_EQ(ExecuteTask(node, context), ETaskResult::NEED_DATA);
    const auto& counters = *node.Instrumentation;
    EXPECT_FALSE(counters.HasHash);
    ASSERT_TRUE(input.Push(0, TRowSet{.ColumnCount = 1, .RowCount = 50, .Columns = &first, .RefCount = 1}));
    ASSERT_TRUE(input.Push(0, TRowSet{.ColumnCount = 1, .RowCount = 50, .Columns = &second, .RefCount = 1}));
    EXPECT_EQ(ExecuteTask(node, context), ETaskResult::NEED_DATA);
    EXPECT_EQ(counters.Groups, 100u);
    EXPECT_EQ(counters.HashCapacity, 128u);
    // Every doubling from 16 to 128 slots, over two batches.
    EXPECT_EQ(counters.Rehashes, 3u);
    EXPECT_EQ(counters.Rehashes, counters.HashGrowthEvents);
    // 128 slots of 33 bytes for the i64 key and the count, and the count's buffer pointer.
    const auto memory = counters.HashMemoryPeakBytes;
    EXPECT_EQ(memory, 128u * 33u + 8u);
    input.Finish(0);
    EXPECT_EQ(ExecuteTask(node, context), ETaskResult::FINISHED);
    EXPECT_EQ(counters.HashMemoryPeakBytes, memory);
    EXPECT_EQ(counters.BuildMemoryPeakBytes, memory);
    TRowSet groups{};
    ASSERT_EQ(output.Fetch(0, groups), EFetchResult::OK);
    EXPECT_EQ(groups.RowCount, 100);
    Release(&groups);
}

// The windowed aggregate reports the table of each window. A closed window hands its id on, and
// the table of the next one counts as new: the groups and capacities add up, and so do the
// rehashes of each table from its own slots, while the memory peak stays that of one window.
TEST(OperatorInstrumentation, WindowedAggregateReportsTheTableOfEachWindow) {
    auto i64 = TestTypes().MakeInteger();
    const auto& inputType = *TestTypes().MakeStruct({{"w", i64}, {"k", i64}});
    auto spec = NKernel::BuildAggregateKernelSpec(
        TestTypes(), TestAnnotation(), inputType, {"w", "k"}, {{.Name = "n", .Func = "count"}});
    TKernelCompiler compiler({.Types = SharedTestTypes(), .Annotation = TestAnnotation()});
    const auto kernel = NTest::CompileAggregateKernel(compiler, spec, EPipelineSinkKind::WindowedAggregate);
    TOperatorInstrumentation counters;
    counters.Kernel = MeasurementKernel();
    NTest::TStageKernelRun run(kernel.Slot,
        NTest::AggregateWords(kernel, {.InitialCapacity = 16}, NScheduler::FallbackPipelineWindowRows,
            TAggregateWindow{.Column = 0, .Width = 8}),
        &counters);
    // Windows 0, 10 and 20, one at a time, of 20 groups each: a table of 16 slots (one SSE2
    // group, as 8 would round up on x86) doubles once.
    std::array<int64_t, 60> starts;
    std::array<int64_t, 60> keys;
    for (size_t i = 0; i < starts.size(); ++i) {
        starts[i] = static_cast<int64_t>(i / 20 * 10);
        keys[i] = static_cast<int64_t>(i % 20);
    }
    uint64_t windowPeak = 0;
    for (size_t window = 0; window < 3; ++window) {
        std::array columns{
            TColumn{.Data = reinterpret_cast<char*>(starts.data() + window * 20)},
            TColumn{.Data = reinterpret_cast<char*>(keys.data() + window * 20)},
        };
        run.Add(TRowSet{.ColumnCount = 2, .RowCount = 20, .Columns = columns.data(), .RefCount = 1});
        run.PushWatermark(window * 10 + 10);
        run.Run();
        windowPeak = window == 0 ? counters.HashMemoryPeakBytes : windowPeak;
    }
    auto outputs = run.TakeOutputs();
    EXPECT_EQ(outputs.size(), 3u);
    for (auto& output : outputs) {
        Release(&output);
    }
    EXPECT_EQ(counters.Groups, 60u);
    EXPECT_EQ(counters.Rehashes, 3u);
    EXPECT_EQ(counters.HashCapacity, 3 * 32u);
    EXPECT_GT(windowPeak, 0u);
    EXPECT_EQ(counters.HashMemoryPeakBytes, windowPeak);
}

TEST(OperatorInstrumentation, ThreadCpuExcludesSleepingAndSurvivesWorkerMigration) {
    class TSleepTask final : public ITask {
    public:
        ETaskResult Execute() override {
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
            return ETaskResult::OK;
        }
    } task;
    TTaskNode node;
    node.Task = &task;
    node.Instrumentation = std::make_unique<TOperatorInstrumentation>();
    const auto start = std::chrono::steady_clock::now();
    for (size_t worker = 0; worker < 2; ++worker) {
        std::thread([&] {
            TExecutionState state(1);
            TExecutionContext context{.State = &state};
            EXPECT_EQ(ExecuteTask(node, context), ETaskResult::OK);
        }).join();
    }
    const auto wall = std::chrono::steady_clock::now() - start;
    EXPECT_GE(wall, std::chrono::milliseconds(100));
    EXPECT_GT(node.Instrumentation->ExecutionCpuNanoseconds, 0u);
    EXPECT_LT(node.Instrumentation->ExecutionCpuNanoseconds, 50'000'000u);
}

int main(int argc, char** argv) {
    testing::InitGoogleTest(&argc, argv);
    NQumir::NCodeGen::TLLVMInitializer llvmInit;
    return RUN_ALL_TESTS();
}
