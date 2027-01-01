#include <gtest/gtest.h>
#include "mock_source.h"

#include <qumir/codegen/llvm/llvm_initializer.h>
#include <qumir/parser/core/lexer.h>
#include <qumir/parser/core/parser.h>
#include <qumir/parser/core/printer.h>
#include <qumir/parser/type.h>

#include "plan_runner.h"
#include "sql_plan.h"
#include "stage_kernel_test_util.h"
#include "test_types.h"
#include "test_util.h"
#include <qdb/io/io.h>
#include <qdb/io/parquet/source.h>
#include <qdb/io/string_codes.h>
#include <qdb/kernel/compiler.h>
#include <qdb/modules/qumirdb.h>
#include <qdb/modules/qumirdb_runtime.h>
#include <qdb/plan/build.h>
#include <qdb/plan/ops/aggregate.h>
#include <qdb/plan/ops/operator.h>
#include <qdb/plan/ops/project.h>
#include <qdb/plan/ops/source.h>
#include <qdb/plan/passes/column_pruning.h>
#include <qdb/plan/passes/typing.h>
#include <qdb/plan/pipeline.h>
#include <qdb/lang/sexp/parser.h>
#include <qdb/plan/types/nullable.h>
#include <qdb/scheduler/connections/local.h>
#include <qdb/scheduler/tasks/runtime_adapter.h>
#include <qdb/lang/sql/parser.h>

#include <arrow/api.h>
#include <arrow/io/api.h>
#include <parquet/arrow/writer.h>

#include <algorithm>
#include <array>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <limits>
#include <memory>
#include <optional>
#include <map>
#include <numeric>
#include <sstream>
#include <stdexcept>
#include <string>
#include <tuple>
#include <unordered_set>
#include <vector>

using namespace NQdb;
using namespace NQdb::NScheduler;
using namespace NQdb::NSexp;
using namespace NQumir::NAst::NCore;
using namespace NQumir::NAst;

namespace {

NQumir::TIntrusivePtr<TAggregateOperator> FindAggregate(const TOperatorPtr& op) {
    if (auto aggregate = TMaybeOp<TAggregateOperator>(op)) {
        return aggregate.Cast();
    }
    for (const auto& child : op->Inputs()) {
        if (auto aggregate = FindAggregate(child)) {
            return aggregate;
        }
    }
    return nullptr;
}

std::string StringAt(const TColumn& column, int64_t row) {
    EXPECT_EQ(column.OffsetWidth, 8);
    const auto* offsets = static_cast<const int64_t*>(column.Offsets);
    return {column.Data + offsets[row], column.Data + offsets[row + 1]};
}

// Writes 0..rows-1 as the int64 column `v`, `rowGroupRows` per row group.
void WriteValueParquet(const std::string& path, int64_t rows, int64_t rowGroupRows) {
    auto check = [](const arrow::Status& status) {
        if (!status.ok()) {
            throw std::runtime_error(status.ToString());
        }
    };
    arrow::Int64Builder values;
    for (int64_t row = 0; row < rows; ++row) {
        check(values.Append(row));
    }
    auto schema = arrow::schema({arrow::field("v", arrow::int64(), false)});
    auto batch = arrow::RecordBatch::Make(schema, rows, {values.Finish().ValueOrDie()});
    auto table = arrow::Table::FromRecordBatches({batch}).ValueOrDie();
    auto output = arrow::io::FileOutputStream::Open(path).ValueOrDie();
    check(parquet::arrow::WriteTable(*table, arrow::default_memory_pool(), output, rowGroupRows));
    check(output->Close());
}

} // namespace

TEST(AggregateE2E, AutoCascadeFollowsTheParquetEstimate) {
    // Auto end to end: the estimate comes from the Parquet metadata, the lanes
    // from scan splitting.
    constexpr int64_t rows = 1024;
    TTempDir dir;
    const auto path = (dir.Path() / "values.parquet").string();
    WriteValueParquet(path, rows, /*rowGroupRows*/ 256);
    TParquetFile source(path);

    const std::vector<EAggregatePhase> cascade{EAggregatePhase::Partial, EAggregatePhase::Final};
    const std::vector<EAggregatePhase> gather{EAggregatePhase::Single};
    for (const uint64_t bound : {rows, rows + 1}) {
        SCOPED_TRACE(::testing::Message() << "partial_min_input_rows=" << bound);
        auto root = BuildSqlPlan("SELECT COUNT(*), SUM(v), MIN(v), MAX(v) FROM t", source);
        ApplyPlanPasses(TestTypes(), root, {.Annotation = TestAnnotation()});
        auto aggregate = FindAggregate(root);
        ASSERT_NE(aggregate, nullptr);
        ASSERT_TRUE(aggregate->Input()->Stats_);
        ASSERT_EQ(aggregate->Input()->Stats_->RowCount, rows);

        NScheduler::TSettings settings;
        settings.Scheduler.WorkerCount = 4;
        settings.ScanSplit.MaxScanTasks = 4;
        settings.Aggregate.PartialMinInputRows = bound;
        ASSERT_EQ(settings.Aggregate.CascadeGlobal, NScheduler::EGlobalCascadeMode::Auto);

        auto lowered = NScheduler::LowerPlanToGraph(root, SharedTestTypes(), settings, nullptr, TestAnnotation());
        EXPECT_EQ(std::ranges::count_if(lowered.Graph->Nodes(),
            [](const auto& node) { return !ScanLaneLabel(*node).empty(); }), 4);
        std::vector<EAggregatePhase> phases;
        for (const auto& stage : lowered.ExecStages) {
            if (stage.Kind == EExecPlanNodeKind::Aggregate) {
                phases.push_back(stage.AggregatePhase);
            }
        }
        EXPECT_EQ(phases, bound <= static_cast<uint64_t>(rows) ? cascade : gather);

        auto runtime = RunPlan(root, settings);
        TRowSet result{};
        ASSERT_TRUE(runtime->Next(result));
        ASSERT_EQ(result.RowCount, 1);
        ASSERT_EQ(result.ColumnCount, 4);
        EXPECT_EQ(reinterpret_cast<int64_t*>(result.Columns[0].Data)[0], rows);
        EXPECT_EQ(reinterpret_cast<int64_t*>(result.Columns[1].Data)[0], rows * (rows - 1) / 2);
        EXPECT_EQ(reinterpret_cast<int64_t*>(result.Columns[2].Data)[0], 0);
        EXPECT_EQ(reinterpret_cast<int64_t*>(result.Columns[3].Data)[0], rows - 1);
        Release(&result);
        EXPECT_FALSE(runtime->Next(result));
    }
}

namespace {

// A mock whose statistics let the planner consider a partial aggregate: a row
// count and no key NDV, so the partial phase judges its reduction itself.
struct TStatsMockSource : TMockSource {
    using TMockSource::TMockSource;
    const TStatsPtr Stats() const override {
        auto stats = std::make_shared<TStats>();
        stats->RowCount = 0;
        for (const auto& batch : Batches) {
            stats->RowCount += static_cast<uint64_t>(batch.RowCount);
        }
        return stats;
    }
};

struct TPartialGroup {
    int64_t Count = 0;
    int64_t CountV = 0;
    int64_t Sum = 0;
    int64_t Min = 0;
    int64_t Max = 0;
};

} // namespace

// The partial phase of a grouped cascade reduces in a bounded table and hands
// rows through once its reduction is low; every mode must merge to the same
// groups as a plain partial.
TEST(AggregateE2E, PartialAggregateModesAgree) {
    // A batch longer than the longest window (8192 rows): pass-through starts mid-batch.
    constexpr int64_t RowsPerSource = 40000;
    constexpr int64_t RowsPerBatch = 20000;
    struct TSourceData {
        std::vector<int64_t> Keys;
        // One string buffer and offset array per batch.
        std::vector<std::string> Strings;
        std::vector<std::vector<int64_t>> Offsets;
        std::vector<int32_t> Values;
        std::vector<uint8_t> Mask;
        std::vector<std::vector<TColumn>> Columns;
    };
    std::array<TSourceData, 2> data;
    std::map<std::pair<int64_t, std::string>, TPartialGroup> reference;
    auto build = [&](TSourceData& d, int64_t seed) {
        d.Strings.resize(RowsPerSource / RowsPerBatch);
        d.Offsets.assign(RowsPerSource / RowsPerBatch, {0});
        d.Mask.assign((RowsPerSource + 7) / 8, 0);
        for (int64_t i = 0; i < RowsPerSource; ++i) {
            const int64_t row = seed * RowsPerSource + i;
            const size_t batch = static_cast<size_t>(i / RowsPerBatch);
            d.Keys.push_back(row % 13);
            std::string s = "s" + std::to_string(row % 7);
            d.Strings[batch] += s;
            d.Offsets[batch].push_back(static_cast<int64_t>(d.Strings[batch].size()));
            const int32_t v = static_cast<int32_t>(row * 3 - 50);
            d.Values.push_back(v);
            const bool valid = row % 5 != 0;
            if (valid) {
                d.Mask[i / 8] |= static_cast<uint8_t>(1u << (i % 8));
            }
            auto& group = reference[{d.Keys.back(), s}];
            if (valid) {
                if (group.CountV == 0) {
                    group.Min = v;
                    group.Max = v;
                } else {
                    group.Min = std::min<int64_t>(group.Min, v);
                    group.Max = std::max<int64_t>(group.Max, v);
                }
                group.Sum += v;
                group.CountV += 1;
            }
            group.Count += 1;
        }
    };
    auto batches = [&](TSourceData& d) {
        std::vector<TRowSet> result;
        d.Columns.resize(RowsPerSource / RowsPerBatch);
        for (int64_t b = 0; b < RowsPerSource / RowsPerBatch; ++b) {
            const int64_t first = b * RowsPerBatch;
            d.Columns[b] = {
                TColumn{.Data = reinterpret_cast<char*>(d.Keys.data() + first)},
                TColumn{
                    .Data = d.Strings[b].data(), .Mask = nullptr,
                    .Offsets = d.Offsets[b].data(), .OffsetWidth = 8},
                TColumn{
                    .Data = reinterpret_cast<char*>(d.Values.data() + first),
                    .Mask = d.Mask.data(), .MaskBitOffset = static_cast<int32_t>(first)},
            };
            result.push_back(TRowSet{
                .ColumnCount = 3, .RowCount = RowsPerBatch,
                .Columns = d.Columns[b].data(), .RefCount = 1});
        }
        return result;
    };
    build(data[0], 0);
    build(data[1], 1);

    struct TMode {
        const char* Name;
        bool Partial;
        size_t SampleRows;
        size_t MinReductionFactor;
        size_t MaxGroups;
    };
    const TMode modes[] = {
        // The control: every row shuffled to the partition that owns its group.
        {"shuffle", false, 1 << 20, 8, 1 << 20},
        {"partial", true, 1 << 20, 8, 1 << 20},
        // Judged after one batch, no reduction is good enough: rows pass through.
        {"pass-through", true, 1, 1000, 1 << 20},
        // The table empties every few groups and never passes rows through.
        {"bounded", true, 1 << 20, 1, 3},
    };
    for (const auto& mode : modes) {
        SCOPED_TRACE(mode.Name);
        std::vector<TTypePtr> types = {
            TestTypes().MakeInteger(),
            TestTypes().Make<TStringType>(),
            MakeNullableType(TestTypes(), TestTypes().MakeInteger(TIntegerType::I32)),
        };
        TStatsMockSource left({"k", "s", "v"}, batches(data[0]), types);
        TStatsMockSource right({"k", "s", "v"}, batches(data[1]), types);
        auto root = BuildSqlPlan(
            "SELECT k, s, COUNT(*), COUNT(v), SUM(v), MIN(v), MAX(v) "
            "FROM (SELECT k, s, v FROM l UNION ALL SELECT k, s, v FROM r) u GROUP BY k, s",
            [&](NQumir::NAst::TTypeFactory&, std::string_view table)
                -> std::expected<TOperatorPtr, NQumir::TError> {
                ITable& source = table == "l" ? left : right;
                return NQumir::MakeIntrusive<TSourceOperator>(TestTypes(), Borrow(source), std::string(table));
            });
        ApplyPlanPasses(TestTypes(), root, {.Annotation = TestAnnotation()});
        NScheduler::TSettings settings;
        settings.Scheduler.WorkerCount = 2;
        settings.Aggregate.EnablePartial = mode.Partial;
        settings.Aggregate.PartialMinInputRows = 0;
        settings.Aggregate.PartialSampleRows = mode.SampleRows;
        settings.Aggregate.PartialMinReductionFactor = mode.MinReductionFactor;
        settings.Aggregate.PartialMaxGroups = mode.MaxGroups;
        auto aggregate = FindAggregate(root);
        ASSERT_TRUE(aggregate);
        ASSERT_EQ(NScheduler::ShouldUsePartialAggregate(*aggregate, settings), mode.Partial);

        auto runtime = RunPlan(root, settings);
        std::map<std::pair<int64_t, std::string>, TPartialGroup> actual;
        TRowSet result{};
        while (runtime->Next(result)) {
            ASSERT_EQ(result.ColumnCount, 7);
            for (int64_t row = 0; row < result.RowCount; ++row) {
                std::pair<int64_t, std::string> key{
                    reinterpret_cast<int64_t*>(result.Columns[0].Data)[row],
                    StringAt(result.Columns[1], row)};
                ASSERT_FALSE(actual.contains(key)) << key.first << " " << key.second;
                TPartialGroup group{
                    .Count = reinterpret_cast<int64_t*>(result.Columns[2].Data)[row],
                    .CountV = reinterpret_cast<int64_t*>(result.Columns[3].Data)[row],
                };
                EXPECT_EQ(IsValid(result.Columns[4], row), group.CountV != 0);
                EXPECT_EQ(IsValid(result.Columns[5], row), group.CountV != 0);
                EXPECT_EQ(IsValid(result.Columns[6], row), group.CountV != 0);
                if (group.CountV != 0) {
                    group.Sum = reinterpret_cast<int64_t*>(result.Columns[4].Data)[row];
                    group.Min = reinterpret_cast<int64_t*>(result.Columns[5].Data)[row];
                    group.Max = reinterpret_cast<int64_t*>(result.Columns[6].Data)[row];
                }
                actual[key] = group;
            }
            Release(&result);
        }
        ASSERT_EQ(actual.size(), reference.size());
        for (const auto& [key, expected] : reference) {
            SCOPED_TRACE(::testing::Message() << key.first << " " << key.second);
            auto it = actual.find(key);
            ASSERT_NE(it, actual.end());
            EXPECT_EQ(it->second.Count, expected.Count);
            EXPECT_EQ(it->second.CountV, expected.CountV);
            EXPECT_EQ(it->second.Sum, expected.Sum);
            EXPECT_EQ(it->second.Min, expected.Min);
            EXPECT_EQ(it->second.Max, expected.Max);
        }
    }
}

TEST(AggregateLogical, ReusesSumAndCountForAffineIntegerSums) {
    std::ostringstream sql;
    sql << "SELECT ";
    for (int64_t offset = 0; offset < 90; ++offset) {
        if (offset != 0) {
            sql << ", ";
        }
        sql << "SUM(\"ResolutionWidth\"";
        if (offset != 0) {
            sql << " + " << offset;
        }
        sql << ") AS s" << offset;
    }
    sql << " FROM hits";

    TMockSource source({"ResolutionWidth"});
    auto root = BuildSqlPlan(sql.str(), source);
    auto aggregate = FindAggregate(root);
    ASSERT_NE(aggregate, nullptr);
    ASSERT_EQ(aggregate->Aggs().size(), 2u);
    EXPECT_EQ(aggregate->Aggs()[0].Func, "sum");
    EXPECT_EQ(aggregate->Aggs()[1].Func, "count");
    ASSERT_TRUE(aggregate->Aggs()[0].Arg);
    EXPECT_EQ(PrintAst(aggregate->Aggs()[0].Arg), "|hits.ResolutionWidth|");
    // The column cannot be NULL, so its count is count(*).
    EXPECT_FALSE(aggregate->Aggs()[1].Arg);

    // The argument is the column itself, so no project materializes it.
    // Without the rewrite one would hold 90 independently computed arguments.
    EXPECT_FALSE(TMaybeOp<TProjectOperator>(aggregate->Input()));

    auto output = TMaybeOp<TProjectOperator>(root);
    ASSERT_TRUE(output);
    ASSERT_EQ(output.Cast()->Projections().size(), 90u);
    EXPECT_EQ(PrintAst(output.Cast()->Projections()[0].Expression), "sum_0");
    EXPECT_EQ(
        PrintAst(output.Cast()->Projections()[89].Expression),
        "(+ sum_0 (* 89 count_0))");
}

TEST(AggregateLogical, ReusesReducersAcrossAffineSumAverageAndCount) {
    TMockSource source({"x"});
    auto root = BuildSqlPlan(
        "SELECT SUM(x + 10), SUM(x + 11), SUM(x + 100), "
        "AVG(x + 123), AVG(x + 1234), COUNT(x + 17) FROM hits",
        source);
    auto aggregate = FindAggregate(root);
    ASSERT_NE(aggregate, nullptr);
    ASSERT_EQ(aggregate->Aggs().size(), 2u);
    EXPECT_EQ(aggregate->Aggs()[0].Func, "sum");
    EXPECT_EQ(aggregate->Aggs()[1].Func, "count");

    auto output = TMaybeOp<TProjectOperator>(root);
    ASSERT_TRUE(output);
    ASSERT_EQ(output.Cast()->Projections().size(), 6u);
    EXPECT_EQ(
        PrintAst(output.Cast()->Projections()[0].Expression),
        "(+ sum_0 (* 10 count_0))");
    EXPECT_EQ(
        PrintAst(output.Cast()->Projections()[3].Expression),
        "(/ (+ sum_0 (* 123 count_0)) (cast count_0 f64))");
    EXPECT_EQ(
        PrintAst(output.Cast()->Projections()[5].Expression),
        "count_0");
}

TEST(AggregateE2E, CountDistinctString) {
    std::array<int64_t, 5> groups = {0, 0, 0, 0, 0};
    std::string data = "alphabetaalpha";
    std::array<int32_t, 6> offsets = {0, 5, 9, 14, 14, 14};
    std::vector<TColumn> columns = {
        TColumn{.Data = reinterpret_cast<char*>(groups.data())},
        TColumn{.Data = data.data(), .Offsets = offsets.data(), .OffsetWidth = 4},
    };
    std::vector<TRowSet> batches = {TRowSet{
        .ColumnCount = 2, .RowCount = 5, .Columns = columns.data(),
        .RefCount = 1}};
    TMockSource source(
        {"g", "v"}, std::move(batches),
        {TestTypes().MakeInteger(), TestTypes().Make<TStringType>()});
    auto runtime = RunPlan(ParsePlan(
        "(rel aggregate "
        "  (rel aggregate (rel source \"data.parquet\") (keys g v)) "
        "  (keys g) (agg c count v))",
        source));

    TRowSet result{};
    ASSERT_TRUE(runtime->Next(result));
    ASSERT_EQ(result.RowCount, 1);
    EXPECT_EQ(reinterpret_cast<int64_t*>(result.Columns[1].Data)[0], 3);
    Release(&result);
}

TEST(AggregateE2E, PlannerUsesPhysicalPrunedSchemaForKeyDescriptor) {
    class TPruningSource final : public ISource, public ITable {
    public:
        TPruningSource() {
            OriginalColumns_ = {
                {"unused", TestTypes().Make<TStringType>()},
                {"key_i32", TestTypes().MakeInteger(TIntegerType::I32)},
                {"value", TestTypes().MakeInteger(TIntegerType::I64)},
                {"key_f64", TestTypes().MakeFloat()},
            };
            PhysicalColumns_ = {
                {"value", TestTypes().MakeInteger(TIntegerType::I64)},
                {"key_f64", TestTypes().MakeFloat()},
                {"key_i32", TestTypes().MakeInteger(TIntegerType::I32)},
            };
            CurrentSchema_ = TSchema{OriginalColumns_};
            PhysicalSchema_ = TSchema{PhysicalColumns_};
        }

        TSchema Schema(NQumir::NAst::TTypeFactory&) const override {
            return CurrentSchema_;
        }

        const TStatsPtr Stats() const override {
            return nullptr;
        }

        const std::string& Path() const override {
            return Path_;
        }

        std::unique_ptr<IRowLookupSource> MakeLookupSource() const override {
            return nullptr;
        }

        // A pruned scan reads the physical column order.
        std::unique_ptr<ISource> MakeSource(
            std::optional<std::vector<int>>,
            std::optional<std::unordered_set<std::string>> names,
            std::vector<TDictionaryColumn>,
            std::shared_ptr<TStringCodes>) const override
        {
            if (names) {
                RestrictedColumns_ = *names;
            }
            return std::make_unique<TReader>(const_cast<TPruningSource&>(*this));
        }

        std::vector<NScheduler::TScanRowGroup> PruneRowGroups(
            NQumir::NAst::TTypeFactory&,
            const NQumir::NAst::TExprPtr&,
            std::string_view,
            const NQdb::NKernel::TAnnotationContext&,
            std::ostream*,
            const std::unordered_set<std::string>*) const override
        {
            return {{.RowGroup = 0, .RowCount = static_cast<int64_t>(Values_.size())}};
        }

        bool Next(TRowSet& rowSet) override {
            if (Done_) {
                return false;
            }
            Columns_[0].Data = reinterpret_cast<char*>(Values_.data());
            Columns_[1].Data = reinterpret_cast<char*>(F64Keys_.data());
            Columns_[2].Data = reinterpret_cast<char*>(I32Keys_.data());
            rowSet = TRowSet{
                .ColumnCount = static_cast<int64_t>(Columns_.size()),
                .RowCount = static_cast<int64_t>(Values_.size()),
                .Columns = Columns_.data(),
                .Selection = nullptr,
                .Destroy = nullptr,
                .Private = nullptr,
                .RefCount = 1,
            };
            Done_ = true;
            return true;
        }

        bool NextFiltered(TRowSet& rowSet, IScanFilter& filter) override {
            return NextFilteredBatch(*this, rowSet, filter);
        }

        const std::unordered_set<std::string>& RestrictedColumns() const {
            return RestrictedColumns_;
        }

    private:
        struct TReader final : ISource {
            explicit TReader(TPruningSource& table)
                : Table(table)
            {}

            TSchema Schema(NQumir::NAst::TTypeFactory&) const override {
                return Table.PhysicalSchema_;
            }

            const TStatsPtr Stats() const override {
                return nullptr;
            }

            bool Next(TRowSet& rowSet) override {
                return Table.Next(rowSet);
            }

            bool NextFiltered(TRowSet& rowSet, IScanFilter& filter) override {
                return Table.NextFiltered(rowSet, filter);
            }

            TPruningSource& Table;
        };

        std::vector<TColumnSchema> OriginalColumns_;
        std::vector<TColumnSchema> PhysicalColumns_;
        TSchema CurrentSchema_{};
        TSchema PhysicalSchema_{};
        mutable std::unordered_set<std::string> RestrictedColumns_;
        std::string Path_ = NextMockTablePath();
        std::vector<int64_t> Values_ = {5, 7, 11, 13, -2, 17};
        std::vector<double> F64Keys_ = {1.25, 2.5, 1.25, 3.75, 2.5, 4.125};
        std::vector<int32_t> I32Keys_ = {10, 20, 10, 30, 20, 40};
        std::array<TColumn, 3> Columns_{};
        bool Done_ = false;
    } source;

    auto root = ParsePlan(
        "(rel aggregate (rel source \"data.parquet\") "
        "(keys key_i32 key_f64) (agg s sum value))",
        source);
    auto runtime = RunPlan(root);

    EXPECT_EQ(source.RestrictedColumns(),
        (std::unordered_set<std::string>{"key_i32", "key_f64", "value"}));
    auto outputType = TMaybeType<TStructType>(runtime->OutputType());
    ASSERT_TRUE(outputType);
    ASSERT_EQ(outputType.Cast()->Fields.size(), 3u);
    EXPECT_TRUE(TMaybeType<TIntegerType>(outputType.Cast()->Fields[0].second));
    EXPECT_TRUE(TMaybeType<TFloatType>(outputType.Cast()->Fields[1].second));

    std::map<std::pair<int32_t, double>, int64_t> expected = {
        {{10, 1.25}, 16}, {{20, 2.5}, 5},
        {{30, 3.75}, 13}, {{40, 4.125}, 17},
    };
    TRowSet result{};
    ASSERT_TRUE(runtime->Next(result));
    ASSERT_EQ(result.ColumnCount, 3);
    ASSERT_EQ(result.RowCount, static_cast<int64_t>(expected.size()));
    auto* outI32 = reinterpret_cast<int32_t*>(result.Columns[0].Data);
    auto* outF64 = reinterpret_cast<double*>(result.Columns[1].Data);
    auto* outSums = reinterpret_cast<int64_t*>(result.Columns[2].Data);
    for (int64_t i = 0; i < result.RowCount; ++i) {
        auto it = expected.find({outI32[i], outF64[i]});
        ASSERT_NE(it, expected.end());
        EXPECT_EQ(outSums[i], it->second);
    }
    Release(&result);
}

TEST(AggregateE2E, CompilesNullableReducerArgumentWithUnwrappedAstType) {
    const auto& inputType = *TestTypes().MakeStruct({
        {"k", TestTypes().MakeInteger()},
        {"v", MakeNullableType(TestTypes(), TestTypes().MakeInteger())},
    });
    NQumir::TLocation loc{};
    std::vector<NQdb::TAggregateSpec> aggs = {{
        .Name = "s",
        .Func = "sum",
        .Arg = NQumir::MakeIntrusive<TIdentExpr>(loc, "v"),
    }};
    auto spec = NQdb::NKernel::BuildAggregateKernelSpec(TestTypes(), TestAnnotation(), inputType, {"k"}, aggs);
    EXPECT_NO_THROW(
        NTest::CompileAggregateKernel(NQdb::TKernelCompiler({.Types = SharedTestTypes(), .Annotation = TestAnnotation()}), spec));
}

// CompileAggregateHash uses the same rh_hash generator as the aggregate's table.
TEST(AggregateE2E, CompileAggregateHashMatchesEqualCompositeKeys) {
    const auto& inputType = *TestTypes().MakeStruct({
        {"k1", TestTypes().MakeInteger()},
        {"k2", TestTypes().MakeInteger()},
    });
    auto hash = NQdb::TKernelCompiler({.Types = SharedTestTypes(), .Annotation = TestAnnotation()}).CompileAggregateHash(inputType, {"k1", "k2"});

    std::vector<int64_t> k1 = {1, 2, 1, 1};
    std::vector<int64_t> k2 = {10, 10, 10, 99};
    std::vector<TColumn> cols = {
        TColumn{.Data = reinterpret_cast<char*>(k1.data())},
        TColumn{.Data = reinterpret_cast<char*>(k2.data())},
    };
    TRowSet batch{
        .ColumnCount = 2,
        .RowCount = static_cast<int64_t>(k1.size()),
        .Columns = cols.data(),
        .RefCount = 1,
    };

    std::vector<uint64_t> hashes(k1.size(), 0);
    ASSERT_TRUE(hash(&batch, hashes.data()));

    EXPECT_EQ(hashes[0], hashes[2]) << "identical (k1, k2) must hash equal";
    EXPECT_NE(hashes[0], hashes[1]) << "different k1 must (almost certainly) hash differently";
    EXPECT_NE(hashes[0], hashes[3]) << "different k2 must (almost certainly) hash differently";
}

TEST(AggregateE2E, CompileAggregateHashDistinguishesNullFromValue) {
    const auto& inputType = *TestTypes().MakeStruct({
        {"k", TestTypes().MakeInteger()},
        {"v", MakeNullableType(TestTypes(), TestTypes().MakeInteger())},
    });
    auto hash = NQdb::TKernelCompiler({.Types = SharedTestTypes(), .Annotation = TestAnnotation()}).CompileAggregateHash(inputType, {"k", "v"});

    std::vector<int64_t> k = {1, 1};
    std::vector<int64_t> v = {5, 5};
    // Row 0 valid, row 1 null (same underlying bit pattern in `v`).
    uint8_t mask = 0b01;
    std::vector<TColumn> cols = {
        TColumn{.Data = reinterpret_cast<char*>(k.data())},
        TColumn{.Data = reinterpret_cast<char*>(v.data()), .Mask = &mask},
    };
    TRowSet batch{
        .ColumnCount = 2,
        .RowCount = static_cast<int64_t>(k.size()),
        .Columns = cols.data(),
        .RefCount = 1,
    };

    std::vector<uint64_t> hashes(k.size(), 0);
    ASSERT_TRUE(hash(&batch, hashes.data()));

    EXPECT_NE(hashes[0], hashes[1]) << "null vs. same-bits-but-valid must hash differently";
}

TEST(AggregateE2E, RejectsUnsupportedStringReducer) {
    const auto& inputType = *TestTypes().MakeStruct({
        {"k", TestTypes().MakeInteger()},
        {"v", TestTypes().Make<TStringType>()},
    });
    NQumir::TLocation loc{};
    std::vector<NQdb::TAggregateSpec> aggs = {{
        .Name = "s",
        .Func = "sum",
        .Arg = NQumir::MakeIntrusive<TIdentExpr>(loc, "v"),
    }};
    auto spec = NQdb::NKernel::BuildAggregateKernelSpec(TestTypes(), TestAnnotation(), inputType, {"k"}, aggs);
    EXPECT_THROW(NTest::CompileAggregateKernel(NQdb::TKernelCompiler({.Types = SharedTestTypes(), .Annotation = TestAnnotation()}), spec), NQumir::TError);
}

namespace {

// A dictionary over its own buffers; with hashes and with the codes of `codes`, those a
// scan keeps for its consumers.
struct TTestDictionary {
    std::vector<int64_t> Offsets{0};
    std::string Data;
    std::vector<uint64_t> Hashes;
    std::vector<int32_t> Codes;
    TStringDictionary Dictionary{};

    TTestDictionary(const std::vector<std::string>& entries, bool hashes, TStringCodes* codes = nullptr) {
        for (const auto& entry : entries) {
            Data += entry;
            Offsets.push_back(static_cast<int64_t>(Data.size()));
            Hashes.push_back(static_cast<uint64_t>(qdb_string_hash_bytes(
                reinterpret_cast<const uint8_t*>(entry.data()), static_cast<int64_t>(entry.size()))));
        }
        if (codes) {
            Codes = codes->Intern(Offsets.data(), reinterpret_cast<const uint8_t*>(Data.data()), Hashes.data(),
                static_cast<int64_t>(entries.size()));
        }
        Dictionary = {
            .Size = static_cast<int64_t>(entries.size()),
            .Offsets = Offsets.data(),
            .Data = reinterpret_cast<const uint8_t*>(Data.data()),
            .Hashes = hashes ? Hashes.data() : nullptr,
            .Codes = codes ? Codes.data() : nullptr,
        };
    }
};

} // namespace

// A code key hashes as its string does, from the scan's hashes or from its entry.
TEST(AggregateE2E, DictionaryKeysHashAsTheirStrings) {
    const std::vector<std::string> entries = {"", "alpha", "beta", "мир"};
    const TTestDictionary hashed(entries, true);
    const TTestDictionary plain(entries, false);
    std::array<int32_t, 4> codes = {0, 1, 2, 3};
    std::string data;
    std::vector<int64_t> offsets{0};
    for (const auto& entry : entries) {
        data += entry;
        offsets.push_back(static_cast<int64_t>(data.size()));
    }
    auto& types = TestTypes();
    auto hashOf = [&](const TTypePtr& keyType, TColumn column) {
        auto hash = TKernelCompiler({.Types = SharedTestTypes(), .Annotation = TestAnnotation()})
            .CompileAggregateHash(*types.MakeStruct({{"k", keyType}}), {"k"});
        TRowSet batch{.ColumnCount = 1, .RowCount = 4, .Columns = &column, .RefCount = 1};
        std::vector<uint64_t> hashes(4);
        EXPECT_TRUE(hash(&batch, hashes.data()));
        return hashes;
    };
    const auto expected = hashOf(types.Make<TStringType>(),
        TColumn{.Data = data.data(), .Offsets = offsets.data(), .OffsetWidth = 8});
    for (const auto* dictionary : {&hashed.Dictionary, &plain.Dictionary}) {
        EXPECT_EQ(hashOf(NQumir::NRegistry::QumirDbNamedType(types, "DictString"),
            TColumn{.Data = reinterpret_cast<char*>(codes.data()), .Dictionary = dictionary}), expected);
    }
}

// Codes of several dictionaries, interned or not, with and without hashes and with
// repeated entries, meet in the groups of their strings while the table grows; MIN and MAX
// read a code argument as its string.
TEST(AggregateE2E, DictionaryKeysGroupByTheirStrings) {
    auto& types = TestTypes();
    const auto& input = *types.MakeStruct({
        {"k", MakeNullableType(types, NQumir::NRegistry::QumirDbNamedType(types, "DictString"))},
        {"m", NQumir::NRegistry::QumirDbNamedType(types, "DictString")},
        {"v", types.MakeInteger()},
    });
    auto ident = [](const char* name) {
        return NQumir::MakeIntrusive<TIdentExpr>(NQumir::TLocation{}, name);
    };
    const std::vector<TAggregateSpec> aggs = {
        {.Name = "s", .Func = "sum", .Arg = ident("v")},
        {.Name = "lo", .Func = "min", .Arg = ident("m")},
        {.Name = "hi", .Func = "max", .Arg = ident("m")},
    };
    const auto kernels = NTest::CompileAggregateKernel(
        TKernelCompiler({.Types = SharedTestTypes(), .Annotation = TestAnnotation()}),
        NKernel::BuildAggregateKernelSpec(types, TestAnnotation(), input, {"k"}, aggs));
    NTest::TStageKernelRun stage(
        kernels.Slot, NTest::AggregateWords(kernels, {.InitialCapacity = 8}));

    struct TGroup {
        int64_t Sum = 0;
        std::optional<std::string> Min;
        std::string Max;
    };
    std::map<std::optional<std::string>, TGroup> expected;
    std::vector<std::string> letters;
    for (char c = 'a'; c <= 'z'; ++c) {
        letters.emplace_back(1, c);
    }
    const TTestDictionary mValues(letters, false);
    TStringCodes codes;
    for (int batch = 0; batch < 6; ++batch) {
        // Code 0, which a NULL row reads, is an entry like any other; an odd batch
        // repeats an entry.
        std::vector<std::string> entries = {"first_entry_" + std::to_string(batch), ""};
        for (int key = 0; key < 120; ++key) {
            entries.push_back("key_" + std::to_string((key * 37 + batch * 11) % 120));
        }
        if (batch % 2) {
            entries.push_back(entries[5]);
        }
        const TTestDictionary keys(entries, batch % 3 != 0, batch % 2 == 0 ? &codes : nullptr);
        std::vector<int32_t> keyCodes, mCodes;
        std::vector<int64_t> values;
        std::vector<uint8_t> mask(64, 0);
        for (int row = 0; row < 200; ++row) {
            const int32_t code = static_cast<int32_t>((row * 7 + batch) % static_cast<int>(entries.size()));
            const bool valid = row % 13 != 0;
            keyCodes.push_back(valid ? code : 0);
            mCodes.push_back((row + batch * 3) % 26);
            values.push_back(row + batch * 1000);
            if (valid) {
                mask[row / 8] |= static_cast<uint8_t>(1u << (row % 8));
            }
            auto& group = expected[valid ? std::optional(entries[code]) : std::nullopt];
            const auto& m = letters[mCodes.back()];
            group.Min = std::min(group.Min.value_or(m), m);
            group.Max = std::max(group.Max, m);
            group.Sum += values.back();
        }
        std::array<TColumn, 3> columns = {
            TColumn{.Data = reinterpret_cast<char*>(keyCodes.data()), .Mask = mask.data(),
                .Dictionary = &keys.Dictionary},
            TColumn{.Data = reinterpret_cast<char*>(mCodes.data()), .Dictionary = &mValues.Dictionary},
            TColumn{.Data = reinterpret_cast<char*>(values.data())},
        };
        TRowSet rows{.ColumnCount = 3, .RowCount = 200, .Columns = columns.data(), .RefCount = 1};
        stage.Add(rows);
    }

    auto results = stage.Finish();
    ASSERT_EQ(results.size(), 1u);
    TRowSet result = results[0];
    ASSERT_EQ(result.RowCount, static_cast<int64_t>(expected.size()));
    auto stringAt = [&](int column, int64_t row) {
        const auto* offsets = static_cast<const int64_t*>(result.Columns[column].Offsets);
        return std::string(result.Columns[column].Data + offsets[row],
            result.Columns[column].Data + offsets[row + 1]);
    };
    const auto* sums = reinterpret_cast<const int64_t*>(result.Columns[1].Data);
    for (int64_t row = 0; row < result.RowCount; ++row) {
        const auto key = IsValid(result.Columns[0], row) ? std::optional(stringAt(0, row)) : std::nullopt;
        ASSERT_TRUE(expected.contains(key)) << key.value_or("NULL");
        const auto& group = expected.at(key);
        EXPECT_EQ(sums[row], group.Sum) << key.value_or("NULL");
        EXPECT_EQ(stringAt(2, row), group.Min.value_or("")) << key.value_or("NULL");
        EXPECT_EQ(stringAt(3, row), group.Max) << key.value_or("NULL");
    }
    Release(&result);
}

TEST(AggregateE2E, StringKeyStatesPreserveOwnershipAcrossRepeatedGrowth) {
    const auto& input = *TestTypes().MakeStruct({
        {"k", TestTypes().Make<TStringType>()}, {"v", TestTypes().MakeInteger()}});
    std::vector<TAggregateSpec> aggs = {{
        .Name = "s", .Func = "sum",
        .Arg = NQumir::MakeIntrusive<TIdentExpr>(NQumir::TLocation{}, "v"),
    }};
    TKernelCompiler compiler({.Types = SharedTestTypes(), .Annotation = TestAnnotation()});
    const auto kernels = NTest::CompileAggregateKernel(compiler,
        NKernel::BuildAggregateKernelSpec(TestTypes(), TestAnnotation(), input, {"k"}, aggs));
    NTest::TStageKernelRun stage(
        kernels.Slot, NTest::AggregateWords(kernels, {.InitialCapacity = 8}));
    std::map<int64_t, int64_t> expected;
    std::vector<int64_t> insertionOrder;
    // Interleave inserts with updates across enough batches to grow repeatedly.
    // Each batch owns its input strings only until Add returns.
    for (int64_t batch = 0; batch < 12; ++batch) {
        std::vector<int64_t> values, offsets{0};
        std::string data;
        for (int64_t row = 0; row < 197; ++row) {
            const int64_t key = ((batch * 197 + row) * 479) % 773;
            const int64_t value = row - 100 + batch;
            if (!expected.contains(key)) {
                insertionOrder.push_back(key);
            }
            expected[key] += value;
            values.push_back(value);
            data += "owned_string_key_" + std::to_string(key);
            offsets.push_back(static_cast<int64_t>(data.size()));
        }
        std::array<TColumn, 2> columns = {
            TColumn{.Data = data.data(), .Offsets = offsets.data(), .OffsetWidth = 8},
            TColumn{.Data = reinterpret_cast<char*>(values.data())},
        };
        TRowSet rows{.ColumnCount = 2, .RowCount = 197,
            .Columns = columns.data(), .RefCount = 1};
        stage.Add(rows);
    }
    auto results = stage.Finish();
    ASSERT_EQ(results.size(), 1u);
    TRowSet result = results[0];
    ASSERT_EQ(result.RowCount, static_cast<int64_t>(expected.size()));
    auto* sums = reinterpret_cast<const int64_t*>(result.Columns[1].Data);
    for (int64_t row = 0; row < result.RowCount; ++row) {
        const int64_t key = insertionOrder[row];
        EXPECT_EQ(StringAt(result.Columns[0], row), "owned_string_key_" + std::to_string(key));
        EXPECT_EQ(sums[row], expected.at(key)) << "key " << key;
    }
    Release(&result);
}

TEST(AggregateE2E, MixedStringAndNumericReducersSurviveRepeatedGrowth) {
    const auto& input = *TestTypes().MakeStruct({
        {"k", TestTypes().MakeInteger()},
        {"v", TestTypes().MakeInteger()},
        {"s", TestTypes().Make<TStringType>()},
    });
    std::vector<TAggregateSpec> aggs = {
        {.Name = "sum", .Func = "sum", .Arg = NQumir::MakeIntrusive<TIdentExpr>(NQumir::TLocation{}, "v")},
        {.Name = "min", .Func = "min", .Arg = NQumir::MakeIntrusive<TIdentExpr>(NQumir::TLocation{}, "s")},
        {.Name = "max", .Func = "max", .Arg = NQumir::MakeIntrusive<TIdentExpr>(NQumir::TLocation{}, "s")},
    };
    TKernelCompiler compiler({.Types = SharedTestTypes(), .Annotation = TestAnnotation()});
    const auto kernels = NTest::CompileAggregateKernel(compiler,
        NKernel::BuildAggregateKernelSpec(TestTypes(), TestAnnotation(), input, {"k"}, aggs));
    NTest::TStageKernelRun stage(
        kernels.Slot, NTest::AggregateWords(kernels, {.InitialCapacity = 8}));
    struct TReference {
        int64_t Sum = 0;
        std::string Min;
        std::string Max;
    };
    std::map<int64_t, TReference> expected;
    std::vector<int64_t> insertionOrder;
    constexpr int64_t rowsPerBatch = 197;
    for (int64_t batch = 0; batch < 8; ++batch) {
        std::vector<int64_t> keys, values, offsets{0};
        std::string data;
        for (int64_t row = 0; row < rowsPerBatch; ++row) {
            const auto key = ((batch * rowsPerBatch + row) * 191) % 353;
            const auto value = row - 100 + batch;
            const std::string text = std::to_string((row + batch) % 23) +
                "_owned_reducer_string_" + std::to_string(key);
            if (!expected.contains(key)) {
                insertionOrder.push_back(key);
                expected[key].Min = text;
                expected[key].Max = text;
            }
            auto& state = expected[key];
            state.Sum += value;
            state.Min = std::min(state.Min, text);
            state.Max = std::max(state.Max, text);
            keys.push_back(key);
            values.push_back(value);
            data += text;
            offsets.push_back(static_cast<int64_t>(data.size()));
        }
        std::array<TColumn, 3> columns = {
            TColumn{.Data = reinterpret_cast<char*>(keys.data())},
            TColumn{.Data = reinterpret_cast<char*>(values.data())},
            TColumn{.Data = data.data(), .Offsets = offsets.data(), .OffsetWidth = 8},
        };
        TRowSet rows{
            .ColumnCount = 3,
            .RowCount = rowsPerBatch,
            .Columns = columns.data(),
            .RefCount = 1,
        };
        stage.Add(rows);
    }
    auto results = stage.Finish();
    ASSERT_EQ(results.size(), 1u);
    TRowSet result = results[0];
    ASSERT_EQ(result.ColumnCount, 4);
    ASSERT_EQ(result.RowCount, static_cast<int64_t>(expected.size()));
    for (int64_t row = 0; row < result.RowCount; ++row) {
        const auto key = reinterpret_cast<const int64_t*>(result.Columns[0].Data)[row];
        ASSERT_EQ(key, insertionOrder[row]);
        const auto& state = expected.at(key);
        EXPECT_EQ(reinterpret_cast<const int64_t*>(result.Columns[1].Data)[row], state.Sum);
        EXPECT_EQ(StringAt(result.Columns[2], row), state.Min);
        EXPECT_EQ(StringAt(result.Columns[3], row), state.Max);
    }
    Release(&result);
}

namespace {

// The aggregate on the kernel ABI (#298): its real kernel, built for each
// backend, driven by TKernelTask through the status loop.
class AggregateKernelTask : public testing::TestWithParam<EKernelBackend> {
protected:
    // sum(v) grouped by k, over (k i64, v i64), with the row layout's kernels.
    NTest::TAggregateKernel Compile() const {
        const auto& inputType = *TestTypes().MakeStruct({
            {"k", TestTypes().MakeInteger()},
            {"v", TestTypes().MakeInteger()},
        });
        std::vector<TAggregateSpec> aggs = {{
            .Name = "s",
            .Func = "sum",
            .Arg = NQumir::MakeIntrusive<TIdentExpr>(NQumir::TLocation{}, "v"),
        }};
        auto spec = NKernel::BuildAggregateKernelSpec(TestTypes(), TestAnnotation(), inputType, {"k"}, aggs);
        spec.AggregateRowLayout = true;
        TKernelCompiler compiler({
            .Types = SharedTestTypes(), .Annotation = TestAnnotation(), .Backend = GetParam()});
        return NTest::CompileAggregateKernel(compiler, spec);
    }

    // Runs the batches of (keys, values) through a task with the words of
    // `table`; returns sum by key.
    std::map<int64_t, int64_t> Run(
        const NTest::TAggregateKernel& kernels,
        std::vector<std::pair<std::vector<int64_t>, std::vector<int64_t>>> batches,
        const TAggregateTablePlan& table) const
    {
        // The heap of the query, which reclaims the kernel's state.
        TKernelHeap heap;
        TKernelHeapScope scope(heap);
        int released = 0;
        std::vector<std::array<TColumn, 2>> columns(batches.size());
        TOneToOneConnection input(batches.size() + 1);
        TOneToOneConnection output(2);
        TKernelTask task(
            std::make_shared<TKernelCode>(TKernelCode{
                .Slot = kernels.Slot,
                .Words = NTest::AggregateWords(kernels, table)}),
            {TInputPort{.Connection = &input}}, TOutputPort{.Connection = &output});
        for (size_t i = 0; i < batches.size(); ++i) {
            columns[i] = {
                TColumn{.Data = reinterpret_cast<char*>(batches[i].first.data())},
                TColumn{.Data = reinterpret_cast<char*>(batches[i].second.data())},
            };
            EXPECT_TRUE(input.Push(0, TRowSet{
                .ColumnCount = 2,
                .RowCount = static_cast<int64_t>(batches[i].first.size()),
                .Columns = columns[i].data(),
                .Destroy = CountRelease,
                .Private = &released,
                .RefCount = 1,
            }));
        }
        input.Finish(0);
        // One call folds the batches and the end of the input emits the groups.
        EXPECT_EQ(task.Execute(), ETaskResult::FINISHED);
        // While the task lives: its end releases whatever the kernel kept.
        EXPECT_EQ(released, static_cast<int>(batches.size()));
        // The table left with the groups; only the stage's state stays.
        EXPECT_LT(heap.Bytes(), 1024u);
        std::map<int64_t, int64_t> groups;
        TRowSet result{};
        if (output.Fetch(0, result) == EFetchResult::OK) {
            const auto* keys = reinterpret_cast<const int64_t*>(result.Columns[0].Data);
            const auto* sums = reinterpret_cast<const int64_t*>(result.Columns[1].Data);
            for (int64_t row = 0; row < result.RowCount; ++row) {
                groups.emplace(keys[row], sums[row]);
            }
            Release(&result);
            EXPECT_EQ(output.Fetch(0, result), EFetchResult::FINISHED);
        }
        return groups;
    }
};

// Every table the words can plan gives the same groups: swiss, rows, and a
// swiss table that moves to rows inside the first batch.
TEST_P(AggregateKernelTask, FoldsEveryBatchAndEmitsTheGroupsAtTheEnd) {
    const auto kernels = Compile();
    std::vector<int64_t> keys;
    std::vector<int64_t> values;
    std::map<int64_t, int64_t> expected;
    for (int64_t row = 0; row < 100; ++row) {
        keys.push_back(row % 40);
        values.push_back(row);
        expected[row % 40] += row;
    }
    for (const auto& table : {
             TAggregateTablePlan{},
             TAggregateTablePlan{.Layout = EAggregateTableLayout::Row, .InitialGroups = 4},
             TAggregateTablePlan{.RowSwitchGroups = 4, .RowExpectedGroups = 64}})
    {
        EXPECT_EQ(Run(kernels, {{keys, values}, {{1, 41}, {2, 3}}}, table),
            [&] {
                auto groups = expected;
                groups[1] += 2;
                groups[41] += 3;
                return groups;
            }());
    }
}

// Without input the table has no groups, and the end emits no rows.
TEST_P(AggregateKernelTask, EmitsNoGroupsForAnEmptyInput) {
    EXPECT_TRUE(Run(Compile(), {}, {}).empty());
}

// A global aggregate, which has no keys, emits its row at the end of an empty
// input too: count 0 and a NULL sum.
TEST_P(AggregateKernelTask, EmitsTheGlobalRowForAnEmptyInput) {
    const auto& inputType = *TestTypes().MakeStruct({{"v", TestTypes().MakeInteger()}});
    std::vector<TAggregateSpec> aggs = {
        {.Name = "n", .Func = "count"},
        {.Name = "s", .Func = "sum", .Arg = NQumir::MakeIntrusive<TIdentExpr>(NQumir::TLocation{}, "v")},
    };
    const auto spec = NKernel::BuildAggregateKernelSpec(
        TestTypes(), TestAnnotation(), inputType, {}, aggs, /*emptyInputGroups=*/{0});
    const auto kernels = NTest::CompileAggregateKernel(TKernelCompiler({
        .Types = SharedTestTypes(), .Annotation = TestAnnotation(), .Backend = GetParam()}), spec);
    TKernelHeap heap;
    TKernelHeapScope scope(heap);
    TOneToOneConnection input(1);
    TOneToOneConnection output(1);
    TKernelTask task(
        std::make_shared<TKernelCode>(TKernelCode{
            .Slot = kernels.Slot, .Words = NTest::AggregateWords(kernels)}),
        {TInputPort{.Connection = &input}}, TOutputPort{.Connection = &output});
    input.Finish(0);
    EXPECT_EQ(task.Execute(), ETaskResult::FINISHED);
    TRowSet row{};
    ASSERT_EQ(output.Fetch(0, row), EFetchResult::OK);
    ASSERT_EQ(row.RowCount, 1);
    ASSERT_EQ(row.ColumnCount, 2);
    EXPECT_EQ(reinterpret_cast<const int64_t*>(row.Columns[0].Data)[0], 0);
    EXPECT_FALSE(IsValid(row.Columns[1], 0));
    Release(&row);
}

// The call without input asks for the next output: the groups go out with the
// end of the input, so before it the aggregate asks for input 0.
TEST_P(AggregateKernelTask, AnswersTheCallWithoutInputWithNeedInput) {
    const auto kernels = Compile();
    TKernelHeap heap;
    TKernelHeapScope scope(heap);
    TStringArena strings;
    const auto words = NTest::AggregateWords(kernels);
    const TKernelParams params{.Strings = &strings, .Words = words.data()};
    auto* state = kernels.Slot->Call<TKernelCreateFn>(0, &params);
    TRowSet output = {};

    EXPECT_EQ(kernels.Slot->Call<TKernelExecuteFn>(
        1, state, KernelNoInput, static_cast<TRowSet*>(nullptr), &output), KernelNeedInput);
    EXPECT_EQ(output.RowCount, 0);
    EXPECT_EQ(output.Private, nullptr);
}

// A plain aggregate ends only with its input: a watermark that reaches it is a plan bug, and
// its flush fails the query.
TEST_P(AggregateKernelTask, FailsOnAWatermark) {
    const auto kernels = Compile();
    NTest::TStageKernelRun run(kernels.Slot, NTest::AggregateWords(kernels));
    run.PushWatermark(10);
    try {
        run.Run();
        FAIL() << "the aggregate took a watermark";
    } catch (const std::exception& e) {
        EXPECT_NE(std::string(e.what()).find("aggregate: a watermark reached a stage that takes none"),
            std::string::npos) << e.what();
    }
}

// The partial stage hands rows through once its sample shows too little
// reduction, and empties a table that reaches its group bound.
TEST_P(AggregateKernelTask, PartialAggregateJudgesItsReduction) {
    const auto& input = *TestTypes().MakeStruct({
        {"k", TestTypes().MakeInteger()},
        {"v", TestTypes().MakeInteger()},
    });
    std::vector<TAggregateSpec> aggs = {{
        .Name = "v", .Func = "sum",
        .Arg = NQumir::MakeIntrusive<TIdentExpr>(NQumir::TLocation{}, "v"),
    }};
    const auto spec = NKernel::BuildAggregateKernelSpec(TestTypes(), TestAnnotation(), input, {"k"}, aggs);
    // The partial state of one row, (k, sum v), is the row itself: a project
    // that passes both columns on.
    const auto identity = NKernel::BuildProjectKernelSpec(TestTypes(), TestAnnotation(), input, {}, {});
    const TProjectPlanData passThrough{.Columns = {{.Index = 0}, {.Index = 1}}};
    TKernelCompiler compiler({
        .Types = SharedTestTypes(), .Annotation = TestAnnotation(), .Backend = GetParam()});
    const TPipelineSinkSpec passingSink{
        .Kind = EPipelineSinkKind::PartialAggregate, .Spec = &spec, .PassThrough = &identity};
    const TPipelineSinkSpec boundedSink{.Kind = EPipelineSinkKind::PartialAggregate, .Spec = &spec};
    const auto passing = compiler.CompilePipeline({}, &passingSink);
    const auto bounded = compiler.CompilePipeline({}, &boundedSink);
    auto words = [&](const TPipelineKernel& kernel, const TPartialAggregatePolicy& policy, int64_t windowRows = 1024) {
        return PipelineStageWords({
            .WindowRows = windowRows,
            .InputLayouts = PipelineLayoutCodes(&input),
            .OutputLayouts = PipelineLayoutCodes(&input),
            .Sink = TPipelineSink{
                .StringMetadataBuffers = kernel.Sink->StringMetadataBuffers,
                .Partial = policy,
                .PassThrough = kernel.Kernel.Slot == passing.Kernel.Slot
                    ? std::optional(passThrough) : std::nullopt,
            },
        });
    };

    struct TBatch {
        std::vector<int64_t> Keys;
        std::vector<int64_t> Values;
        std::array<TColumn, 2> Columns;
        TRowSet RowSet() {
            Columns = {
                TColumn{.Data = reinterpret_cast<char*>(Keys.data())},
                TColumn{.Data = reinterpret_cast<char*>(Values.data())},
            };
            return TRowSet{
                .ColumnCount = 2, .RowCount = static_cast<int64_t>(Keys.size()),
                .Columns = Columns.data(), .RefCount = 1};
        }
    };
    // The rows and the sum of the sums of each output, which it releases.
    using TOutputs = std::vector<std::pair<int64_t, int64_t>>;
    auto sums = [](std::vector<TRowSet> outputs) {
        TOutputs result;
        for (auto& output : outputs) {
            int64_t sum = 0;
            for (int64_t row = 0; row < output.RowCount; ++row) {
                sum += reinterpret_cast<const int64_t*>(output.Columns[1].Data)[row];
            }
            result.emplace_back(output.RowCount, sum);
            Release(&output);
        }
        return result;
    };
    const TPartialAggregatePolicy judgeAfterFour{
        .SampleRows = 4, .MinReduction = 2, .MaxGroups = 1 << 20};

    // Distinct keys: once the sample is in, the table is emitted and every later
    // batch passes through, with the largest factor too.
    for (const uint64_t minReduction : {uint64_t{2}, uint64_t{1} << 62}) {
        auto policy = judgeAfterFour;
        policy.MinReduction = minReduction;
        NTest::TStageKernelRun run(passing.Kernel.Slot, words(passing, policy));
        TBatch sample{{1, 2, 3, 4}, {10, 20, 30, 40}};
        run.Add(sample.RowSet());
        EXPECT_EQ(sums(run.TakeOutputs()), (TOutputs{{4, 100}}));
        TBatch next{{5, 6}, {50, 60}};
        run.Add(next.RowSet());
        auto outputs = run.TakeOutputs();
        ASSERT_EQ(outputs.size(), 1u);
        const auto* keys = reinterpret_cast<const int64_t*>(outputs[0].Columns[0].Data);
        EXPECT_EQ(std::vector<int64_t>(keys, keys + outputs[0].RowCount), next.Keys);
        EXPECT_EQ(sums(std::move(outputs)), (TOutputs{{2, 110}}));
        EXPECT_TRUE(run.Finish().empty());
    }

    // The sample ends inside a batch: the table goes out after the window that
    // completes it, and the rest of the batch passes through.
    {
        NTest::TStageKernelRun run(passing.Kernel.Slot, words(passing, judgeAfterFour, 2));
        TBatch batch{{1, 2, 3, 4, 5, 6}, {10, 20, 30, 40, 50, 60}};
        run.Add(batch.RowSet());
        EXPECT_EQ(sums(run.TakeOutputs()), (TOutputs{{4, 100}, {2, 110}}));
        EXPECT_TRUE(run.Finish().empty());
    }

    // A lane shorter than the sample stops once it has too many groups for all of it.
    {
        const TPartialAggregatePolicy sixGroups{.SampleRows = 12, .MinReduction = 2, .MaxGroups = 1 << 20};
        NTest::TStageKernelRun run(passing.Kernel.Slot, words(passing, sixGroups));
        TBatch first{{1, 2, 3, 4, 5, 6}, {10, 20, 30, 40, 50, 60}};
        run.Add(first.RowSet());
        EXPECT_TRUE(run.TakeOutputs().empty());
        TBatch second{{7}, {70}};
        run.Add(second.RowSet());
        EXPECT_EQ(sums(run.TakeOutputs()), (TOutputs{{7, 280}}));
        TBatch third{{7, 7}, {80, 90}};
        run.Add(third.RowSet());
        EXPECT_EQ(sums(run.TakeOutputs()), (TOutputs{{2, 170}}));
        EXPECT_TRUE(run.Finish().empty());

        // The same groups in cycles: no key of the first batch repeats, but they are
        // few enough for the sample, so the table keeps hashing to the end.
        NTest::TStageKernelRun cycles(passing.Kernel.Slot, words(passing, sixGroups));
        for (int cycle = 0; cycle < 3; ++cycle) {
            cycles.Add(first.RowSet());
        }
        EXPECT_TRUE(cycles.TakeOutputs().empty());
        EXPECT_EQ(sums(cycles.Finish()), (TOutputs{{6, 630}}));
    }

    // The rows a selection drops do not count: the four groups have one row each.
    {
        NTest::TStageKernelRun run(passing.Kernel.Slot, words(passing, judgeAfterFour));
        TBatch sample{{1, 9, 2, 9, 3, 9, 4, 9}, {10, 0, 20, 0, 30, 0, 40, 0}};
        std::vector<uint8_t> selection{1, 0, 1, 0, 1, 0, 1, 0};
        auto rows = sample.RowSet();
        rows.Selection = selection.data();
        run.Add(rows);
        EXPECT_EQ(sums(run.TakeOutputs()), (TOutputs{{4, 100}}));
        EXPECT_TRUE(run.Finish().empty());
    }

    // Repeated keys: the sample reduces, so the table keeps hashing to the end.
    {
        NTest::TStageKernelRun run(passing.Kernel.Slot, words(passing, judgeAfterFour));
        TBatch sample{{1, 1, 1, 1}, {10, 20, 30, 40}};
        run.Add(sample.RowSet());
        TBatch next{{1, 2}, {50, 60}};
        run.Add(next.RowSet());
        EXPECT_TRUE(run.TakeOutputs().empty());
        EXPECT_EQ(sums(run.Finish()), (TOutputs{{2, 210}}));
    }

    // A bounded table emits its groups and restarts; without a pass-through
    // projection the stage never hands rows through. A flush frees its table, so
    // the heap is the same after each and at the end.
    {
        NTest::TStageKernelRun run(
            bounded.Kernel.Slot, words(bounded, {.SampleRows = 1, .MinReduction = 1 << 30, .MaxGroups = 3}));
        TBatch first{{1, 2, 3}, {10, 20, 30}};
        run.Add(first.RowSet());
        EXPECT_EQ(sums(run.TakeOutputs()), (TOutputs{{3, 60}}));
        const size_t heapBytes = run.HeapBytes();
        for (int flush = 0; flush < 3; ++flush) {
            run.Add(first.RowSet());
            EXPECT_EQ(sums(run.TakeOutputs()), (TOutputs{{3, 60}}));
            EXPECT_EQ(run.HeapBytes(), heapBytes);
        }
        TBatch second{{3, 4}, {1, 2}};
        run.Add(second.RowSet());
        EXPECT_TRUE(run.TakeOutputs().empty());
        EXPECT_EQ(sums(run.Finish()), (TOutputs{{2, 3}}));
        EXPECT_EQ(run.HeapBytes(), heapBytes);
    }
}

QDB_INSTANTIATE_BACKEND_TESTS(AggregateKernelTask);

namespace {

// A row of a windowed batch. A row with Selected false is dropped by the batch's
// selection, and its window start is garbage: 1 + its index, below the bounds the
// tests push, so a sink that read it would fail on a late row.
struct TWindowedRow {
    uint64_t Window = 0;
    int64_t Key = 0;
    int64_t Value = 0;
    bool Selected = true;
};

// A batch of (k i64, w, v i64), w of `width` bytes; it stays the caller's.
class TWindowedBatch {
public:
    explicit TWindowedBatch(const std::vector<TWindowedRow>& rows, int64_t width = 8)
        : Starts_(rows.size() * width)
    {
        for (size_t i = 0; i < rows.size(); ++i) {
            const uint64_t start = rows[i].Selected ? rows[i].Window : 1 + i;
            std::memcpy(Starts_.data() + i * width, &start, width);
            Keys_.push_back(rows[i].Key);
            Values_.push_back(rows[i].Value);
            Selection_.push_back(rows[i].Selected ? 1 : 0);
            Dropped_ = Dropped_ || !rows[i].Selected;
        }
        Columns_ = {
            TColumn{.Data = reinterpret_cast<char*>(Keys_.data())},
            TColumn{.Data = Starts_.data()},
            TColumn{.Data = reinterpret_cast<char*>(Values_.data())},
        };
    }

    TRowSet RowSet()
    {
        return TRowSet{
            .ColumnCount = 3,
            .RowCount = static_cast<int64_t>(Keys_.size()),
            .Columns = Columns_.data(),
            .Selection = Dropped_ ? Selection_.data() : nullptr,
            .RefCount = 1,
        };
    }

private:
    std::vector<char> Starts_;
    std::vector<int64_t> Keys_;
    std::vector<int64_t> Values_;
    std::vector<uint8_t> Selection_;
    bool Dropped_ = false;
    std::array<TColumn, 3> Columns_;
};

// The groups of one window as an output holds them: its start and sum(v) by k.
struct TWindowGroups {
    uint64_t Start = 0;
    std::map<int64_t, int64_t> Sums;

    bool operator==(const TWindowGroups&) const = default;
};

std::ostream& operator<<(std::ostream& out, const TWindowGroups& window) {
    out << "{w" << window.Start << ":";
    for (const auto& [key, sum] : window.Sums) {
        out << " " << key << "=" << sum;
    }
    return out << "}";
}

// The window of each output, which must hold one window; releases them.
std::vector<TWindowGroups> WindowsOf(std::vector<TRowSet> outputs, int64_t width = 8) {
    std::vector<TWindowGroups> windows;
    for (auto& output : outputs) {
        EXPECT_EQ(output.ColumnCount, 3);
        EXPECT_GT(output.RowCount, 0);
        TWindowGroups window;
        for (int64_t row = 0; row < output.RowCount; ++row) {
            uint64_t start = 0;
            std::memcpy(&start, output.Columns[0].Data + row * width, width);
            if (row == 0) {
                window.Start = start;
            }
            EXPECT_EQ(start, window.Start) << "an output holds two windows";
            const auto key = reinterpret_cast<const int64_t*>(output.Columns[1].Data)[row];
            window.Sums[key] = reinterpret_cast<const int64_t*>(output.Columns[2].Data)[row];
        }
        windows.push_back(std::move(window));
        Release(&output);
    }
    return windows;
}

// The windowed final aggregate (Watermarks-plan, stage 4): sum(v) by (w, k) over
// (k, w, v), windowed by w, its first key in input column 1, on its real kernel for
// each backend.
class WindowedAggregateKernelTask : public testing::TestWithParam<EKernelBackend> {
protected:
    NTest::TAggregateKernel Compile(NQumir::NAst::TTypePtr window = nullptr) const {
        auto& types = TestTypes();
        const auto& input = *types.MakeStruct({
            {"k", types.MakeInteger()},
            {"w", window ? window : types.MakeInteger()},
            {"v", types.MakeInteger()},
        });
        std::vector<TAggregateSpec> aggs = {{
            .Name = "s",
            .Func = "sum",
            .Arg = NQumir::MakeIntrusive<TIdentExpr>(NQumir::TLocation{}, "v"),
        }};
        auto spec = NKernel::BuildAggregateKernelSpec(types, TestAnnotation(), input, {"w", "k"}, aggs);
        spec.AggregateRowLayout = true;
        TKernelCompiler compiler({
            .Types = SharedTestTypes(), .Annotation = TestAnnotation(), .Backend = GetParam()});
        return NTest::CompileAggregateKernel(compiler, spec, EPipelineSinkKind::WindowedAggregate);
    }

    static std::vector<int64_t> Words(const NTest::TAggregateKernel& kernel, int64_t width = 8,
        const TAggregateTablePlan& table = {}, ELateRows late = ELateRows::Fail,
        int64_t maxGroups = std::numeric_limits<int64_t>::max())
    {
        return NTest::AggregateWords(kernel, table, NScheduler::FallbackPipelineWindowRows,
            TAggregateWindow{.Column = 1, .Width = width, .Late = late, .MaxGroups = maxGroups});
    }
};

using TWindows = std::vector<TWindowGroups>;

} // namespace

// HOP's bound promises that every later row belongs to windows that start at or after it,
// so a bound closes exactly the windows that start before it: not the one that starts at
// it, which later rows still reach, and a bound between two starts closes the earlier
// one. The windows go out in start order, a batch each, and the bound after them.
TEST_P(WindowedAggregateKernelTask, ClosesTheWindowsThatStartBeforeTheBound) {
    const auto kernel = Compile();
    NTest::TStageKernelRun run(kernel.Slot, Words(kernel));
    TWindowedBatch first({{0, 1, 1}, {0, 2, 2}, {0, 1, 3}, {10, 1, 4}});
    run.Add(first.RowSet());
    // Window 0 opened in the batch before.
    TWindowedBatch second({{10, 2, 5}, {20, 1, 6}, {0, 2, 7}});
    run.Add(second.RowSet());
    run.PushWatermark(10);
    run.Run();
    EXPECT_EQ(WindowsOf(run.TakeOutputs()), (TWindows{{0, {{1, 4}, {2, 9}}}}));

    TWindowedBatch third({{10, 1, 8}, {30, 1, 9}});
    run.Add(third.RowSet());
    run.PushWatermark(25);
    run.Run();
    EXPECT_EQ(WindowsOf(run.TakeOutputs()), (TWindows{{10, {{1, 12}, {2, 5}}}, {20, {{1, 6}}}}));
    EXPECT_EQ(WindowsOf(run.Finish()), (TWindows{{30, {{1, 9}}}}));
    EXPECT_EQ(run.Watermarks(), (std::vector<std::pair<size_t, uint64_t>>{{1, 10}, {3, 25}}));
}

// On the kernel ABI: each flush call fills one output with the groups of the next window
// that the bound closes and answers Output; the call that finds none fills nothing and
// answers Passed. At the end of the input each call emits the next window left, and the
// last one finishes.
TEST_P(WindowedAggregateKernelTask, AnswersOutputForEachClosedWindowThenPassed) {
    const auto kernel = Compile();
    TKernelHeap heap;
    TKernelHeapScope scope(heap);
    TStringArena strings;
    const auto words = Words(kernel);
    const TKernelParams params{.Strings = &strings, .Words = words.data()};
    auto* state = kernel.Slot->Call<TKernelCreateFn>(0, &params);
    TRowSet output = {};
    EXPECT_EQ(kernel.Slot->Call<TKernelExecuteFn>(
        1, state, KernelNoInput, static_cast<TRowSet*>(nullptr), &output), KernelNeedInput);
    // Windows that open out of start order.
    TWindowedBatch batch({{40, 1, 1}, {0, 1, 2}, {20, 1, 3}, {10, 1, 4}, {30, 1, 5}, {0, 2, 6}});
    auto rows = batch.RowSet();
    EXPECT_EQ(kernel.Slot->Call<TKernelExecuteFn>(1, state, int64_t{0}, &rows, &output), KernelNeedInput);
    EXPECT_EQ(output.RowCount, 0);
    EXPECT_EQ(output.Private, nullptr);

    auto take = [&] {
        AdoptKernelOwnedRowSet(output);
        return WindowsOf({std::exchange(output, {})});
    };
    for (const auto& expected : TWindows{{0, {{1, 2}, {2, 6}}}, {10, {{1, 4}}}, {20, {{1, 3}}}}) {
        EXPECT_EQ(kernel.Slot->Call<TKernelFlushFn>(2, state, int64_t{0}, uint64_t{25}, &output), KernelFlushOutput);
        EXPECT_EQ(take(), TWindows{expected});
    }
    for (int i = 0; i < 2; ++i) {
        EXPECT_EQ(kernel.Slot->Call<TKernelFlushFn>(2, state, int64_t{0}, uint64_t{25}, &output), KernelFlushPassed);
        EXPECT_EQ(output.RowCount, 0);
        EXPECT_EQ(output.Private, nullptr);
    }

    EXPECT_EQ(kernel.Slot->Call<TKernelExecuteFn>(
        1, state, int64_t{0}, static_cast<TRowSet*>(nullptr), &output), KernelHasOutput);
    EXPECT_EQ(take(), (TWindows{{30, {{1, 5}}}}));
    EXPECT_EQ(kernel.Slot->Call<TKernelExecuteFn>(
        1, state, KernelNoInput, static_cast<TRowSet*>(nullptr), &output), KernelFinished);
    EXPECT_EQ(take(), (TWindows{{40, {{1, 1}}}}));
}

// A row of a window that has closed is late: a partition that was idle came back below the
// bound. With late = fail of its stream the aggregate fails the query with a query error
// (NQumir::TError), also for a window that never opened.
TEST_P(WindowedAggregateKernelTask, FailsOnALateRow) {
    const auto kernel = Compile();
    for (const uint64_t late : {0, 5}) {
        NTest::TStageKernelRun run(kernel.Slot, Words(kernel));
        TWindowedBatch first({{0, 1, 1}});
        run.Add(first.RowSet());
        run.PushWatermark(10);
        run.Run();
        EXPECT_EQ(WindowsOf(run.TakeOutputs()), (TWindows{{0, {{1, 1}}}}));
        TWindowedBatch second({{10, 1, 2}, {late, 1, 3}});
        try {
            run.Add(second.RowSet());
            FAIL() << "the aggregate took a row of window " << late;
        } catch (const NQumir::TError& e) {
            EXPECT_NE(std::string(e.what()).find("windowed aggregate: a row of a closed window: a partition that was "
                "idle came back below the watermark; late = fail of its table fails the query on a late row"),
                std::string::npos) << e.what();
        }
        EXPECT_EQ(run.LateWindowRows(), 0u);
    }
}

// With late = drop the aggregate drops the late window rows, of a closed window or of one that
// never opened, and its task counts them; a row the selection drops is not counted. The open
// windows take their rows as before.
TEST_P(WindowedAggregateKernelTask, DropsAndCountsTheLateWindowRows) {
    const auto kernel = Compile();
    NTest::TStageKernelRun run(kernel.Slot, Words(kernel, 8, {}, ELateRows::Drop));
    TWindowedBatch first({{0, 1, 1}, {10, 1, 2}});
    run.Add(first.RowSet());
    run.PushWatermark(10);
    run.Run();
    EXPECT_EQ(WindowsOf(run.TakeOutputs()), (TWindows{{0, {{1, 1}}}}));
    TWindowedBatch second({{0, 1, 3}, {10, 2, 4}, {5, 1, 5}, {5, 2, 6, false}, {5, 1, 7}, {20, 1, 8}});
    run.Add(second.RowSet());
    EXPECT_EQ(run.LateWindowRows(), 3u);
    TWindowedBatch third({{0, 2, 9}});
    run.Add(third.RowSet());
    EXPECT_EQ(run.LateWindowRows(), 4u);
    EXPECT_EQ(WindowsOf(run.Finish()), (TWindows{{10, {{1, 2}, {2, 4}}}, {20, {{1, 8}}}}));
    EXPECT_EQ(run.LateWindowRows(), 4u);
}

// The groups of the open windows add up from the sizes of their tables, in each table layout, and a
// window that closes gives its groups back. Past stream:max_window_groups, checked once a batch, the
// query fails with a query error that names the count, the limit and the bound; at the limit it goes on.
TEST_P(WindowedAggregateKernelTask, FailsPastTheGroupsOfItsOpenWindows) {
    const auto kernel = Compile();
    for (const auto& table : {
             TAggregateTablePlan{},
             TAggregateTablePlan{.Layout = EAggregateTableLayout::Row, .InitialGroups = 4},
             TAggregateTablePlan{.RowSwitchGroups = 4, .RowExpectedGroups = 64}})
    {
        NTest::TStageKernelRun run(kernel.Slot, Words(kernel, 8, table, ELateRows::Fail, 41));
        std::vector<TWindowedRow> rows;
        for (int64_t key = 0; key < 40; ++key) {
            rows.push_back({0, key, 1});
        }
        rows.push_back({10, 1, 1});
        TWindowedBatch first(rows);
        run.Add(first.RowSet());
        run.PushWatermark(10);
        run.Run();
        EXPECT_EQ(WindowsOf(run.TakeOutputs()).size(), 1u);
        // 41 groups again: 2 of window 10 and 39 of window 20.
        rows = {{10, 2, 1}};
        for (int64_t key = 0; key < 39; ++key) {
            rows.push_back({20, key, 1});
        }
        TWindowedBatch second(rows);
        run.Add(second.RowSet());
        TWindowedBatch third({{20, 39, 1}});
        try {
            run.Add(third.RowSet());
            FAIL() << "the aggregate took a 42nd group";
        } catch (const NQumir::TError& e) {
            EXPECT_NE(std::string(e.what()).find("windowed aggregate: 42 open groups exceed stream:max_window_groups "
                "(41) at window bound W'=10; event time stalls, the windows are too wide, or one batch spans too "
                "many windows"), std::string::npos)
                << e.what();
        }
    }
    // Before any watermark every window a batch touches is open, and no bound has come yet.
    NTest::TStageKernelRun run(kernel.Slot, Words(kernel, 8, {}, ELateRows::Fail, 1));
    TWindowedBatch batch({{0, 1, 1}, {10, 1, 1}});
    try {
        run.Add(batch.RowSet());
        FAIL() << "the aggregate took a second group";
    } catch (const NQumir::TError& e) {
        EXPECT_NE(std::string(e.what()).find("2 open groups exceed stream:max_window_groups (1) before the first "
            "window bound;"), std::string::npos) << e.what();
    }
}

// Without a bound every window stays open, and the end of the input emits them in start
// order, though they opened out of it.
TEST_P(WindowedAggregateKernelTask, EmitsTheOpenWindowsInStartOrderAtTheEnd) {
    const auto kernel = Compile();
    NTest::TStageKernelRun run(kernel.Slot, Words(kernel));
    TWindowedBatch first({{20, 1, 1}, {0, 1, 2}});
    run.Add(first.RowSet());
    TWindowedBatch second({{10, 1, 3}, {20, 2, 4}});
    run.Add(second.RowSet());
    EXPECT_TRUE(run.TakeOutputs().empty());
    EXPECT_EQ(WindowsOf(run.Finish()), (TWindows{{0, {{1, 2}}}, {10, {{1, 3}}}, {20, {{1, 1}, {2, 4}}}}));
}

// A bound before any row closes nothing; a window with no row never opens, also when the
// selection drops every row that names it, and a dropped row, whose start is of a closed
// window, ends no run.
TEST_P(WindowedAggregateKernelTask, OpensAWindowWithItsFirstRow) {
    const auto kernel = Compile();
    NTest::TStageKernelRun run(kernel.Slot, Words(kernel));
    run.PushWatermark(10);
    run.Run();
    EXPECT_TRUE(run.TakeOutputs().empty());
    TWindowedBatch batch({
        {10, 1, 1},
        {0, 0, 100, false},
        {10, 2, 2},
        {20, 0, 100, false},
        {30, 1, 3},
        {40, 0, 100, false},
    });
    run.Add(batch.RowSet());
    run.PushWatermark(35);
    run.Run();
    EXPECT_EQ(WindowsOf(run.TakeOutputs()), (TWindows{{10, {{1, 1}, {2, 2}}}, {30, {{1, 3}}}}));
    EXPECT_TRUE(run.Finish().empty());
    EXPECT_EQ(run.Watermarks(), (std::vector<std::pair<size_t, uint64_t>>{{0, 10}, {2, 35}}));
}

// A run that starts within a batch folds from its first row, in each layout a table can
// plan: swiss, rows, and a swiss table that moves to rows within the run.
TEST_P(WindowedAggregateKernelTask, FoldsARunFromItsFirstRowInEveryTableLayout) {
    const auto kernel = Compile();
    std::vector<TWindowedRow> rows = {{0, 1, 1}, {0, 2, 2}, {0, 1, 3}};
    TWindows expected = {{0, {{1, 4}, {2, 2}}}, {10, {}}, {20, {{1, 7}}}};
    for (int64_t i = 0; i < 100; ++i) {
        rows.push_back({10, i % 40, i});
        expected[1].Sums[i % 40] += i;
    }
    rows.push_back({20, 1, 7});
    for (const auto& table : {
             TAggregateTablePlan{},
             TAggregateTablePlan{.Layout = EAggregateTableLayout::Row, .InitialGroups = 4},
             TAggregateTablePlan{.RowSwitchGroups = 4, .RowExpectedGroups = 64}})
    {
        NTest::TStageKernelRun run(kernel.Slot, Words(kernel, 8, table));
        TWindowedBatch batch(rows);
        run.Add(batch.RowSet());
        EXPECT_EQ(WindowsOf(run.Finish()), expected);
    }
}

// The start is read at its width, unsigned: a u32 start above the signed range stays.
TEST_P(WindowedAggregateKernelTask, ReadsTheWindowStartAtItsWidth) {
    auto& types = TestTypes();
    const std::vector<std::tuple<NQumir::NAst::TTypePtr, int64_t, uint64_t>> cases = {
        {types.MakeInteger(TIntegerType::U8), 1, 200},
        {types.MakeInteger(TIntegerType::I16), 2, 30000},
        {types.MakeInteger(TIntegerType::U32), 4, 3000000000ull},
    };
    for (const auto& [type, width, base] : cases) {
        SCOPED_TRACE(width);
        const auto kernel = Compile(type);
        NTest::TStageKernelRun run(kernel.Slot, Words(kernel, width));
        TWindowedBatch batch({{base, 1, 1}, {base + 10, 1, 2}, {base, 1, 3}}, width);
        run.Add(batch.RowSet());
        run.PushWatermark(base + 1);
        run.Run();
        EXPECT_EQ(WindowsOf(run.TakeOutputs(), width), (TWindows{{base, {{1, 4}}}}));
        EXPECT_EQ(WindowsOf(run.Finish(), width), (TWindows{{base + 10, {{1, 2}}}}));
    }
}

// A window that closes leaves whole: its table and records go back to the task heap.
TEST_P(WindowedAggregateKernelTask, FreesEachWindowWhenItCloses) {
    const auto kernel = Compile();
    NTest::TStageKernelRun run(kernel.Slot, Words(kernel));
    run.Run();
    const auto empty = run.HeapBytes();
    std::vector<TWindowedRow> rows;
    for (uint64_t i = 0; i < 1000; ++i) {
        rows.push_back({i * 10, static_cast<int64_t>(i % 3), 1});
    }
    TWindowedBatch batch(rows);
    run.Add(batch.RowSet());
    const auto open = run.HeapBytes() - empty;

    run.PushWatermark(5000);
    run.Run();
    EXPECT_EQ(WindowsOf(run.TakeOutputs()).size(), 500u);
    const auto half = run.HeapBytes() - empty;
    EXPECT_GT(half, open * 2 / 5);
    EXPECT_LT(half, open * 3 / 5);

    run.PushWatermark(10000);
    run.Run();
    EXPECT_EQ(WindowsOf(run.TakeOutputs()).size(), 500u);
    // The array of the open windows stays.
    EXPECT_LT(run.HeapBytes() - empty, open / 20) << "open " << open;
    EXPECT_TRUE(run.Finish().empty());
}

QDB_INSTANTIATE_BACKEND_TESTS(WindowedAggregateKernelTask);

// ROLLUP(k) on the kernel ABI (#298): set 0 groups by k and folds the input,
// set 1 is the empty set, seeded, that folds the groups of set 0.
class GroupingSetsKernelTask : public testing::TestWithParam<EKernelBackend> {
protected:
    // sum(v) over (k i64, v i64).
    TGroupingSetsKernels Compile() const {
        auto ident = [](const char* name) {
            return NQumir::MakeIntrusive<TIdentExpr>(NQumir::TLocation{}, name);
        };
        auto nullableI64 = MakeNullableType(TestTypes(), TestTypes().MakeInteger());
        const auto& input = *TestTypes().MakeStruct({
            {TAggregateOperator::GroupingIdColumn, TestTypes().MakeInteger(TIntegerType::I32)},
            {"k", nullableI64},
            {"v", TestTypes().MakeInteger()},
        });
        const std::vector<std::string> keys = {TAggregateOperator::GroupingIdColumn, "k"};
        auto spec = NKernel::BuildAggregateKernelSpec(
            TestTypes(), TestAnnotation(), input, keys, {{.Name = "s", .Func = "sum", .Arg = ident("v")}}, {1});
        auto mergeSpec = NKernel::BuildAggregateKernelSpec(
            TestTypes(), TestAnnotation(), *static_cast<const TStructType*>(spec.OutputSchema), keys,
            {{.Name = "s", .Func = "sum", .Arg = ident("s")}}, {1});
        TKernelCompiler compiler({
            .Types = SharedTestTypes(), .Annotation = TestAnnotation(), .Backend = GetParam()});
        return compiler.CompileGroupingSetsAggregate(spec, mergeSpec);
    }

    // Runs a batch of (keys, values), if any, through a task; returns the rows
    // as "set|k|s", NULL as "-".
    std::vector<std::string> Run(std::vector<int64_t> keys, std::vector<int64_t> values) const {
        const auto kernels = Compile();
        // The heap of the query, which reclaims the kernel's state.
        TKernelHeap heap;
        TKernelHeapScope scope(heap);
        TOneToOneConnection input(2);
        TOneToOneConnection output(4);
        TKernelTask task(
            std::make_shared<TKernelCode>(TKernelCode{
                .Slot = kernels.Slot,
                .Words = GroupingSetsStageWords(
                    {{0}, {}}, 1, {}, kernels.Sets.StringMetadataBuffers,
                    {}, kernels.Merge.StringMetadataBuffers)}),
            {TInputPort{.Connection = &input}}, TOutputPort{.Connection = &output});
        std::array columns{
            TColumn{.Data = reinterpret_cast<char*>(keys.data())},
            TColumn{.Data = reinterpret_cast<char*>(values.data())},
        };
        if (!keys.empty()) {
            EXPECT_TRUE(input.Push(0, TRowSet{
                .ColumnCount = 2,
                .RowCount = static_cast<int64_t>(keys.size()),
                .Columns = columns.data(),
                .RefCount = 1,
            }));
        }
        input.Finish(0);
        // The batch is folded, then a set per call: set 0, then set 1 and the
        // end. Set 0 of no rows has no output, so that call runs on to the end.
        if (!keys.empty()) {
            EXPECT_EQ(task.Execute(), ETaskResult::OK);
        }
        EXPECT_EQ(task.Execute(), ETaskResult::FINISHED);
        // The tables left with the groups; only the stage's state stays.
        EXPECT_LT(heap.Bytes(), 2048u);
        auto valid = [](const TColumn& column, int64_t row) {
            const int64_t bit = row + column.MaskBitOffset;
            return !column.Mask || ((column.Mask[bit >> 3] >> (bit & 7)) & 1) != 0;
        };
        auto value = [&](const TColumn& column, int64_t row) {
            return valid(column, row)
                ? std::to_string(reinterpret_cast<const int64_t*>(column.Data)[row])
                : std::string("-");
        };
        std::vector<std::string> rows;
        TRowSet result{};
        while (output.Fetch(0, result) == EFetchResult::OK) {
            for (int64_t row = 0; row < result.RowCount; ++row) {
                rows.push_back(std::to_string(reinterpret_cast<const int32_t*>(result.Columns[0].Data)[row])
                    + "|" + value(result.Columns[1], row) + "|" + value(result.Columns[2], row));
            }
            Release(&result);
        }
        std::ranges::sort(rows);
        return rows;
    }
};

TEST_P(GroupingSetsKernelTask, EmitsEachSetAndFoldsItIntoItsSubset) {
    EXPECT_EQ(Run({1, 2, 1}, {10, 20, 30}),
        (std::vector<std::string>{"0|1|40", "0|2|20", "1|-|60"}));
    // A table that grew is freed too.
    std::vector<int64_t> distinct(1000);
    std::iota(distinct.begin(), distinct.end(), 0);
    EXPECT_EQ(Run(distinct, distinct).size(), 1001u);
}

// The empty set holds its group from the start.
TEST_P(GroupingSetsKernelTask, EmitsTheEmptySetOverAnEmptyInput) {
    EXPECT_EQ(Run({}, {}), (std::vector<std::string>{"1|-|-"}));
}

QDB_INSTANTIATE_BACKEND_TESTS(GroupingSetsKernelTask);

} // namespace

int main(int argc, char** argv) {
    ::testing::InitGoogleTest(&argc, argv);
    NQumir::NCodeGen::TLLVMInitializer llvmInit;
    return RUN_ALL_TESTS();
}
