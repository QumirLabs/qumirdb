#include <qdb/scheduler/connections/local.h>
#include <gtest/gtest.h>

#include "mock_source.h"
#include "plan_runner.h"
#include "test_types.h"
#include "expected_result.h"
#include "test_util.h"
#include "test_worker_pool.h"

#include <qdb/exec/plan_builder.h>
#include <qdb/exec/runtime_filter.h>
#include <qdb/io/parquet/source.h>
#include <qdb/io/text/sink.h>
#include <qdb/kernel/finalize.h>
#include <qdb/plan/build.h>
#include <qdb/plan/ops/join.h>
#include <qdb/plan/ops/cte_consumer.h>
#include <qdb/plan/ops/source.h>
#include <qdb/plan/ops/window.h>
#include <qdb/plan/pipeline.h>
#include <qdb/plan/types/dict_string.h>
#include <qdb/plan/plan_print.h>
#include <qdb/plan/passes/runtime_filters.h>
#include <qdb/scheduler/impl/executor.h>
#include <qdb/scheduler/impl/threaded_scheduler.h>
#include <qdb/scheduler/lowering/plan_lowerer.h>
#include <qdb/scheduler/tasks/runtime_adapter.h>
#include <qdb/scheduler/lowering/scan_split.h>
#include <qdb/lang/sql/parser.h>

#include <qumir/codegen/llvm/llvm_initializer.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <expected>
#include <functional>
#include <initializer_list>
#include <numeric>
#include <optional>
#include <ranges>
#include <span>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <utility>

using namespace NQdb;

namespace {

class TSplitMockSource final : public TMockSource {
public:
    using TMockSource::TMockSource;

    std::vector<NScheduler::TScanRowGroup> PruneRowGroups(
        NQumir::NAst::TTypeFactory&,
        const NQumir::NAst::TExprPtr&,
        std::string_view,
        const NQdb::NKernel::TAnnotationContext&,
        std::ostream*,
        const std::unordered_set<std::string>*) const override {
        return {
            {.RowGroup = 0, .RowCount = 100, .ByteSize = 800},
            {.RowGroup = 1, .RowCount = 100, .ByteSize = 800},
            {.RowGroup = 2, .RowCount = 100, .ByteSize = 800},
            {.RowGroup = 3, .RowCount = 100, .ByteSize = 800},
        };
    }
};

// Reads every string column it is asked about as dictionary codes.
class TDictionaryMockSource final : public TMockSource {
public:
    using TMockSource::TMockSource;

    std::vector<std::string> DictionaryColumns(
        std::span<const std::string> columns,
        const std::optional<std::vector<int>>&) const override
    {
        return {columns.begin(), columns.end()};
    }
};

class TStatsSplitMockSource final : public TMockSource {
public:
    TStatsSplitMockSource(uint64_t rows, uint64_t ndv)
        : TMockSource({"k"})
        , Stats_(std::make_shared<TStats>())
    {
        Stats_->RowCount = rows;
        auto column = std::make_shared<TStats::TColumnStats>();
        column->Domain = ndv;
        Stats_->ColumnStats["k"] = std::move(column);
    }

    const TStatsPtr Stats() const override {
        return Stats_;
    }

    std::vector<NScheduler::TScanRowGroup> PruneRowGroups(
        NQumir::NAst::TTypeFactory&,
        const NQumir::NAst::TExprPtr&,
        std::string_view,
        const NQdb::NKernel::TAnnotationContext&,
        std::ostream*,
        const std::unordered_set<std::string>*) const override {
        return {
            {.RowGroup = 0, .RowCount = 25'000'000, .ByteSize = 200'000'000},
            {.RowGroup = 1, .RowCount = 25'000'000, .ByteSize = 200'000'000},
            {.RowGroup = 2, .RowCount = 25'000'000, .ByteSize = 200'000'000},
            {.RowGroup = 3, .RowCount = 25'000'000, .ByteSize = 200'000'000},
        };
    }

private:
    TStatsPtr Stats_;
};

class TRecordingFilterBindingFactory final : public IRuntimeFilterBindingFactory {
public:
    TRuntimeFilterBinding Create(
        uint32_t id, size_t producerCount, size_t bloomBytes,
        std::shared_ptr<TRuntimeContext> runtimeContext) override {
        Created.emplace_back(id, producerCount);
        auto binding = Local_.Create(id, producerCount, bloomBytes, std::move(runtimeContext));
        Filters.push_back(std::static_pointer_cast<TRuntimeFilter>(binding.Probe));
        return binding;
    }

    std::vector<std::pair<uint32_t, size_t>> Created;
    // Kept for their counters.
    std::vector<std::shared_ptr<TRuntimeFilter>> Filters;

private:
    TLocalRuntimeFilterBindingFactory Local_;
};

TJoinOperator* FindJoin(const TOperatorPtr& node) {
    if (auto join = TMaybeOp<TJoinOperator>(node)) {
        return join.Cast().Get();
    }
    for (const auto& child : node->Inputs()) {
        if (auto* join = FindJoin(child)) {
            return join;
        }
    }
    return nullptr;
}

bool HasRuntimeFilterUse(const TOperatorPtr& node) {
    if (!node->RuntimeFilterUses.empty()) {
        return true;
    }
    for (const auto& input : node->Inputs()) {
        if (HasRuntimeFilterUse(input)) {
            return true;
        }
    }
    return false;
}

TOperatorPtr BuildSqlPlan(
    std::string_view sql,
    const std::unordered_map<std::string, ITable*>& sources,
    TPlanPassOptions passes = {.EnableCbo = false})
{
    std::istringstream input{std::string(sql)};
    NSql::TTokenStream tokens(input);
    NSql::TParser parser(TestTypes(), DefaultMaxNesting);
    auto parsed = parser.Parse(tokens);
    if (!parsed) {
        throw std::runtime_error(parsed.error().ToString());
    }
    auto plan = BuildPlan(TestTypes(), TestAnnotation(), *parsed, [&](NQumir::NAst::TTypeFactory& types, std::string_view table)
        -> std::expected<TOperatorPtr, NQumir::TError>
    {
        auto it = sources.find(std::string(table));
        if (it == sources.end()) {
            return std::unexpected(
                NQumir::TError("unknown table: " + std::string(table)));
        }
        return NQumir::MakeIntrusive<TSourceOperator>(
            types, Borrow(*it->second), std::string(table));
    });
    if (!plan) {
        throw std::runtime_error(plan.error().ToString());
    }
    auto root = *plan;
    passes.Annotation = TestAnnotation();
    ApplyPlanPasses(TestTypes(), root, std::move(passes));
    return root;
}

NScheduler::TSettings SingleSettings() {
    NScheduler::TSettings settings;
    settings.Scheduler.Mode =
        NScheduler::EExecutionMode::SingleThreadedScheduler;
    settings.Scheduler.WorkerCount = 1;
    settings.ScanSplit.Strategy = NScheduler::EScanSplitStrategy::SerialRead;
    settings.ScanSplit.MaxScanTasks = 1;
    settings.HashShuffle.PartitionCount = 1;
    settings.HashShuffle.MaxPartitionCount = 1;
    return settings;
}

NScheduler::TSettings MultiSettings() {
    NScheduler::TSettings settings;
    settings.Scheduler.Mode =
        NScheduler::EExecutionMode::ThreadedScheduler;
    settings.Scheduler.WorkerCount = 4;
    settings.ScanSplit.MaxScanTasks = 4;
    settings.HashShuffle.PartitionCount = 2;
    settings.HashShuffle.MaxPartitionCount = 2;
    return settings;
}

struct TCollectSink : ISink {
    void Write(const TRowSet& rowSet) override
    {
        Rows += SelectedRows(static_cast<size_t>(rowSet.RowCount), rowSet.Selection);
    }

    std::atomic<size_t> Rows = 0;
};

struct TBuiltPlan {
    TOperatorPtr Logical;
    TExecPlan Exec;
    std::vector<TGeneratedKernel> Kernels;
    size_t PhysicalTasks = 0;
    std::unordered_map<std::string, size_t> SourceLanes;
    struct TRepartition {
        std::vector<int64_t> KeyColumns;
        size_t Sources = 0;
        size_t Destinations = 0;
    };
    std::vector<TRepartition> Repartitions;
};

TBuiltPlan Lower(
    std::string_view sql,
    const std::unordered_map<std::string, ITable*>& sources,
    NScheduler::TSettings settings,
    TPlanPassOptions passes = {.EnableCbo = false})
{
    auto logical = BuildSqlPlan(sql, sources, std::move(passes));
    auto lowered = NScheduler::LowerPlanToGraph(logical, SharedTestTypes(), settings, nullptr, TestAnnotation());
    auto exec = BuildExecPlan(lowered);
    if (!exec) {
        throw std::runtime_error(exec.error());
    }
    std::vector<TBuiltPlan::TRepartition> repartitions;
    std::unordered_map<std::string, size_t> sourceLanes;
    for (const auto& node : lowered.Graph->Nodes()) {
        if (const auto label = ScanLaneLabel(*node); !label.empty()) {
            ++sourceLanes[std::string(label)];
        }
    }
    // The shuffle tasks of one exchange share a task group.
    std::unordered_map<NScheduler::TTaskGroupId, size_t> exchanges;
    for (const auto& record : lowered.NodeSpecs) {
        const auto* shuffle = record
            ? std::get_if<NScheduler::THashShuffleNode>(&record->Body)
            : nullptr;
        if (!shuffle) {
            continue;
        }
        const auto [exchange, added] = exchanges.emplace(record->TaskGroupId, repartitions.size());
        if (added) {
            repartitions.push_back({
                .KeyColumns = std::visit([](const auto& hash) { return hash.KeyColumns; }, shuffle->Hash),
                .Destinations = shuffle->Out.size(),
            });
        }
        ++repartitions[exchange->second].Sources;
    }
    return {
        .Logical = std::move(logical),
        .Exec = std::move(*exec),
        .Kernels = std::move(lowered.Kernels),
        .PhysicalTasks = lowered.Graph->Nodes().size(),
        .SourceLanes = std::move(sourceLanes),
        .Repartitions = std::move(repartitions),
    };
}

void ExpectSameSemanticPlan(const TExecPlan& left, const TExecPlan& right) {
    ASSERT_EQ(left.Root, right.Root);
    ASSERT_EQ(left.Nodes.size(), right.Nodes.size());
    ASSERT_EQ(left.RootLimit.has_value(), right.RootLimit.has_value());
    for (size_t i = 0; i < left.Nodes.size(); ++i) {
        const auto& l = left.Nodes[i];
        const auto& r = right.Nodes[i];
        EXPECT_EQ(l.Id, r.Id) << i;
        EXPECT_EQ(l.StageId, r.StageId) << i;
        EXPECT_EQ(l.Kind, r.Kind) << i;
        EXPECT_EQ(l.AggregatePhase, r.AggregatePhase) << i;
        ASSERT_EQ(l.RuntimeFilterUse.has_value(),
            r.RuntimeFilterUse.has_value()) << i;
        if (l.RuntimeFilterUse) {
            EXPECT_EQ(l.RuntimeFilterUse->Id, r.RuntimeFilterUse->Id) << i;
            EXPECT_EQ(l.RuntimeFilterUse->ProbeKeys,
                r.RuntimeFilterUse->ProbeKeys) << i;
        }
        EXPECT_EQ(l.Inputs, r.Inputs) << i;
        ASSERT_TRUE(l.OutputType) << i;
        ASSERT_TRUE(r.OutputType) << i;
        EXPECT_EQ(l.OutputType->ToString(), r.OutputType->ToString()) << i;
    }
}

void ExpectKernelBindings(const TBuiltPlan& built) {
    std::vector<bool> seen(built.Kernels.size(), false);
    for (const auto& node : built.Exec.Nodes) {
        for (const auto kernelIndex : node.KernelIndexes) {
            ASSERT_LT(kernelIndex, built.Kernels.size());
            EXPECT_EQ(built.Kernels[kernelIndex].ExecStageId, node.StageId);
            seen[kernelIndex] = true;
        }
    }
    EXPECT_TRUE(std::ranges::all_of(seen, [](bool value) { return value; }));
}

size_t CountKind(const TExecPlan& plan, EExecPlanNodeKind kind) {
    return std::ranges::count_if(plan.Nodes, [&](const auto& node) {
        return node.Kind == kind;
    });
}

TEST(ExecPlanBuilder, SingleAndMultiCollapseJoinToSameSemanticDag) {
    TSplitMockSource left({"k", "lv"});
    TSplitMockSource right({"k", "rv"});
    const std::unordered_map<std::string, ITable*> sources{
        {"l", &left},
        {"r", &right},
    };
    constexpr std::string_view sql =
        "SELECT l.k FROM l JOIN r ON l.k = r.k";

    auto single = Lower(sql, sources, SingleSettings());
    auto multi = Lower(sql, sources, MultiSettings());

    EXPECT_GT(multi.PhysicalTasks, single.PhysicalTasks);
    ExpectSameSemanticPlan(single.Exec, multi.Exec);
    ExpectKernelBindings(single);
    ExpectKernelBindings(multi);
    EXPECT_EQ(CountKind(single.Exec, EExecPlanNodeKind::Join), 1u);
    EXPECT_EQ(CountKind(multi.Exec, EExecPlanNodeKind::Join), 1u);
}

bool HasDictString(const NQumir::NAst::TTypePtr& type) {
    const auto* row = static_cast<const NQumir::NAst::TStructType*>(type);
    return row && std::ranges::any_of(row->Fields, [](const auto& field) {
        return IsDictStringType(field.second);
    });
}

// The stages that read DictString columns: the others take dense strings.
bool ReadsCodes(EExecPlanNodeKind kind) {
    switch (kind) {
        case EExecPlanNodeKind::Filter:
        case EExecPlanNodeKind::Project:
        case EExecPlanNodeKind::Limit:
        case EExecPlanNodeKind::RuntimeFilter:
        case EExecPlanNodeKind::Aggregate:
        case EExecPlanNodeKind::DictDecode:
            return true;
        default:
            return false;
    }
}

void ExpectStringReadersGetStrings(const TExecPlan& plan, std::string_view sql) {
    for (const auto& node : plan.Nodes) {
        if (ReadsCodes(node.Kind)) {
            continue;
        }
        for (const auto input : node.Inputs) {
            EXPECT_FALSE(HasDictString(plan.Nodes[input].OutputType))
                << ExecPlanNodeKindName(node.Kind) << " reads codes in " << sql;
        }
    }
    EXPECT_FALSE(HasDictString(plan.Nodes[plan.Root].OutputType)) << sql;
}

const TExecPlanNode& OnlyNode(const TExecPlan& plan, EExecPlanNodeKind kind) {
    const auto node = std::ranges::find(plan.Nodes, kind, &TExecPlanNode::Kind);
    EXPECT_NE(node, plan.Nodes.end());
    return *node;
}

// Scans of every string column as codes: t (s, k) and u (k, v).
struct TDictionaryTables {
    TDictionaryMockSource T{{"s", "k"}, {}, {TestTypes().Make<NQumir::NAst::TStringType>()}};
    TDictionaryMockSource U{{"k", "v"}, {}, {TestTypes().MakeInteger(), TestTypes().Make<NQumir::NAst::TStringType>()}};
    std::unordered_map<std::string, ITable*> Sources{{"t", &T}, {"u", &U}};

    TBuiltPlan Plan(std::string_view sql, NScheduler::TSettings settings) const {
        return Lower(sql, Sources, std::move(settings));
    }
};

// A column the filter reads and the plan then drops is never decoded.
TEST(ExecPlanBuilder, DictionaryCodesOfDroppedColumnsAreNeverDecoded) {
    TDictionaryTables tables;
    for (const auto& settings : {SingleSettings(), MultiSettings()}) {
        auto plan = tables.Plan("SELECT k FROM t WHERE s = 'x'", settings);
        EXPECT_EQ(CountKind(plan.Exec, EExecPlanNodeKind::DictDecode), 0u);
        EXPECT_TRUE(HasDictString(OnlyNode(plan.Exec, EExecPlanNodeKind::Source).OutputType));
        ExpectStringReadersGetStrings(plan.Exec, "dropped");
        ExpectKernelBindings(plan);
    }
}

// The codes pass the filter and are decoded for the sink, not right after the scan.
TEST(ExecPlanBuilder, DictionaryCodesAreDecodedAfterTheFilter) {
    using namespace NQumir::NAst;
    TDictionaryTables tables;
    auto plan = tables.Plan("SELECT s, k FROM t WHERE k > 1", MultiSettings());
    ASSERT_EQ(CountKind(plan.Exec, EExecPlanNodeKind::DictDecode), 1u);
    const auto& decode = OnlyNode(plan.Exec, EExecPlanNodeKind::DictDecode);
    ASSERT_EQ(decode.Inputs.size(), 1u);
    const auto& input = plan.Exec.Nodes[decode.Inputs[0]];
    EXPECT_NE(input.Kind, EExecPlanNodeKind::Source);
    EXPECT_TRUE(HasDictString(input.OutputType));
    const auto& decoded = static_cast<const TStructType*>(decode.OutputType)->Fields;
    ASSERT_EQ(decoded.size(), 2u);
    EXPECT_TRUE(TMaybeType<TStringType>(UnwrapNullableType(decoded[0].second)));
    EXPECT_TRUE(HasDictString(OnlyNode(plan.Exec, EExecPlanNodeKind::Source).OutputType));
    ExpectKernelBindings(plan);
}

// A scan whose rows go to a string reader with every row reads strings: codes decoded
// in full would only cost more.
TEST(ExecPlanBuilder, DictionaryScanOfAStringReaderReadsStrings) {
    TDictionaryTables tables;
    for (const auto* sql : {"SELECT s, k FROM t", "SELECT s, k FROM t ORDER BY s"}) {
        auto plan = tables.Plan(sql, MultiSettings());
        EXPECT_EQ(CountKind(plan.Exec, EExecPlanNodeKind::DictDecode), 0u) << sql;
        EXPECT_FALSE(HasDictString(OnlyNode(plan.Exec, EExecPlanNodeKind::Source).OutputType)) << sql;
    }
}

// An aggregate on a one-to-one input groups by the codes and has the scan hash the entries.
TEST(ExecPlanBuilder, DictionaryCodesReachTheAggregateWithTheirHashes) {
    TDictionaryTables tables;
    const auto* sql = "SELECT s, count(*) AS c, min(s) AS lo FROM t WHERE k > 1 GROUP BY s";
    auto plan = tables.Plan(sql, SingleSettings());
    EXPECT_EQ(CountKind(plan.Exec, EExecPlanNodeKind::DictDecode), 0u);
    const auto& aggregate = OnlyNode(plan.Exec, EExecPlanNodeKind::Aggregate);
    EXPECT_TRUE(HasDictString(plan.Exec.Nodes[aggregate.Inputs[0]].OutputType));
    ExpectStringReadersGetStrings(plan.Exec, sql);
    ExpectKernelBindings(plan);

    auto logical = BuildSqlPlan(sql, tables.Sources);
    auto settings = SingleSettings();
    auto lowered = NScheduler::LowerPlanToGraph(logical, SharedTestTypes(), settings, nullptr, TestAnnotation());
    std::vector<TDictionaryColumn> columns;
    for (const auto& record : lowered.NodeSpecs) {
        if (const auto* scan = record ? std::get_if<NScheduler::TParquetScanNode>(&record->Body) : nullptr) {
            columns.insert(columns.end(), scan->DictionaryColumns.begin(), scan->DictionaryColumns.end());
        }
    }
    ASSERT_EQ(columns.size(), 1u);
    EXPECT_EQ(columns[0].Name, "s");
    EXPECT_TRUE(columns[0].Interned);
}

// Joins, sorts, windows, unions, CTEs, shuffles and the sink take strings, whatever
// the stages before them read.
TEST(ExecPlanBuilder, DictionaryCodesAreDecodedBeforeEveryStringReader) {
    TDictionaryTables tables;
    const char* queries[] = {
        "SELECT t.s, u.v FROM t JOIN u ON t.k = u.k WHERE t.k > 1 AND u.k > 1",
        "SELECT t.k FROM t JOIN u ON t.s = u.v WHERE t.k > 1",
        "SELECT s, k FROM t WHERE k > 1 ORDER BY s",
        "SELECT s, k FROM t WHERE k > 1 ORDER BY s LIMIT 3",
        "SELECT s FROM t WHERE k > 1 LIMIT 5",
        "SELECT s, rank() OVER (PARTITION BY s ORDER BY k) AS r FROM t WHERE k > 1",
        "SELECT s FROM t WHERE k > 1 UNION ALL SELECT v FROM u WHERE k > 1",
        "WITH c AS (SELECT s, k FROM t WHERE k > 1) SELECT a.s, b.k FROM c a JOIN c b ON a.k = b.k",
        "SELECT k, min(s) AS lo, max(s) AS hi, count(DISTINCT s) AS n FROM t WHERE k > 1 GROUP BY k",
        "SELECT s, sum(k) AS total FROM t WHERE k > 1 GROUP BY s",
        "SELECT s, k FROM t WHERE k > 1 AND s IN (SELECT v FROM u WHERE k > 2)",
    };
    for (const auto* sql : queries) {
        for (const auto& settings : {SingleSettings(), MultiSettings()}) {
            auto plan = tables.Plan(sql, settings);
            ExpectStringReadersGetStrings(plan.Exec, sql);
            ExpectKernelBindings(plan);
        }
    }
}

TEST(ExecPlanBuilder, DictionaryStringsOffReadStrings) {
    TDictionaryTables tables;
    auto settings = MultiSettings();
    settings.Scan.DictionaryStrings = false;
    auto plan = Lower("SELECT s, k FROM t WHERE k > 1", tables.Sources, settings);
    EXPECT_EQ(CountKind(plan.Exec, EExecPlanNodeKind::DictDecode), 0u);
    for (const auto& node : plan.Exec.Nodes) {
        EXPECT_FALSE(HasDictString(node.OutputType));
    }
}

TEST(ExecPlanBuilder, CostedRuntimeFilterIsPlacedBeforeLowering) {
    TStatsSplitMockSource large(1'000'000, 1'000'000);
    TStatsSplitMockSource small(100'000, 10'000);
    const std::unordered_map<std::string, ITable*> sources{
        {"l", &large}, {"r", &small},
    };
    auto plan = BuildSqlPlan(
        "SELECT l.k FROM l JOIN r ON l.k = r.k", sources);
    auto* join = FindJoin(plan);
    ASSERT_NE(join, nullptr);
    ASSERT_TRUE(join->RuntimeFilter());
    EXPECT_EQ(join->RuntimeFilter()->BuildSide, EJoinFilterSide::Right);
    auto probe = TMaybeOp<TSourceOperator>(join->Left());
    ASSERT_TRUE(probe);
    ASSERT_EQ(probe.Cast()->RuntimeFilterUses.size(), 1u);
    EXPECT_EQ(probe.Cast()->RuntimeFilterUses[0].Id,
        join->RuntimeFilter()->Id);
}

TEST(ExecPlanBuilder, LowererUsesInjectedRuntimeFilterBindings) {
    TSplitMockSource left({"k"});
    TSplitMockSource right({"k"});
    const std::unordered_map<std::string, ITable*> sources{
        {"l", &left},
        {"r", &right},
    };
    auto plan = BuildSqlPlan(
        "SELECT l.k FROM l JOIN r ON l.k = r.k", sources);
    auto* join = FindJoin(plan);
    ASSERT_NE(join, nullptr);
    join->MutableRuntimeFilter() = TRuntimeFilterSpec{
        .Id = 17, .BuildSide = EJoinFilterSide::Right};

    PlaceRuntimeFilterConsumers(plan);
    std::stringstream printed;
    PrintPlanTree(printed, plan);
    EXPECT_NE(printed.str().find("source l AS l use-filter 17 keys=[l.k]"),
        std::string::npos);

    auto bindings = std::make_shared<TRecordingFilterBindingFactory>();
    auto lowered = NScheduler::LowerPlanToGraph(plan, SharedTestTypes(), MultiSettings(), nullptr, TestAnnotation(), bindings);
    ASSERT_TRUE(lowered.Graph);
    EXPECT_EQ(bindings->Created,
        (std::vector<std::pair<uint32_t, size_t>>{{17, 4}}));
    // The scan lanes of l probe the filter: no filter tasks.
    size_t probingScans = 0;
    for (const auto& node : lowered.Graph->Nodes()) {
        EXPECT_NE(node->DebugKind, "runtime-filter");
        if (const auto* scan = dynamic_cast<NScheduler::TSourceTask*>(node->Task); scan && scan->Filter()) {
            ++probingScans;
        }
    }
    EXPECT_EQ(probingScans, 4u);
    size_t dependencies = 0;
    for (const auto& edge : lowered.Graph->Edges()) {
        if (edge->Kind == NScheduler::ETaskEdgeKind::Dependency) {
            ++dependencies;
            EXPECT_EQ(edge->Dst->DebugKind, "source");
        }
    }
    EXPECT_EQ(dependencies, 16u);
    // The build lanes publish into the table entry the filter tasks probe.
    ASSERT_EQ(lowered.RuntimeFilterBindings.size(), 1u);
    EXPECT_EQ(lowered.RuntimeFilterBindings[0].Id, 17u);
    EXPECT_EQ(lowered.RuntimeFilterBindings[0].ProducerCount, 4u);
    const auto& nodes = lowered.Graph->Nodes();
    ASSERT_EQ(lowered.NodeSpecs.size(), nodes.size());
    size_t buildLanes = 0;
    for (size_t i = 0; i < nodes.size(); ++i) {
        const auto& record = lowered.NodeSpecs[i];
        ASSERT_TRUE(record.has_value()) << nodes[i]->DebugKind;
        if (const auto* build = std::get_if<NScheduler::TRuntimeFilterBuildNode>(&record->Body)) {
            ++buildLanes;
            EXPECT_EQ(build->Filter, 0u);
            // The right side builds.
            EXPECT_EQ(build->Hash.Entry, 1u);
        } else if (const auto* scan = std::get_if<NScheduler::TParquetScanNode>(&record->Body);
            scan && !scan->Probes.empty())
        {
            ASSERT_EQ(scan->Probes.size(), 1u);
            EXPECT_EQ(scan->Probes[0].Filter, 0u);
        }
    }
    EXPECT_EQ(buildLanes, 4u);
    auto exec = BuildExecPlan(lowered);
    ASSERT_TRUE(exec.has_value()) << exec.error();
    EXPECT_EQ(CountKind(*exec, EExecPlanNodeKind::RuntimeFilter), 0u);
}

// A filter can also stand outside the probe side of its join. Its hashes do not go on there:
// the join that reads the rows would take them for those of its own key.
TEST(ExecPlanBuilder, ScanKeepsOnlyTheHashesOfTheNextJoin) {
    TSplitMockSource l({"lk", "lv"}), r({"rk"}), a({"av"}), b({"bv"});
    const std::unordered_map<std::string, ITable*> sources{
        {"l", &l}, {"r", &r}, {"a", &a}, {"b", &b},
    };
    auto plan = BuildSqlPlan(
        "SELECT lk FROM l JOIN r ON lk = rk JOIN (SELECT av FROM a JOIN b ON av = bv) x ON lv = av", sources);
    auto* top = FindJoin(plan);
    ASSERT_NE(top, nullptr);
    auto* next = FindJoin(top->Left());
    auto* other = FindJoin(top->Right());
    ASSERT_TRUE(next && other);
    next->MutableRuntimeFilter() = TRuntimeFilterSpec{.Id = 17, .BuildSide = EJoinFilterSide::Right};
    other->MutableRuntimeFilter() = TRuntimeFilterSpec{.Id = 18, .BuildSide = EJoinFilterSide::Right};
    next->Left()->RuntimeFilterUses = {{.Id = 17, .ProbeKeys = {"l.lk"}}, {.Id = 18, .ProbeKeys = {"l.lv"}}};
    other->Left()->RuntimeFilterUses = {{.Id = 18, .ProbeKeys = {"a.av"}}};

    const auto lowered = NScheduler::LowerPlanToGraph(plan, SharedTestTypes(), MultiSettings(), nullptr, TestAnnotation());
    size_t lanes = 0;
    for (const auto& record : lowered.NodeSpecs) {
        const auto* scan = record ? std::get_if<NScheduler::TParquetScanNode>(&record->Body) : nullptr;
        if (scan && scan->Probes.size() == 2) {
            ++lanes;
            EXPECT_TRUE(scan->Probes[0].KeepHash);
            EXPECT_FALSE(scan->Probes[1].KeepHash);
        }
    }
    EXPECT_EQ(lanes, 4u);
}

TEST(ExecPlanBuilder, RuntimeFilterStaysAfterOneSharedCteReader) {
    TSplitMockSource source({"k", "v"});
    const std::unordered_map<std::string, ITable*> sources{{"t", &source}};
    constexpr std::string_view sql =
        "WITH x AS (SELECT k, v FROM t) "
        "SELECT p.k FROM x p JOIN x q ON p.k = q.k";
    auto plan = BuildSqlPlan(sql, sources);
    auto* join = FindJoin(plan);
    ASSERT_NE(join, nullptr);
    join->MutableRuntimeFilter() = TRuntimeFilterSpec{
        .Id = 23, .BuildSide = EJoinFilterSide::Right};
    PlaceRuntimeFilterConsumers(plan);
    ASSERT_EQ(join->Left()->Inputs().size(), 1u);
    ASSERT_EQ(join->Right()->Inputs().size(), 1u);
    auto left = TMaybeOp<TCteConsumer>(join->Left()->Inputs()[0]);
    auto right = TMaybeOp<TCteConsumer>(join->Right()->Inputs()[0]);
    ASSERT_TRUE(left);
    ASSERT_TRUE(right);
    ASSERT_EQ(left.Cast()->Materialization(), right.Cast()->Materialization());
    ASSERT_EQ(left.Cast()->RuntimeFilterUses.size(), 1u);
    EXPECT_TRUE(right.Cast()->RuntimeFilterUses.empty());
    EXPECT_FALSE(HasRuntimeFilterUse(left.Cast()->Materialization()->Plan));

    auto lowered = NScheduler::LowerPlanToGraph(plan, SharedTestTypes(), MultiSettings(), nullptr, TestAnnotation());
    size_t dependencyCount = 0;
    for (const auto& edge : lowered.Graph->Edges()) {
        if (edge->Kind == NScheduler::ETaskEdgeKind::Dependency) {
            ++dependencyCount;
            EXPECT_EQ(edge->Dst->DebugKind, "runtime-filter");
        }
    }
    EXPECT_GT(dependencyCount, 0u);

    auto exec = BuildExecPlan(lowered);
    ASSERT_TRUE(exec.has_value()) << exec.error();
    EXPECT_EQ(CountKind(*exec, EExecPlanNodeKind::CteProducer), 1u);
    EXPECT_EQ(CountKind(*exec, EExecPlanNodeKind::CteConsumer), 2u);
    ASSERT_EQ(CountKind(*exec, EExecPlanNodeKind::RuntimeFilter), 1u);
    const auto filterNode = std::ranges::find_if(exec->Nodes,
        [](const auto& node) {
            return node.Kind == EExecPlanNodeKind::RuntimeFilter;
        });
    ASSERT_TRUE(filterNode->RuntimeFilterUse);
    EXPECT_EQ(filterNode->RuntimeFilterUse->Id, 23u);
    EXPECT_EQ(filterNode->RuntimeFilterUse->ProbeKeys,
        (std::vector<std::string>{"k"}));
    ASSERT_EQ(filterNode->Inputs.size(), 1u);
    EXPECT_EQ(exec->Nodes[filterNode->Inputs[0]].Kind,
        EExecPlanNodeKind::CteConsumer);
}

TEST(ExecPlanBuilder, RuntimeFiltersShareTheQueryJit) {
    TSplitMockSource left({"k"}), right({"k"}), third({"k"});
    const std::unordered_map<std::string, ITable*> sources{
        {"l", &left}, {"r", &right}, {"t", &third},
    };
    auto plan = BuildSqlPlan(
        "SELECT l.k FROM l JOIN r ON l.k = r.k JOIN t ON l.k = t.k", sources);
    auto* outer = FindJoin(plan);
    ASSERT_NE(outer, nullptr);
    auto* inner = FindJoin(outer->Left());
    ASSERT_NE(inner, nullptr);
    inner->MutableRuntimeFilter() = TRuntimeFilterSpec{
        .Id = 1, .BuildSide = EJoinFilterSide::Right};
    outer->MutableRuntimeFilter() = TRuntimeFilterSpec{
        .Id = 2, .BuildSide = EJoinFilterSide::Right};

    auto first = NScheduler::LowerPlanToGraph(plan, SharedTestTypes(), MultiSettings(), nullptr, TestAnnotation());
    auto second = NScheduler::LowerPlanToGraph(plan, SharedTestTypes(), MultiSettings(), nullptr, TestAnnotation());
    ASSERT_EQ(first.RuntimeFilters.size(), 2u);
    EXPECT_EQ(std::ranges::count(first.Kernels, "runtime-filter",
        &TGeneratedKernel::Name), 1);
    auto filter = std::ranges::find(first.Kernels, "runtime-filter",
        &TGeneratedKernel::Name);
    auto secondFilter = std::ranges::find(second.Kernels, "runtime-filter",
        &TGeneratedKernel::Name);
    ASSERT_NE(filter, first.Kernels.end());
    ASSERT_NE(secondFilter, second.Kernels.end());
    ASSERT_TRUE(filter->RuntimeContext);
    EXPECT_NE(filter->RuntimeContext, secondFilter->RuntimeContext);
    EXPECT_FALSE(filter->Slot->Runner);

    FinalizeKernels(first.Kernels, SharedTestTypes(), first.Annotation, EKernelBackend::Llvm);
    ASSERT_TRUE(filter->Slot->Runner);
    for (const auto& kernel : first.Kernels) {
        EXPECT_EQ(kernel.Slot->Runner, filter->Slot->Runner);
    }
}

TEST(ExecPlanBuilder, RejectsDuplicateRuntimeFilterProducerIds) {
    TSplitMockSource left({"k"}), right({"k"}), third({"k"});
    const std::unordered_map<std::string, ITable*> sources{
        {"l", &left}, {"r", &right}, {"t", &third},
    };
    auto plan = BuildSqlPlan(
        "SELECT l.k FROM l JOIN r ON l.k = r.k JOIN t ON l.k = t.k", sources);
    auto* outer = FindJoin(plan);
    ASSERT_NE(outer, nullptr);
    auto* inner = FindJoin(outer->Left());
    ASSERT_NE(inner, nullptr);
    inner->MutableRuntimeFilter() = TRuntimeFilterSpec{
        .Id = 7, .BuildSide = EJoinFilterSide::Right};
    outer->MutableRuntimeFilter() = TRuntimeFilterSpec{
        .Id = 7, .BuildSide = EJoinFilterSide::Right};
    EXPECT_THROW(NScheduler::LowerPlanToGraph(plan, SharedTestTypes(), SingleSettings(), nullptr, TestAnnotation()),
        std::logic_error);
}

TEST(ExecPlanBuilder, SingleAndMultiCollapseUnionLanes) {
    TSplitMockSource left({"k"});
    TSplitMockSource right({"k"});
    const std::unordered_map<std::string, ITable*> sources{
        {"l", &left},
        {"r", &right},
    };
    constexpr std::string_view sql =
        "SELECT k FROM l UNION ALL SELECT k FROM r";

    auto single = Lower(sql, sources, SingleSettings());
    auto multi = Lower(sql, sources, MultiSettings());

    EXPECT_GT(multi.PhysicalTasks, single.PhysicalTasks);
    ExpectSameSemanticPlan(single.Exec, multi.Exec);
    ExpectKernelBindings(single);
    ExpectKernelBindings(multi);
    ASSERT_EQ(CountKind(single.Exec, EExecPlanNodeKind::UnionAll), 1u);
    const auto& root = single.Exec.Nodes[single.Exec.Root];
    EXPECT_EQ(root.Kind, EExecPlanNodeKind::UnionAll);
    EXPECT_EQ(root.StageId, InvalidExecStageId);
    EXPECT_EQ(root.Inputs.size(), 2u);
}

TEST(ExecPlanBuilder, CrossJoinResidualPreservesBothInputSchemas) {
    TSplitMockSource left({"lv"});
    TSplitMockSource right({"rv"});
    const std::unordered_map<std::string, ITable*> sources{
        {"l", &left}, {"r", &right},
    };
    constexpr std::string_view sql =
        "SELECT r.rv, count(*) AS n, sum(l.lv) AS total "
        "FROM l, r WHERE r.rv > l.lv GROUP BY r.rv";

    auto single = Lower(sql, sources, SingleSettings());
    auto multi = Lower(sql, sources, MultiSettings());

    EXPECT_GT(multi.PhysicalTasks, single.PhysicalTasks);
    ExpectKernelBindings(single);
    ExpectKernelBindings(multi);
    for (const auto* built : {&single, &multi}) {
        EXPECT_EQ(CountKind(built->Exec, EExecPlanNodeKind::CrossJoin), 1u);
        EXPECT_EQ(CountKind(built->Exec, EExecPlanNodeKind::CrossResidualFilter), 1u);
        const auto residual = std::ranges::find_if(
            built->Exec.Nodes, [](const auto& node) {
                return node.Kind == EExecPlanNodeKind::CrossResidualFilter;
            });
        ASSERT_NE(residual, built->Exec.Nodes.end());
        auto output = NQumir::NAst::TMaybeType<NQumir::NAst::TStructType>(
            residual->OutputType);
        ASSERT_TRUE(output);
        EXPECT_TRUE(FieldType(output.Cast(), "l.lv"));
        EXPECT_TRUE(FieldType(output.Cast(), "r.rv"));
    }
}

TEST(ExecPlanBuilder, LoweringRecordsSpecsForSupportedNodeKinds) {
    TSplitMockSource left({"lv"});
    TSplitMockSource right({"rv"});
    const std::unordered_map<std::string, ITable*> sources{
        {"l", &left}, {"r", &right},
    };
    auto plan = BuildSqlPlan(
        "SELECT r.rv, count(*) AS n FROM l, r WHERE r.rv > l.lv GROUP BY r.rv", sources);
    auto lowered = NScheduler::LowerPlanToGraph(plan, SharedTestTypes(), MultiSettings(), nullptr, TestAnnotation());
    TCollectSink sink;
    NScheduler::AttachSink(lowered, sink);

    const auto& nodes = lowered.Graph->Nodes();
    ASSERT_EQ(lowered.NodeSpecs.size(), nodes.size());
    size_t forwards = 0;
    std::vector<uint32_t> expectedMissing;
    for (size_t i = 0; i < nodes.size(); ++i) {
        const auto& record = lowered.NodeSpecs[i];
        const auto& kind = nodes[i]->DebugKind;
        const bool isForward = kind == "broadcast";
        const bool recorded = isForward || kind == "source" || kind == "sink" || kind == "filter"
            || kind == "project" || kind == "aggregate" || kind == "hash-shuffle" || kind == "join";
        ASSERT_EQ(record.has_value(), recorded) << kind;
        if (!record) {
            expectedMissing.push_back(static_cast<uint32_t>(i));
            continue;
        }
        EXPECT_EQ(record->DebugKind, nodes[i]->DebugKind);
        EXPECT_EQ(record->TaskGroupId, nodes[i]->TaskGroupId);
        EXPECT_EQ(
            isForward,
            std::holds_alternative<NScheduler::TForwardNode>(record->Body));
        forwards += isForward;
    }
    EXPECT_GT(forwards, 0u);

    std::vector<uint32_t> missing;
    EXPECT_EQ(
        NScheduler::ExtractLoweredGraphSpec(lowered, &missing).has_value(),
        expectedMissing.empty());
    EXPECT_EQ(missing, expectedMissing);
}

// Runs a graph into a CSV sink and returns the rows, sorted unless `ordered`.
std::vector<std::string> RunCsv(
    NScheduler::TTaskGraph& graph, const std::ostringstream& out, const NScheduler::TSettings& settings,
    bool ordered)
{
    NScheduler::TSchedulerExecutor executor(Unwrap(graph.Seal()), settings, TestWorkerPool());
    Unwrap(executor.Run());
    std::vector<std::string> rows;
    std::istringstream lines(out.str());
    for (std::string line; std::getline(lines, line);) {
        rows.push_back(std::move(line));
    }
    if (!ordered) {
        std::ranges::sort(rows);
    }
    return rows;
}

// A graph spec with the names of its kernels.
struct TNamedGraphSpec : NScheduler::TGraphSpec {
    std::vector<std::string> Kernels;
};

// Lowers `sql` over decimals.parquet, serializes the graph spec, runs the
// original graph, then destroys the plan, the source and the lowered graph.
// Only the bytes and the kernel slots survive, and the rebuilt graph must give
// the same rows on both schedulers (in the same order when `ordered`). The
// rebuilt graphs create their runtime filters through `filterBindings`;
// `prepare` may change the plan before lowering.
std::vector<std::string> ExpectQueryFromSpec(
    const std::string& sql, const NScheduler::TSettings& settings, bool ordered,
    const std::function<void(const TNamedGraphSpec&)>& checkSpec,
    TPlanPassOptions passes = {.EnableCbo = false},
    std::shared_ptr<IRuntimeFilterBindingFactory> filterBindings = nullptr,
    const std::function<void(const TOperatorPtr&)>& prepare = {})
{
    auto source = std::make_unique<TParquetFile>(
        QDB_TEST_DATA_DIR "/regtest/cases/decimal_parquet/tables/decimals.parquet");
    const std::unordered_map<std::string, ITable*> sources{{"t", source.get()}};
    auto plan = BuildSqlPlan(sql, sources, std::move(passes));
    if (prepare) {
        prepare(plan);
    }
    auto lowered = std::make_unique<NScheduler::TLoweredPlan>(
        NScheduler::LowerPlanToGraph(plan, SharedTestTypes(), settings, nullptr, TestAnnotation()));

    // The schema's column names point into the output type.
    const auto outputType = lowered->OutputType;
    const auto& fields = static_cast<const NQumir::NAst::TStructType&>(*outputType).Fields;
    std::vector<TColumnSchema> columns;
    for (const auto& [name, type] : fields) {
        columns.push_back({.Name = name, .Type = type});
    }
    const TSchema schema{columns};
    std::ostringstream originalOut;
    TCsvSink original(schema, originalOut);
    NScheduler::AttachSink(*lowered, original);

    std::vector<uint32_t> missing;
    const auto spec = NScheduler::ExtractLoweredGraphSpec(*lowered, &missing);
    EXPECT_TRUE(spec) << missing.size() << " nodes have no record";
    if (!spec) {
        return {};
    }
    TNamedGraphSpec named{*spec};
    for (const auto& kernel : lowered->Kernels) {
        named.Kernels.push_back(kernel.Name);
    }
    checkSpec(named);
    // A remote sink may replace any consumer, so connections name their rows;
    // the CTE lanes carry none.
    for (const auto& connection : spec->Connections) {
        const bool untyped = connection.DebugName == "cte-written" || connection.DebugName == "cte-completion";
        EXPECT_EQ(connection.RowLayouts.empty(), untyped) << connection.DebugName;
    }
    const auto bytes = NScheduler::SerializeGraphSpec(*spec);
    const auto decoded = NScheduler::DeserializeGraphSpec(bytes);
    EXPECT_EQ(NScheduler::SerializeGraphSpec(decoded), bytes);

    FinalizeKernels(lowered->Kernels, SharedTestTypes(), lowered->Annotation, settings.Kernel.Backend);
    std::vector<std::shared_ptr<TKernelSlot>> slots;
    for (const auto& kernel : lowered->Kernels) {
        slots.push_back(kernel.Slot);
    }
    const auto expected = RunCsv(*lowered->Graph, originalOut, settings, ordered);

    lowered.reset();
    plan = nullptr;
    source.reset();

    for (const auto& runSettings : {MultiSettings(), SingleSettings()}) {
        std::ostringstream rebuiltOut;
        TCsvSink rebuilt(schema, rebuiltOut);
        auto graph = NScheduler::MaterializeGraph(decoded, &rebuilt, slots, filterBindings);
        const auto got = RunCsv(*graph, rebuiltOut, runSettings, ordered);
        EXPECT_EQ(got, expected);
    }
    return expected;
}

template <class TNode>
size_t CountNodes(const NScheduler::TGraphSpec& spec)
{
    return std::ranges::count_if(spec.Nodes, [](const auto& node) {
        return std::holds_alternative<TNode>(node.Body);
    });
}

size_t CountKind(const NScheduler::TGraphSpec& spec, std::string_view kind)
{
    return std::ranges::count(spec.Nodes, kind, &NScheduler::TNodeSpec::DebugKind);
}

// The tasks that run the kernel `name` on rows of other tasks.
size_t CountKernelTasks(const TNamedGraphSpec& spec, std::string_view name)
{
    return std::ranges::count_if(spec.Nodes, [&](const auto& node) {
        const auto* kernel = std::get_if<NScheduler::TKernelNode>(&node.Body);
        return kernel && spec.Kernels[kernel->Kernel.Index] == name;
    });
}

// Whether a task ends in an aggregate, a partial one or not.
bool IsAggregate(const NScheduler::TNodeSpec& node, bool partial = false)
{
    return node.DebugKind == "aggregate" && node.DebugLabel.contains("aggregate partial") == partial;
}

size_t CountAggregates(const NScheduler::TGraphSpec& spec, bool partial = false)
{
    return std::ranges::count_if(spec.Nodes, [&](const auto& node) {
        return IsAggregate(node, partial);
    });
}

std::vector<std::string> ExpectScanFilterProjectFromSpec(std::string_view where)
{
    return ExpectQueryFromSpec(
        "SELECT id, d15 + d15 AS twice, REGEXP_REPLACE(s, '-[a-z]+$', '') AS item "
        "FROM t WHERE " + std::string(where),
        MultiSettings(), false, [](const NScheduler::TGraphSpec& spec) {
            EXPECT_GT(CountNodes<NScheduler::TParquetScanNode>(spec), 0u);
            EXPECT_EQ(spec.Regexes.size(), 1u);
        });
}

TEST(ExecPlanBuilder, ScanFilterProjectGraphRunsFromItsSerializedSpec) {
    const auto rows = ExpectScanFilterProjectFromSpec("d9 > 100 AND id % 3 <> 0");
    EXPECT_GT(rows.size(), 50u);
}

// The filter is the only regex user, so its task keeps the regex handles alive.
TEST(ExecPlanBuilder, RegexFilterGraphRunsFromItsSerializedSpec) {
    const auto rows = ExpectQueryFromSpec(
        "SELECT id FROM t WHERE REGEXP_REPLACE(s, '-[a-z]+$', '') LIKE 'item-1%'",
        MultiSettings(), false, [](const NScheduler::TGraphSpec& spec) {
            EXPECT_EQ(spec.Regexes.size(), 1u);
        });
    EXPECT_EQ(rows.size(), 112u);
}

TEST(ExecPlanBuilder, ProvenEmptyScanGraphRunsFromItsSerializedSpec) {
    // Every row group is pruned, so the scans carry an empty row group list.
    const auto rows = ExpectScanFilterProjectFromSpec("id > 1000");
    EXPECT_LE(rows.size(), 1u);
}

TEST(ExecPlanBuilder, SortGraphRunsFromItsSerializedSpec) {
    const auto rows = ExpectQueryFromSpec(
        "SELECT id, d9 FROM t ORDER BY id DESC", SingleSettings(), true,
        [](const NScheduler::TGraphSpec& spec) {
            EXPECT_EQ(CountKind(spec, "sort"), 1u);
            EXPECT_EQ(CountNodes<NScheduler::TSortMergeNode>(spec), 0u);
        });
    EXPECT_GT(rows.size(), 100u);
}

TEST(ExecPlanBuilder, TopSortGraphRunsFromItsSerializedSpec) {
    const auto rows = ExpectQueryFromSpec(
        "SELECT id, d9 FROM t ORDER BY id LIMIT 7", SingleSettings(), true,
        [](const NScheduler::TGraphSpec& spec) {
            ASSERT_EQ(CountKind(spec, "top-sort"), 1u);
            for (const auto& node : spec.Nodes) {
                if (node.DebugKind == "top-sort") {
                    // The first word is the rows a top-sort keeps.
                    EXPECT_EQ(std::get<NScheduler::TKernelNode>(node.Body).Kernel.Words.at(0), 7);
                }
            }
        });
    EXPECT_EQ(rows.size(), 8u);
}

TEST(ExecPlanBuilder, ParallelSortMergeGraphRunsFromItsSerializedSpec) {
    const auto rows = ExpectQueryFromSpec(
        "SELECT id, d9 FROM t ORDER BY d9, id", MultiSettings(), true,
        [](const NScheduler::TGraphSpec& spec) {
            EXPECT_GT(CountKind(spec, "sort"), 1u);
            ASSERT_EQ(CountNodes<NScheduler::TSortMergeNode>(spec), 1u);
            for (const auto& node : spec.Nodes) {
                if (const auto* merge = std::get_if<NScheduler::TSortMergeNode>(&node.Body)) {
                    EXPECT_EQ(merge->In.size(), CountKind(spec, "sort"));
                }
            }
        });
    EXPECT_GT(rows.size(), 100u);
}

TEST(ExecPlanBuilder, WindowGraphRunsFromItsSerializedSpec) {
    const auto rows = ExpectQueryFromSpec(
        "SELECT id, rank() OVER (ORDER BY id DESC) AS rn FROM t", MultiSettings(), false,
        [](const NScheduler::TGraphSpec& spec) {
            EXPECT_EQ(CountKind(spec, "window"), 1u);
        });
    EXPECT_GT(rows.size(), 100u);
}

NScheduler::TSettings WindowRangeSettings(NScheduler::EWindowRangeMode mode)
{
    auto settings = MultiSettings();
    settings.Window.RangePartition = mode;
    return settings;
}

TEST(ExecPlanBuilder, RangeWindowGraphRunsFromItsSerializedSpec) {
    const std::string sql =
        "SELECT id, rank() OVER (PARTITION BY id % 3 ORDER BY d9 DESC, id) AS r FROM t";
    auto ranges = ExpectQueryFromSpec(
        sql, WindowRangeSettings(NScheduler::EWindowRangeMode::On), false,
        [](const NScheduler::TGraphSpec& spec) {
            const size_t lanes = CountNodes<NScheduler::TWindowSampleNode>(spec);
            EXPECT_GT(lanes, 1u);
            EXPECT_EQ(CountNodes<NScheduler::TWindowRouteNode>(spec), lanes);
            const size_t windows = CountKind(spec, "window");
            EXPECT_EQ(windows, 2u);
            for (const auto& node : spec.Nodes) {
                if (const auto* route = std::get_if<NScheduler::TWindowRouteNode>(&node.Body)) {
                    EXPECT_EQ(route->Out.size(), 2 * windows);
                }
            }
        });
    auto hash = ExpectQueryFromSpec(
        sql, WindowRangeSettings(NScheduler::EWindowRangeMode::Off), false,
        [](const NScheduler::TGraphSpec& spec) {
            EXPECT_EQ(CountNodes<NScheduler::TWindowSampleNode>(spec), 0u);
        });
    std::ranges::sort(ranges);
    std::ranges::sort(hash);
    EXPECT_EQ(ranges, hash);
}

// A bounded window gets a partial phase, one window task per input lane, only
// before an exchange: none on one lane or on lanes that hold whole partitions (#1181).
TEST(ExecPlanBuilder, BoundedWindowKeepsItsTopKPerLaneOnlyBeforeAnExchange) {
    const std::string partitioned =
        "SELECT id, r FROM (SELECT id, rank() OVER (PARTITION BY id % 4 ORDER BY id DESC) AS r FROM t) x "
        "WHERE r <= 2";
    const std::string global =
        "SELECT id, r FROM (SELECT id, rank() OVER (ORDER BY id DESC) AS r FROM t) x WHERE r <= 2";
    const std::string afterSum =
        "SELECT id, s, r FROM (SELECT id, sum(id) OVER (PARTITION BY id % 4) AS s, "
        "rank() OVER (PARTITION BY id % 4 ORDER BY id DESC) AS r FROM t) x WHERE r <= 2";
    const std::vector<std::string> partitionedRows{
        "248,2", "249,2", "250,2", "251,2", "252,1", "253,1", "254,1", "255,1", "id,r"};
    const std::vector<std::string> globalRows{"254,2", "255,1", "id,r"};
    const auto hash = WindowRangeSettings(NScheduler::EWindowRangeMode::Off);
    const auto ranges = WindowRangeSettings(NScheduler::EWindowRangeMode::On);
    struct TCase {
        std::string Name;
        const std::string& Sql;
        NScheduler::TSettings Settings;
        // Window tasks; MultiSettings has 4 scan lanes and 2 window partitions.
        size_t Windows;
        std::vector<std::string> Rows;
    };
    const std::vector<TCase> cases{
        {"one lane", partitioned, SingleSettings(), 1, partitionedRows},
        {"hash shuffle", partitioned, hash, 4 + 2, partitionedRows},
        {"range route", partitioned, ranges, 4 + 2, partitionedRows},
        {"gather", global, hash, 4 + 1, globalRows},
        // The sum window shuffles into 2 partitions; the rank window runs on their lanes.
        {"lanes of the sum window", afterSum, hash, 2 + 2,
            {"248,8064,2", "249,8128,2", "250,8192,2", "251,8256,2", "252,8064,1", "253,8128,1", "254,8192,1",
                "255,8256,1", "id,s,r"}},
    };
    for (const auto& c : cases) {
        SCOPED_TRACE(c.Name);
        const auto rows = ExpectQueryFromSpec(c.Sql, c.Settings, false, [&](const TNamedGraphSpec& spec) {
            EXPECT_EQ(CountKernelTasks(spec, "window"), c.Windows);
        });
        EXPECT_EQ(rows, c.Rows);
    }
}

TWindowOperator* FindWindow(const TOperatorPtr& node) {
    if (auto window = TMaybeOp<TWindowOperator>(node)) {
        return window.Cast().Get();
    }
    for (const auto& child : node->Inputs()) {
        if (auto* window = FindWindow(child)) {
            return window;
        }
    }
    return nullptr;
}

// The route tasks of the window of `sql` under `settings`; `ndv` sets the NDV
// of every PARTITION BY key in the statistics of the window's input.
size_t WindowRoutes(
    const std::string& sql, const NScheduler::TSettings& settings, std::optional<uint64_t> ndv = std::nullopt)
{
    auto source = std::make_unique<TParquetFile>(
        QDB_TEST_DATA_DIR "/regtest/cases/decimal_parquet/tables/decimals.parquet");
    const std::unordered_map<std::string, ITable*> sources{{"t", source.get()}};
    auto plan = BuildSqlPlan(sql, sources);
    auto* window = FindWindow(plan);
    if (!window || !window->Input()->Stats_) {
        ADD_FAILURE() << "no window with input statistics in " << sql;
        return 0;
    }
    if (ndv) {
        auto stats = std::make_shared<TStats>(*window->Input()->Stats_);
        for (const auto& key : window->PartitionKeys()) {
            auto column = std::make_shared<TStats::TColumnStats>();
            column->Domain = column->Distinct = *ndv;
            stats->ColumnStats[key] = std::move(column);
        }
        window->MutableInput()->Stats_ = std::move(stats);
    }
    auto lowered = NScheduler::LowerPlanToGraph(plan, SharedTestTypes(), settings, nullptr, TestAnnotation());
    const auto spec = NScheduler::ExtractLoweredGraphSpec(lowered, nullptr);
    return spec ? CountNodes<NScheduler::TWindowRouteNode>(*spec) : 0;
}

TEST(ExecPlanBuilder, WindowRangeAutoRule) {
    // 256 input rows over four lanes and two window tasks.
    auto settings = MultiSettings();
    settings.Window.RangeMinRows = 100;
    const std::string global = "SELECT id, rank() OVER (ORDER BY d9) AS r FROM t";
    const std::string partitioned = "SELECT id, rank() OVER (PARTITION BY s ORDER BY d9) AS r FROM t";
    EXPECT_GT(WindowRoutes(global, settings), 0u);
    // Fewer than 16 partitions per task take ranges; many or an unknown count keep hashing.
    EXPECT_GT(WindowRoutes(partitioned, settings, 3), 0u);
    EXPECT_EQ(WindowRoutes(partitioned, settings, 1000), 0u);
    EXPECT_EQ(WindowRoutes(partitioned, settings), 0u);
    settings.Window.RangeMinRows = 1000;
    EXPECT_EQ(WindowRoutes(global, settings), 0u);
    EXPECT_EQ(WindowRoutes(partitioned, settings, 3), 0u);
}

// Scales the estimates of every operator of `plan` to `rows` rows, its
// column NDVs alike, as if the table were that large.
void ScaleEstimates(const TOperatorPtr& plan, uint64_t rows)
{
    if (plan->Stats_ && plan->Stats_->RowCount != 0) {
        auto stats = std::make_shared<TStats>(*plan->Stats_);
        const double scale = static_cast<double>(rows) / static_cast<double>(stats->RowCount);
        stats->RowCount = rows;
        for (auto& [name, column] : stats->ColumnStats) {
            if (column && column->Domain) {
                auto scaled = std::make_shared<TStats::TColumnStats>(*column);
                scaled->Domain = scaled->Distinct = std::min<uint64_t>(rows, static_cast<uint64_t>(static_cast<double>(*column->Domain) * scale));
                column = std::move(scaled);
            }
        }
        plan->Stats_ = std::move(stats);
    }
    for (const auto& input : plan->Inputs()) {
        ScaleEstimates(input, rows);
    }
}

// The partition count of each hash exchange of `spec`, in node order.
std::vector<size_t> ExchangeWidths(const NScheduler::TGraphSpec& spec)
{
    std::vector<size_t> widths;
    std::unordered_set<NScheduler::TTaskGroupId> exchanges;
    for (const auto& node : spec.Nodes) {
        const auto* shuffle = std::get_if<NScheduler::THashShuffleNode>(&node.Body);
        if (shuffle && exchanges.insert(node.TaskGroupId).second) {
            widths.push_back(shuffle->Out.size());
        }
    }
    return widths;
}

TEST(ExecPlanBuilder, ExchangesWidenWithTheEstimatedRows) {
    // Four workers and four scan lanes: an exchange takes min(4, 4 / 2) = 2
    // partitions, and one partition per 2^20 estimated rows up to 4.
    auto settings = MultiSettings();
    settings.HashShuffle.PartitionCount = 0;
    settings.HashShuffle.MaxPartitionCount = 0;
    const std::string joined =
        " FROM (SELECT id % 8 AS k, s FROM t) a JOIN (SELECT id % 8 AS k FROM t WHERE id % 2 = 0) b ON a.k = b.k";
    const std::vector<std::pair<std::string, std::vector<size_t>>> cases{
        {"SELECT id, rank() OVER (PARTITION BY id % 8 ORDER BY d9) AS r FROM t", {4}},
        // The rollup's partial runs on the join's lanes, so the join widens too.
        {"SELECT a.k, a.s, count(*) AS n" + joined + " GROUP BY ROLLUP(a.k, a.s)", {4, 4, 4}},
        // A join under a plain grouped aggregate keeps its lanes.
        {"SELECT a.s, count(*) AS n" + joined + " GROUP BY a.s", {2, 2, 2}},
    };
    for (const auto& [sql, wide] : cases) {
        SCOPED_TRACE(sql);
        auto expectWidths = [](std::vector<size_t> expected) {
            return [expected](const NScheduler::TGraphSpec& spec) {
                EXPECT_EQ(ExchangeWidths(spec), expected);
            };
        };
        const auto narrow = ExpectQueryFromSpec(
            sql, settings, false, expectWidths(std::vector<size_t>(wide.size(), 2)));
        const auto widened = ExpectQueryFromSpec(
            sql, settings, false, expectWidths(wide), {.EnableCbo = false}, nullptr,
            [](const TOperatorPtr& plan) { ScaleEstimates(plan, 100'000'000); });
        EXPECT_EQ(widened, narrow);
    }
}

TEST(ExecPlanBuilder, ParallelTopSortLimitGraphRunsFromItsSerializedSpec) {
    // Local top-sorts, a sort merge, then the final limit.
    const auto rows = ExpectQueryFromSpec(
        "SELECT id, d9 FROM t ORDER BY d9, id LIMIT 7", MultiSettings(), true,
        [](const NScheduler::TGraphSpec& spec) {
            EXPECT_GT(CountKind(spec, "top-sort"), 1u);
            EXPECT_EQ(CountNodes<NScheduler::TSortMergeNode>(spec), 1u);
            ASSERT_EQ(CountNodes<NScheduler::TLimitNode>(spec), 1u);
            for (const auto& node : spec.Nodes) {
                if (const auto* limit = std::get_if<NScheduler::TLimitNode>(&node.Body)) {
                    EXPECT_EQ(limit->Limit, 7);
                    EXPECT_EQ(limit->Offset, 0);
                }
            }
        });
    EXPECT_EQ(rows.size(), 8u);
}

TEST(ExecPlanBuilder, LimitOffsetGraphRunsFromItsSerializedSpec) {
    // One scan lane, so the rows the limit keeps are the same on every run.
    const auto rows = ExpectQueryFromSpec(
        "SELECT id FROM t LIMIT 5 OFFSET 3", SingleSettings(), true,
        [](const NScheduler::TGraphSpec& spec) {
            ASSERT_EQ(CountNodes<NScheduler::TLimitNode>(spec), 2u);
            for (const auto& node : spec.Nodes) {
                if (const auto* limit = std::get_if<NScheduler::TLimitNode>(&node.Body)) {
                    EXPECT_EQ(limit->Limit, limit->Offset == 3 ? std::numeric_limits<int64_t>::max() : 8);
                }
            }
        });
    EXPECT_EQ(rows.size(), 6u);
}

TEST(ExecPlanBuilder, LimitZeroGraphRunsFromItsSerializedSpec) {
    const auto rows = ExpectQueryFromSpec(
        "SELECT id FROM t LIMIT 0", SingleSettings(), true,
        [](const NScheduler::TGraphSpec& spec) {
            EXPECT_EQ(CountNodes<NScheduler::TLimitNode>(spec), 1u);
        });
    EXPECT_LE(rows.size(), 1u);
}

TEST(ExecPlanBuilder, OffsetPastEndGraphRunsFromItsSerializedSpec) {
    const auto rows = ExpectQueryFromSpec(
        "SELECT id FROM t OFFSET 1000000", SingleSettings(), true,
        [](const NScheduler::TGraphSpec& spec) {
            EXPECT_EQ(CountNodes<NScheduler::TLimitNode>(spec), 1u);
        });
    EXPECT_LE(rows.size(), 1u);
}

TEST(ExecPlanBuilder, PartitionedWindowGraphRunsFromItsSerializedSpec) {
    const auto rows = ExpectQueryFromSpec(
        "SELECT id, rank() OVER (PARTITION BY id % 4 ORDER BY id DESC) AS rn FROM t",
        MultiSettings(), false, [](const NScheduler::TGraphSpec& spec) {
            EXPECT_GT(CountNodes<NScheduler::THashShuffleNode>(spec), 0u);
            EXPECT_GT(CountKind(spec, "window"), 1u);
        });
    EXPECT_GT(rows.size(), 100u);
}

TEST(ExecPlanBuilder, LateMaterializeGraphRunsFromItsSerializedSpec) {
    // The wide top-3 fetches its columns by locator after the sort.
    const auto rows = ExpectQueryFromSpec(
        "SELECT id, d9, d15, d18, d38, s FROM t ORDER BY d9, id LIMIT 3", MultiSettings(), true,
        [](const NScheduler::TGraphSpec& spec) {
            ASSERT_EQ(CountNodes<NScheduler::TLateMergeNode>(spec), 1u);
            EXPECT_GT(CountNodes<NScheduler::TLateLookupNode>(spec), 1u);
            for (const auto& node : spec.Nodes) {
                if (const auto* merge = std::get_if<NScheduler::TLateMergeNode>(&node.Body)) {
                    EXPECT_EQ(merge->In.size(), CountNodes<NScheduler::TLateLookupNode>(spec));
                }
            }
        });
    EXPECT_EQ(rows.size(), 4u);
}

constexpr std::string_view GroupedAggregateSql =
    "SELECT id % 7 AS k, COUNT(*) AS n, SUM(d15) AS total, MIN(s) AS lo FROM t GROUP BY id % 7";

TEST(ExecPlanBuilder, GroupedAggregateGraphRunsFromItsSerializedSpec) {
    auto settings = MultiSettings();
    // The plain shuffle, without the partial cascade.
    settings.Aggregate.EnablePartial = false;
    const auto rows = ExpectQueryFromSpec(
        std::string(GroupedAggregateSql), settings, false,
        [](const NScheduler::TGraphSpec& spec) {
            // Four scan lanes shuffle into two partition aggregates.
            EXPECT_EQ(CountNodes<NScheduler::THashShuffleNode>(spec), 4u);
            EXPECT_EQ(CountAggregates(spec), 2u);
        });
    // The header and one row per group.
    EXPECT_EQ(rows.size(), 1u + 7u);
}

constexpr std::string_view GroupedLeftJoinInput =
    " FROM (SELECT id % 8 AS k FROM t) a "
    "LEFT JOIN (SELECT id % 8 AS k FROM t WHERE id % 2 = 0) b ON a.k = b.k";

TEST(ExecPlanBuilder, AggregateReusesJoinPartitions) {
    auto settings = MultiSettings();
    settings.Aggregate.PartialMinInputRows = 0;
    const auto rows = ExpectQueryFromSpec(
        "SELECT a.k AS k, COUNT(b.k) AS n" + std::string(GroupedLeftJoinInput) + " GROUP BY a.k",
        settings, false, [](const NScheduler::TGraphSpec& spec) {
            EXPECT_EQ(CountNodes<NScheduler::THashShuffleNode>(spec), 8u);
            EXPECT_EQ(CountAggregates(spec, /*partial=*/true), 0u);
            EXPECT_EQ(CountAggregates(spec), 2u);
            size_t inputs = 0;
            for (const auto& edge : spec.Edges) {
                if (IsAggregate(spec.Nodes[edge.Dst])) {
                    ASSERT_TRUE(edge.Connection);
                    EXPECT_EQ(spec.Nodes[edge.Src].DebugKind, "join");
                    EXPECT_EQ(spec.Connections[*edge.Connection].Kind, NScheduler::EConnectionKind::OneToOne);
                    EXPECT_EQ(edge.SrcLane, edge.DstLane);
                    ++inputs;
                }
            }
            EXPECT_EQ(inputs, 2u);
        });
    EXPECT_EQ(rows, (std::vector<std::string>{
        "0,1024", "1,0", "2,1024", "3,0", "4,1024", "5,0", "6,1024", "7,0", "k,n"}));
}

TEST(ExecPlanBuilder, GroupedAggregateExchangesNullExtendedJoinKeys) {
    auto settings = MultiSettings();
    settings.Aggregate.EnablePartial = false;
    const auto rows = ExpectQueryFromSpec(
        "SELECT b.k AS k, COUNT(*) AS n" + std::string(GroupedLeftJoinInput) + " GROUP BY b.k",
        settings, false, [](const NScheduler::TGraphSpec& spec) {
            // Unmatched left keys from different lanes form one NULL group.
            EXPECT_EQ(CountNodes<NScheduler::THashShuffleNode>(spec), 10u);
            EXPECT_EQ(CountAggregates(spec), 2u);
        });
    EXPECT_EQ(rows, (std::vector<std::string>{
        "0,1024", "2,1024", "4,1024", "6,1024", "NULL,128", "k,n"}));
}

// The inputs of the partitioning tests: 32 rows per key value over four scan
// lanes. b keeps the even keys, c the keys 0 and 4, d eight rows of key 0.
constexpr std::string_view PartitionedA = "(SELECT id % 8 AS ak, id % 4 AS av FROM t) a";
constexpr std::string_view PartitionedB = "(SELECT id % 8 AS bk FROM t WHERE id % 2 = 0) b";
constexpr std::string_view PartitionedC = "(SELECT id % 8 AS ck, id % 4 AS cv FROM t WHERE id % 4 = 0) c";
constexpr std::string_view PartitionedD = "(SELECT id % 8 AS dk FROM t WHERE id % 32 = 0) d";

std::string PartitionedSql(std::string_view select, std::initializer_list<std::string_view> from)
{
    std::string sql(select);
    for (const auto part : from) {
        sql += " ";
        sql += part;
    }
    return sql;
}

// The inputs of the tasks `dst` takes that come lane to lane, not from a hash shuffle.
size_t LaneToLaneInputs(const NScheduler::TGraphSpec& spec, const std::function<bool(const NScheduler::TNodeSpec&)>& dst)
{
    return std::ranges::count_if(spec.Edges, [&](const NScheduler::TEdgeSpec& edge) {
        return dst(spec.Nodes[edge.Dst])
            && !std::holds_alternative<NScheduler::THashShuffleNode>(spec.Nodes[edge.Src].Body);
    });
}

size_t JoinLaneToLaneInputs(const NScheduler::TGraphSpec& spec)
{
    return LaneToLaneInputs(spec, [](const NScheduler::TNodeSpec& node) { return node.DebugKind == "join"; });
}

// Two partitions, without runtime filters by default; the rows must match the
// plan without any exchange.
std::vector<std::string> ExpectPartitionedQuery(
    const std::string& sql, const std::function<void(const NScheduler::TGraphSpec&)>& checkSpec,
    const TPlanPassOptions& passes = {.EnableCbo = false, .EnableRuntimeFilters = false})
{
    auto settings = MultiSettings();
    settings.Aggregate.EnablePartial = false;
    const auto rows = ExpectQueryFromSpec(sql, settings, false, checkSpec, passes);
    EXPECT_EQ(rows, ExpectQueryFromSpec(sql, SingleSettings(), false, [](const NScheduler::TGraphSpec&) {}, passes));
    return rows;
}

// The query on two partitions, with `shuffles` hash shuffle nodes and `laneToLane` join inputs that
// read a lane of the join below as it is; the rows match the plan without any exchange.
void ExpectJoinPartitions(
    const std::string& sql, size_t shuffles, size_t laneToLane, const std::vector<std::string>& expected)
{
    const auto rows = ExpectPartitionedQuery(sql, [&](const NScheduler::TGraphSpec& spec) {
        EXPECT_EQ(CountNodes<NScheduler::THashShuffleNode>(spec), shuffles);
        EXPECT_EQ(JoinLaneToLaneInputs(spec), laneToLane);
    });
    EXPECT_EQ(rows, expected);
}

TEST(ExecPlanBuilder, JoinReusesLeftJoinPartitions) {
    // a, b and c shuffle; the first join's lanes feed the second.
    ExpectJoinPartitions(
        PartitionedSql("SELECT COUNT(*) AS n FROM", {
            PartitionedA, "JOIN", PartitionedB, "ON ak = bk JOIN", PartitionedC, "ON ak = ck"}),
        12, 2, std::vector<std::string>{"65536", "n"});
}

TEST(ExecPlanBuilder, JoinReusesRightJoinPartitions) {
    ExpectJoinPartitions(
        PartitionedSql("SELECT COUNT(*) AS n FROM", {
            PartitionedC, "JOIN (SELECT ak FROM", PartitionedA, "JOIN", PartitionedB, "ON ak = bk) ab ON ck = ak"}),
        12, 2, std::vector<std::string>{"65536", "n"});
}

TEST(ExecPlanBuilder, JoinReusesBothJoinPartitions) {
    // Only the scans shuffle.
    ExpectJoinPartitions(
        PartitionedSql("SELECT COUNT(*) AS n FROM (SELECT ak FROM", {
            PartitionedA, "JOIN", PartitionedB, "ON ak = bk) ab JOIN (SELECT ck FROM",
            PartitionedC, "JOIN", PartitionedD, "ON ck = dk) cd ON ak = ck"}),
        16, 4, std::vector<std::string>{"262144", "n"});
}

TEST(ExecPlanBuilder, JoinExchangesDifferentKeys) {
    // The first join's lanes are partitioned on ak, not av.
    ExpectJoinPartitions(
        PartitionedSql("SELECT COUNT(*) AS n FROM", {
            PartitionedA, "JOIN", PartitionedB, "ON ak = bk JOIN", PartitionedC, "ON av = ck"}),
        14, 0, std::vector<std::string>{"65536", "n"});
}

TEST(ExecPlanBuilder, JoinReusesPartitionsOnSubsetOfKeys) {
    // c shuffles on ck alone, as the first join's lanes are.
    ExpectJoinPartitions(
        PartitionedSql("SELECT COUNT(*) AS n FROM", {
            PartitionedA, "JOIN", PartitionedB, "ON ak = bk JOIN", PartitionedC, "ON ak = ck AND av = cv"}),
        12, 2, std::vector<std::string>{"65536", "n"});
}

TEST(ExecPlanBuilder, JoinReusesPartitionsThroughProjection) {
    ExpectJoinPartitions(
        PartitionedSql("SELECT COUNT(*) AS n FROM (SELECT ak AS k, ak + 4 AS nk FROM", {
            PartitionedA, "JOIN", PartitionedB, "ON ak = bk) ab JOIN", PartitionedC, "ON k = ck"}),
        12, 2, std::vector<std::string>{"65536", "n"});
    // A computed column is not a key.
    ExpectJoinPartitions(
        PartitionedSql("SELECT COUNT(*) AS n FROM (SELECT ak AS k, ak + 4 AS nk FROM", {
            PartitionedA, "JOIN", PartitionedB, "ON ak = bk) ab JOIN", PartitionedC, "ON nk = ck"}),
        14, 0, std::vector<std::string>{"32768", "n"});
}

TEST(ExecPlanBuilder, JoinExchangesNullExtendedKeys) {
    ExpectJoinPartitions(
        PartitionedSql("SELECT COUNT(*) AS n FROM", {
            PartitionedA, "LEFT JOIN", PartitionedB, "ON ak = bk JOIN", PartitionedC, "ON ak = ck"}),
        12, 2, std::vector<std::string>{"65536", "n"});
    // Unmatched rows carry a NULL bk from the lane of their ak.
    ExpectJoinPartitions(
        PartitionedSql("SELECT COUNT(*) AS n FROM", {
            PartitionedA, "LEFT JOIN", PartitionedB, "ON ak = bk LEFT JOIN", PartitionedC, "ON bk = ck"}),
        14, 0, std::vector<std::string>{"67712", "n"});
}

TEST(ExecPlanBuilder, AggregateReusesAggregatePartitions) {
    const auto rows = ExpectPartitionedQuery(
        PartitionedSql("SELECT ak, n, COUNT(*) AS m FROM (SELECT ak, COUNT(*) AS n FROM", {
            PartitionedA, "GROUP BY ak) g GROUP BY ak, n"}),
        [](const NScheduler::TGraphSpec& spec) {
            // Equal (ak, n) groups share their ak lane.
            EXPECT_EQ(CountNodes<NScheduler::THashShuffleNode>(spec), 4u);
            EXPECT_EQ(LaneToLaneInputs(spec, [](const auto& node) { return IsAggregate(node); }), 2u);
        });
    EXPECT_EQ(rows, (std::vector<std::string>{
        "0,32,1", "1,32,1", "2,32,1", "3,32,1", "4,32,1", "5,32,1", "6,32,1", "7,32,1", "ak,n,m"}));
}

// A join reads the hashes of a shuffle, and an aggregate by a string or by more than two columns does.
TEST(ExecPlanBuilder, ShufflesCarryTheHashesTheirConsumersRead) {
    auto check = [](const std::string& sql, bool carried) {
        SCOPED_TRACE(sql);
        ExpectPartitionedQuery(sql, [carried](const NScheduler::TGraphSpec& spec) {
            EXPECT_GT(CountNodes<NScheduler::THashShuffleNode>(spec), 0u);
            for (const auto& node : spec.Nodes) {
                if (const auto* shuffle = std::get_if<NScheduler::THashShuffleNode>(&node.Body)) {
                    EXPECT_EQ(shuffle->OutputHash, carried);
                }
            }
        });
    };
    // NULL, 0.0 and -0.0 are two groups, also when both sides of the shuffle hash them.
    for (const std::string key : {"f", "f, k"}) {
        check("SELECT COUNT(*) AS n, SUM(c) AS total FROM (SELECT " + key + ", COUNT(*) AS c FROM (SELECT id % 8 AS k, "
            "CASE WHEN id % 3 = 0 THEN NULL ELSE CAST(id % 3 - 2 AS DOUBLE) * CAST(0 AS DOUBLE) END AS f FROM t) v "
            "GROUP BY " + key + ") g", false);
    }
    check("SELECT s, COUNT(*) AS n FROM t GROUP BY s", true);
    check("SELECT id % 8 AS k, d9, id, COUNT(*) AS n FROM t GROUP BY id % 8, d9, id", true);
    check("SELECT id, SUM(id) OVER (PARTITION BY s) AS total FROM t", false);
    check("SELECT COUNT(*) AS n FROM t a JOIN t b ON a.id = b.id", true);
}

TEST(ExecPlanBuilder, WindowReusesJoinPartitions) {
    const auto rows = ExpectPartitionedQuery(
        PartitionedSql("SELECT COUNT(*) AS n, MAX(r) AS top FROM (SELECT SUM(bk) OVER (PARTITION BY ak) AS r FROM", {
            PartitionedA, "JOIN", PartitionedB, "ON ak = bk) w"}),
        [](const NScheduler::TGraphSpec& spec) {
            EXPECT_EQ(CountNodes<NScheduler::THashShuffleNode>(spec), 8u);
            EXPECT_EQ(LaneToLaneInputs(spec, [](const auto& node) { return node.DebugKind == "window"; }), 2u);
        });
    EXPECT_EQ(rows, (std::vector<std::string>{"4096,6144", "n,top"}));
}

// A HOP lane repeats the rows of its join lane, so the aggregate by the window and ak takes
// them lane to lane. A constant time keeps every batch sorted; it falls in two windows.
TEST(ExecPlanBuilder, HopKeepsJoinPartitions) {
    const auto rows = ExpectPartitionedQuery(
        PartitionedSql("SELECT ak, COUNT(*) AS n FROM HOP((SELECT ak, 1 AS ts FROM", {
            PartitionedA, "JOIN", PartitionedB, "ON ak = bk), ts, 1, 2) GROUP BY ak"}),
        [](const NScheduler::TGraphSpec& spec) {
            EXPECT_EQ(CountNodes<NScheduler::THashShuffleNode>(spec), 8u);
            EXPECT_EQ(LaneToLaneInputs(spec, [](const auto& node) { return std::holds_alternative<NScheduler::THopNode>(node.Body); }), 2u);
            EXPECT_EQ(LaneToLaneInputs(spec, [](const auto& node) { return IsAggregate(node); }), 2u);
        });
    EXPECT_EQ(rows, (std::vector<std::string>{
        "0,1024", "0,1024", "2,1024", "2,1024", "4,1024", "4,1024", "6,1024", "6,1024", "ak,n"}));
}

// Nullable keys: NULL where id is a multiple of 5 (n) or of 3 (m).
constexpr std::string_view PartitionedN = "(SELECT CASE WHEN id % 5 = 0 THEN NULL ELSE id % 8 END AS nk FROM t) n";
constexpr std::string_view PartitionedM = "(SELECT CASE WHEN id % 3 = 0 THEN NULL ELSE id % 8 END AS mk FROM t) m";

TEST(ExecPlanBuilder, JoinReusesNullableKeyPartitions) {
    ExpectJoinPartitions(
        PartitionedSql("SELECT COUNT(*) AS n, SUM(c) AS total FROM (SELECT nk, COUNT(*) AS c FROM", {
            PartitionedN, "GROUP BY nk) g JOIN", PartitionedM, "ON nk = mk"}),
        8, 2, std::vector<std::string>{"170,4334", "n,total"});
}

TEST(ExecPlanBuilder, JoinExchangesKeysOfAnotherType) {
    // The first join hashes a non-nullable key, m's key is nullable.
    ExpectJoinPartitions(
        PartitionedSql("SELECT COUNT(*) AS n FROM", {
            PartitionedA, "JOIN", PartitionedB, "ON ak = bk JOIN", PartitionedM, "ON ak = mk"}),
        14, 0, std::vector<std::string>{"87040", "n"});
}

TEST(ExecPlanBuilder, JoinReusesStringKeyPartitions) {
    ExpectJoinPartitions(
        "SELECT COUNT(*) AS n, SUM(c) AS total FROM (SELECT s AS gs, COUNT(*) AS c FROM t GROUP BY s) g "
        "JOIN (SELECT s AS js FROM t WHERE id % 2 = 0) j ON gs = js",
        8, 2, std::vector<std::string>{"128,128", "n,total"});
}

TEST(ExecPlanBuilder, JoinReusesPermutedKeys) {
    // g is partitioned on (av, ak), the join keys come as (ak, av).
    ExpectJoinPartitions(
        PartitionedSql("SELECT COUNT(*) AS n FROM (SELECT av, ak, COUNT(*) AS c FROM", {
            PartitionedA, "GROUP BY av, ak) g JOIN", PartitionedC, "ON ak = ck AND av = cv"}),
        8, 2, std::vector<std::string>{"64", "n"});
}

TEST(ExecPlanBuilder, SemiAndAntiJoinsKeepPartitions) {
    const std::string grouped = PartitionedSql("SELECT COUNT(*) AS n FROM (SELECT ak, COUNT(*) AS c FROM", {
        PartitionedA, "GROUP BY ak) g WHERE"});
    auto check = [](const NScheduler::TGraphSpec& spec) {
        // The join reads g's lanes and shuffles only b.
        EXPECT_EQ(CountNodes<NScheduler::THashShuffleNode>(spec), 8u);
        EXPECT_EQ(JoinLaneToLaneInputs(spec), 2u);
    };
    EXPECT_EQ(ExpectPartitionedQuery(PartitionedSql(grouped + " ak IN (SELECT bk FROM", {PartitionedB, ")"}), check),
        (std::vector<std::string>{"4", "n"}));
    EXPECT_EQ(ExpectPartitionedQuery(
        PartitionedSql(grouped + " NOT EXISTS (SELECT 1 FROM", {PartitionedB, "WHERE bk = g.ak)"}), check),
        (std::vector<std::string>{"4", "n"}));
}

TEST(ExecPlanBuilder, SetOperationsKeepPartitions) {
    auto check = [](const NScheduler::TGraphSpec& spec) {
        // Each input shuffles once: the set operation's join reads both
        // DISTINCT sides lane to lane, the outer join the set operation's.
        EXPECT_EQ(CountNodes<NScheduler::THashShuffleNode>(spec), 12u);
        EXPECT_EQ(JoinLaneToLaneInputs(spec), 6u);
    };
    const auto intersect = ExpectPartitionedQuery(
        PartitionedSql("SELECT COUNT(*) AS n FROM (SELECT ak FROM", {
            PartitionedA, "INTERSECT SELECT bk FROM", PartitionedB, ") x JOIN", PartitionedC, "ON ak = ck"}),
        check);
    EXPECT_EQ(intersect, (std::vector<std::string>{"64", "n"}));
    const auto except = ExpectPartitionedQuery(
        PartitionedSql("SELECT COUNT(*) AS n FROM (SELECT ak FROM", {
            PartitionedA, "EXCEPT SELECT bk FROM", PartitionedB, ") x JOIN (SELECT id % 8 AS ek FROM t) e ON ak = ek"}),
        check);
    EXPECT_EQ(except, (std::vector<std::string>{"128", "n"}));
}

TEST(ExecPlanBuilder, JoinExchangesDifferentPartitionCounts) {
    // With partitions chosen per exchange, the large aggregate takes four and
    // the join two.
    TStatsSplitMockSource g(100'000'000, 50'000'000);
    TStatsSplitMockSource l(100'000'000, 50'000'000);
    TStatsSplitMockSource r(100'000'000, 50'000'000);
    const std::unordered_map<std::string, ITable*> sources{{"g", &g}, {"l", &l}, {"r", &r}};
    auto settings = MultiSettings();
    settings.HashShuffle.PartitionCount = 0;
    settings.HashShuffle.MaxPartitionCount = 0;
    settings.Aggregate.EnablePartial = false;
    const auto built = Lower(
        "SELECT gk FROM (SELECT k AS gk FROM g GROUP BY k) x "
        "JOIN (SELECT l.k AS jk FROM l JOIN r ON l.k = r.k) y ON gk = jk",
        sources, settings, {.EnableCbo = false, .EnableRuntimeFilters = false});
    ASSERT_EQ(built.Repartitions.size(), 4u);
    EXPECT_EQ(built.Repartitions[0].Destinations, 4u);
    EXPECT_EQ(built.Repartitions[1].Destinations, 2u);
    EXPECT_EQ(built.Repartitions[2].Destinations, 2u);
    // The aggregate's four lanes go into the join's two partitions.
    EXPECT_EQ(built.Repartitions[3].Sources, 4u);
    EXPECT_EQ(built.Repartitions[3].Destinations, 2u);
}

// The build lanes of a runtime filter publish it before the join's exchange,
// so a filtered join keeps the partitions of its inputs too.
TEST(ExecPlanBuilder, JoinPublishingRuntimeFilterReusesPartitions) {
    TStatsSplitMockSource a(100'000'000, 50'000'000);
    TStatsSplitMockSource b(100'000'000, 50'000'000);
    TStatsSplitMockSource c(100'000'000, 50'000'000);
    const std::unordered_map<std::string, ITable*> sources{{"a", &a}, {"b", &b}, {"c", &c}};
    constexpr std::string_view sql = "SELECT a.k FROM a JOIN b ON a.k = b.k JOIN c ON a.k = c.k";
    EXPECT_EQ(Lower(sql, sources, MultiSettings(), {.EnableCbo = false, .EnableRuntimeFilters = false})
        .Repartitions.size(), 3u);
    EXPECT_EQ(Lower(sql, sources, MultiSettings(), {.EnableCbo = false, .ForceRuntimeFilters = true})
        .Repartitions.size(), 3u);
}

TEST(ExecPlanBuilder, JoinsPublishingRuntimeFiltersReusePartitions) {
    const TPlanPassOptions filters{.EnableCbo = false, .ForceRuntimeFilters = true};
    const auto chain = ExpectPartitionedQuery(
        PartitionedSql("SELECT COUNT(*) AS n FROM", {
            PartitionedA, "JOIN", PartitionedB, "ON ak = bk JOIN", PartitionedC, "ON ak = ck"}),
        [](const NScheduler::TGraphSpec& spec) {
            EXPECT_EQ(CountNodes<NScheduler::THashShuffleNode>(spec), 12u);
            EXPECT_EQ(JoinLaneToLaneInputs(spec), 2u);
            EXPECT_EQ(CountNodes<NScheduler::TRuntimeFilterBuildNode>(spec), 8u);
        }, filters);
    EXPECT_EQ(chain, (std::vector<std::string>{"65536", "n"}));
    const auto both = ExpectPartitionedQuery(
        PartitionedSql("SELECT COUNT(*) AS n FROM (SELECT ak FROM", {
            PartitionedA, "JOIN", PartitionedB, "ON ak = bk) ab JOIN (SELECT ck FROM",
            PartitionedC, "JOIN", PartitionedD, "ON ck = dk) cd ON ak = ck"}),
        [](const NScheduler::TGraphSpec& spec) {
            EXPECT_EQ(CountNodes<NScheduler::THashShuffleNode>(spec), 16u);
            EXPECT_EQ(JoinLaneToLaneInputs(spec), 4u);
            // Four scan lanes build each lower filter, two join lanes the top one.
            EXPECT_EQ(CountNodes<NScheduler::TRuntimeFilterBuildNode>(spec), 10u);
        }, filters);
    EXPECT_EQ(both, (std::vector<std::string>{"262144", "n"}));
}

// One lane on each side: each filter build task feeds its join directly.
TEST(ExecPlanBuilder, SingleLaneJoinsPublishRuntimeFilters) {
    const auto sql = PartitionedSql("SELECT COUNT(*) AS n FROM", {
        PartitionedA, "JOIN", PartitionedB, "ON ak = bk JOIN", PartitionedC, "ON ak = ck"});
    const auto rows = ExpectQueryFromSpec(sql, SingleSettings(), false, [](const NScheduler::TGraphSpec& spec) {
        EXPECT_EQ(CountNodes<NScheduler::THashShuffleNode>(spec), 0u);
        EXPECT_EQ(CountNodes<NScheduler::TRuntimeFilterBuildNode>(spec), 2u);
        EXPECT_EQ(JoinLaneToLaneInputs(spec), 4u);
    }, {.EnableCbo = false, .ForceRuntimeFilters = true});
    EXPECT_EQ(rows, ExpectQueryFromSpec(sql, SingleSettings(), false, [](const NScheduler::TGraphSpec&) {},
        {.EnableCbo = false, .EnableRuntimeFilters = false}));
    EXPECT_EQ(rows, (std::vector<std::string>{"65536", "n"}));
}

size_t ShufflesReusingInputHash(const NScheduler::TGraphSpec& spec)
{
    return std::ranges::count_if(spec.Nodes, [](const NScheduler::TNodeSpec& node) {
        const auto* shuffle = std::get_if<NScheduler::THashShuffleNode>(&node.Body);
        return shuffle && shuffle->UseInputHash;
    });
}

// g keeps its (av, ak) partitions. c builds the filter and shuffles by g's
// hash, not the join's, so its shuffle cannot reuse the build lanes' hashes.
TEST(ExecPlanBuilder, FilterBuildSideShufflesByTheKeptSidesHash) {
    const auto rows = ExpectPartitionedQuery(
        PartitionedSql("SELECT COUNT(*) AS n FROM (SELECT av, ak, COUNT(*) AS c FROM", {
            PartitionedA, "GROUP BY av, ak) g JOIN", PartitionedC, "ON ak = ck AND av = cv"}),
        [](const NScheduler::TGraphSpec& spec) {
            EXPECT_EQ(CountNodes<NScheduler::THashShuffleNode>(spec), 8u);
            EXPECT_EQ(JoinLaneToLaneInputs(spec), 2u);
            EXPECT_EQ(CountNodes<NScheduler::TRuntimeFilterBuildNode>(spec), 4u);
            EXPECT_EQ(ShufflesReusingInputHash(spec), 0u);
        }, {.EnableCbo = false, .ForceRuntimeFilters = true});
    EXPECT_EQ(rows, (std::vector<std::string>{"64", "n"}));
}

// g, kept lane to lane, builds the filter and has no rows at run time: its
// build lanes publish empty partials, and the join returns nothing.
TEST(ExecPlanBuilder, EmptyKeptBuildSidePublishesItsFilter) {
    const auto rows = ExpectPartitionedQuery(
        PartitionedSql("SELECT COUNT(*) AS n FROM (SELECT ak, COUNT(*) AS c FROM", {
            PartitionedA, "WHERE av = 9 GROUP BY ak) g JOIN (SELECT id AS xk FROM t) x ON ak = xk"}),
        [](const NScheduler::TGraphSpec& spec) {
            EXPECT_EQ(CountNodes<NScheduler::THashShuffleNode>(spec), 8u);
            EXPECT_EQ(JoinLaneToLaneInputs(spec), 2u);
            EXPECT_EQ(CountNodes<NScheduler::TRuntimeFilterBuildNode>(spec), 2u);
        }, {.EnableCbo = false, .ForceRuntimeFilters = true});
    EXPECT_EQ(rows, (std::vector<std::string>{"0", "n"}));
}

// The grouped cascade: a partial aggregate per scan lane, the shuffle, then
// two final aggregates.
std::vector<std::string> ExpectPartialAggregateFromSpec(NScheduler::TSettings settings)
{
    // The 256-row table qualifies, and the computed key has no statistics.
    settings.Aggregate.PartialMinInputRows = 0;
    const auto rows = ExpectQueryFromSpec(
        std::string(GroupedAggregateSql), settings, false,
        [&settings](const NScheduler::TGraphSpec& spec) {
            EXPECT_EQ(CountAggregates(spec, /*partial=*/true), 4u);
            EXPECT_EQ(CountNodes<NScheduler::THashShuffleNode>(spec), 4u);
            EXPECT_EQ(CountAggregates(spec), 2u);
            // PartialAggregateStageWords: the policy, then 1 as the rest of the rows can pass through.
            const std::vector<int64_t> policy{
                static_cast<int64_t>(settings.Aggregate.PartialSampleRows),
                static_cast<int64_t>(settings.Aggregate.PartialMinReductionFactor),
                static_cast<int64_t>(settings.Aggregate.PartialMaxGroups), 1};
            for (const auto& node : spec.Nodes) {
                if (IsAggregate(node, /*partial=*/true)) {
                    const auto& words = std::get<NScheduler::TParquetScanNode>(node.Body).Pipeline.value().Words;
                    EXPECT_FALSE(std::ranges::search(words, policy).empty());
                }
            }
        });
    // The same query without the partial phase gives the same rows.
    auto plain = settings;
    plain.Aggregate.EnablePartial = false;
    EXPECT_EQ(rows, ExpectQueryFromSpec(
        std::string(GroupedAggregateSql), plain, false, [](const NScheduler::TGraphSpec&) {}));
    return rows;
}

TEST(ExecPlanBuilder, PartialAggregateGraphRunsFromItsSerializedSpec) {
    const auto rows = ExpectPartialAggregateFromSpec(MultiSettings());
    EXPECT_EQ(rows.size(), 1u + 7u);
}

TEST(ExecPlanBuilder, PassThroughPartialAggregateGraphRunsFromItsSerializedSpec) {
    // Judged after its first batch, each partial hands the rest of its rows
    // through as single-row partial states.
    auto settings = MultiSettings();
    settings.Aggregate.PartialSampleRows = 1;
    settings.Aggregate.PartialMinReductionFactor = 1000;
    const auto rows = ExpectPartialAggregateFromSpec(settings);
    EXPECT_EQ(rows.size(), 1u + 7u);
}

// Over four lanes the sets take the partial, shuffle and combine cascade; over
// one lane a single grouping-sets aggregate. Both give the same rows.
void ExpectGroupingSetsFromSpec(const std::string& groupBy, size_t groups)
{
    const auto sql = "SELECT id % 3 AS a, id % 5 AS b, COUNT(*) AS n, SUM(d15) AS total FROM t GROUP BY "
        + groupBy;
    const auto cascade = ExpectQueryFromSpec(
        sql, MultiSettings(), false, [](const TNamedGraphSpec& spec) {
            EXPECT_EQ(CountKernelTasks(spec, "grouping-sets"), 4u);
            EXPECT_EQ(CountNodes<NScheduler::THashShuffleNode>(spec), 4u);
            // The combines, by the grouping id and the keys.
            EXPECT_EQ(CountAggregates(spec), 2u);
        });
    EXPECT_EQ(cascade.size(), 1u + groups) << groupBy;
    const auto single = ExpectQueryFromSpec(
        sql, SingleSettings(), false, [](const TNamedGraphSpec& spec) {
            EXPECT_EQ(CountKernelTasks(spec, "grouping-sets"), 1u);
            EXPECT_EQ(CountAggregates(spec), 1u);
        });
    EXPECT_EQ(single, cascade) << groupBy;
}

TEST(ExecPlanBuilder, GroupingSetsGraphsRunFromTheirSerializedSpecs) {
    ExpectGroupingSetsFromSpec("GROUPING SETS ((1), (2))", 3 + 5);
    ExpectGroupingSetsFromSpec("ROLLUP(1, 2)", 15 + 3 + 1);
    ExpectGroupingSetsFromSpec("CUBE(1, 2)", 15 + 3 + 5 + 1);
}

TEST(ExecPlanBuilder, UngroupedAggregateGraphRunsFromItsSerializedSpec) {
    for (const auto cascade : {NScheduler::EGlobalCascadeMode::Off, NScheduler::EGlobalCascadeMode::On}) {
        auto settings = MultiSettings();
        settings.Aggregate.CascadeGlobal = cascade;
        const bool cascaded = cascade == NScheduler::EGlobalCascadeMode::On;
        const auto rows = ExpectQueryFromSpec(
            "SELECT COUNT(*) AS n, SUM(d15) AS total, MIN(s) AS lo FROM t WHERE id % 3 <> 0",
            settings, false, [cascaded](const NScheduler::TGraphSpec& spec) {
                // The cascade adds one partial aggregate per scan lane.
                EXPECT_EQ(CountAggregates(spec, /*partial=*/true), cascaded ? 4u : 0u);
                EXPECT_EQ(CountAggregates(spec), 1u);
            });
        EXPECT_EQ(rows.size(), 1u + 1u);
    }
}

// The join hashes of the shuffles in `spec`: entry 0 (left) or 1 (right).
std::vector<uint32_t> JoinHashEntries(const NScheduler::TGraphSpec& spec)
{
    std::vector<uint32_t> entries;
    for (const auto& node : spec.Nodes) {
        if (const auto* shuffle = std::get_if<NScheduler::THashShuffleNode>(&node.Body)) {
            entries.push_back(std::get<TJoinHashPlanData>(shuffle->Hash).Entry);
        }
    }
    std::ranges::sort(entries);
    return entries;
}

// The cost model places no runtime filter on these joins of the 256-row table.
TEST(ExecPlanBuilder, HashJoinGraphRunsFromItsSerializedSpec) {
    auto settings = MultiSettings();
    // The symmetric table; the row table would take this inner join.
    settings.Join.Table = NScheduler::EJoinTableKind::Symmetric;
    const auto rows = ExpectQueryFromSpec(
        "SELECT a.id, b.d9, a.s FROM t a JOIN t b ON a.id = b.id WHERE a.id % 3 <> 0",
        settings, false, [](const TNamedGraphSpec& spec) {
            // Four scan lanes per side shuffle into two partition joins.
            EXPECT_EQ(CountKernelTasks(spec, "join"), 2u);
            EXPECT_EQ(JoinHashEntries(spec), (std::vector<uint32_t>{0, 0, 0, 0, 1, 1, 1, 1}));
            // Shuffles of tables keep their batches open until they fill or the input ends.
            EXPECT_TRUE(std::ranges::none_of(spec.Nodes, [](const auto& node) {
                const auto* shuffle = std::get_if<NScheduler::THashShuffleNode>(&node.Body);
                return shuffle && shuffle->StreamInput;
            }));
        });
    EXPECT_EQ(rows.size(), 1u + 170u);
}

TEST(ExecPlanBuilder, RowJoinGraphRunsFromItsSerializedSpec) {
    // The smaller right input is the build side, so the row table serves the
    // LEFT join.
    const auto rows = ExpectQueryFromSpec(
        "SELECT a.id, a.d9, b.s FROM t a LEFT JOIN (SELECT id, s FROM t WHERE id % 4 = 0) b "
        "ON a.id = b.id",
        MultiSettings(), false, [](const TNamedGraphSpec& spec) {
            ASSERT_EQ(CountKernelTasks(spec, "row-join"), 2u);
            for (const auto& node : spec.Nodes) {
                if (node.DebugKind == "join") {
                    // The first word is the build port.
                    EXPECT_EQ(std::get<NScheduler::TKernelNode>(node.Body).Kernel.Words.at(0), 1);
                }
            }
            EXPECT_EQ(JoinHashEntries(spec), (std::vector<uint32_t>{0, 0, 0, 0, 1, 1, 1, 1}));
        });
    EXPECT_EQ(rows.size(), 1u + 256u);
}

TEST(ExecPlanBuilder, CrossJoinGraphRunsFromItsSerializedSpec) {
    const auto rows = ExpectQueryFromSpec(
        "SELECT a.id, b.id AS bid FROM t a, (SELECT id FROM t WHERE id < 3) b "
        "WHERE a.id % 50 = 0 AND a.id > b.id",
        MultiSettings(), false, [](const TNamedGraphSpec& spec) {
            EXPECT_GT(CountKernelTasks(spec, "cross-join"), 0u);
        });
    EXPECT_EQ(rows.size(), 1u + 15u);
}

// A keyless inner join broadcasts one input and streams the other on its own
// lanes; `streamRight` says which, `rows` is the result size without the header
// (an empty result has none).
void ExpectKeylessPlacement(const std::string& sql, bool streamRight, size_t rows) {
    const auto got = ExpectQueryFromSpec(
        sql, MultiSettings(), false, [streamRight](const TNamedGraphSpec& spec) {
            ASSERT_GT(CountKernelTasks(spec, "cross-join"), 0u);
            for (const auto& node : spec.Nodes) {
                if (node.DebugKind == "join") {
                    // The first word is the streamed input.
                    EXPECT_EQ(std::get<NScheduler::TKernelNode>(node.Body).Kernel.Words.at(0), streamRight);
                }
            }
        });
    EXPECT_EQ(got.size(), rows == 0 ? 0u : 1u + rows);
}

// The small input is broadcast and the larger one keeps its four scan lanes,
// whichever side it is on.
TEST(ExecPlanBuilder, KeylessInnerJoinStreamsItsLargerInput) {
    const std::string small = "(SELECT id FROM t WHERE id < 3) a";
    ExpectKeylessPlacement(
        "SELECT a.id, b.id AS bid FROM " + small + " CROSS JOIN t b", true, 3 * 256);
    ExpectKeylessPlacement(
        "SELECT b.id, a.id AS aid FROM t b CROSS JOIN " + small, false, 3 * 256);
}

// An input that is empty but estimated non-empty is placed like any other, by
// the estimate; an input estimated empty gets the default placement.
TEST(ExecPlanBuilder, KeylessInnerJoinWithAnEmptyInput) {
    const std::string estimated = "(SELECT id FROM t WHERE id < 8 AND (id % 7) * 2 = 99) e";
    ExpectKeylessPlacement(
        "SELECT e.id, b.id AS bid FROM " + estimated + " CROSS JOIN t b", true, 0);
    ExpectKeylessPlacement(
        "SELECT b.id, e.id AS eid FROM t b CROSS JOIN " + estimated, false, 0);
    const std::string zero = "(SELECT id FROM t WHERE id % 1000 = 999) z";
    ExpectKeylessPlacement(
        "SELECT z.id, b.id AS bid FROM " + zero + " CROSS JOIN t b", false, 0);
    ExpectKeylessPlacement(
        "SELECT b.id, z.id AS zid FROM t b CROSS JOIN " + zero, false, 0);
}

// A forced runtime filter: the build lanes of b publish it, and the filter
// tasks on the scan lanes of a wait for them, then pass the matching rows.
void ExpectRuntimeFilterJoinFromSpec(NScheduler::EJoinTableKind table)
{
    auto settings = MultiSettings();
    settings.Join.Table = table;
    auto bindings = std::make_shared<TRecordingFilterBindingFactory>();
    const auto rows = ExpectQueryFromSpec(
        "SELECT a.id, a.d9, b.s FROM t a JOIN (SELECT id, s FROM t WHERE id % 4 = 0) b ON a.id = b.id",
        settings, false, [table](const TNamedGraphSpec& spec) {
            const bool symmetric = table == NScheduler::EJoinTableKind::Symmetric;
            EXPECT_EQ(CountKernelTasks(spec, "join"), symmetric ? 2u : 0u);
            EXPECT_EQ(CountKernelTasks(spec, "row-join"), symmetric ? 0u : 2u);
            ASSERT_EQ(spec.RuntimeFilterBindings.size(), 1u);
            EXPECT_EQ(spec.RuntimeFilterBindings[0].ProducerCount, 4u);
            EXPECT_TRUE(spec.RuntimeFilterKernel);
            std::vector<uint32_t> producers;
            std::vector<uint32_t> filters;
            size_t hashReuses = 0;
            for (uint32_t i = 0; i < spec.Nodes.size(); ++i) {
                const auto& body = spec.Nodes[i].Body;
                if (const auto* build = std::get_if<NScheduler::TRuntimeFilterBuildNode>(&body)) {
                    EXPECT_EQ(build->Filter, 0u);
                    producers.push_back(i);
                } else if (const auto* shuffle = std::get_if<NScheduler::THashShuffleNode>(&body)) {
                    hashReuses += shuffle->UseInputHash;
                } else if (const auto* scan = std::get_if<NScheduler::TParquetScanNode>(&body);
                    scan && !scan->Probes.empty())
                {
                    filters.push_back(i);
                }
            }
            EXPECT_EQ(producers.size(), 4u);
            // The shuffles of both sides reuse the hashes of the build lanes and the probing scans.
            EXPECT_EQ(hashReuses, 8u);
            ASSERT_EQ(filters.size(), 4u);
            std::vector<std::pair<uint32_t, uint32_t>> expectedDependencies;
            for (const auto producer : producers) {
                for (const auto filter : filters) {
                    expectedDependencies.emplace_back(producer, filter);
                }
            }
            for (const auto i : filters) {
                const auto& probes = std::get<NScheduler::TParquetScanNode>(spec.Nodes[i].Body).Probes;
                ASSERT_EQ(probes.size(), 1u);
                EXPECT_EQ(probes[0].Filter, 0u);
                // The probe is the left input.
                EXPECT_EQ(probes[0].Hash.Entry, 0u);
                EXPECT_TRUE(probes[0].KeepHash);
            }
            std::vector<std::pair<uint32_t, uint32_t>> dependencies;
            for (const auto& edge : spec.Edges) {
                if (edge.Kind == NScheduler::ETaskEdgeKind::Dependency) {
                    EXPECT_FALSE(edge.Connection);
                    dependencies.emplace_back(edge.Src, edge.Dst);
                }
            }
            EXPECT_EQ(dependencies, expectedDependencies);
        },
        {.EnableCbo = false, .ForceRuntimeFilters = true}, bindings);
    EXPECT_EQ(rows.size(), 1u + 64u);
    // One filter per rebuilt graph; each rejects every probe row without a match.
    ASSERT_EQ(bindings->Filters.size(), 2u);
    for (const auto& filter : bindings->Filters) {
        const auto stats = filter->StatsSnapshot();
        EXPECT_EQ(stats.ProbeRows, 256u);
        EXPECT_EQ(stats.RejectedRows, 256u - 64u);
    }
}

TEST(ExecPlanBuilder, RuntimeFilterHashJoinGraphRunsFromItsSerializedSpec) {
    ExpectRuntimeFilterJoinFromSpec(NScheduler::EJoinTableKind::Symmetric);
}

TEST(ExecPlanBuilder, RuntimeFilterRowJoinGraphRunsFromItsSerializedSpec) {
    ExpectRuntimeFilterJoinFromSpec(NScheduler::EJoinTableKind::Row);
}

// A stream whose partitions, one per row group, give one batch each, then wait until it ends.
class TWaitingStream final : public TMockTable {
public:
    TWaitingStream(std::vector<std::string> names, std::vector<TBatch> partitions)
        : TMockTable(std::move(names), std::move(partitions))
    {
        Stream = true;
    }

    std::vector<NScheduler::TScanRowGroup> PruneRowGroups(
        NQumir::NAst::TTypeFactory&,
        const NQumir::NAst::TExprPtr&,
        std::string_view,
        const NQdb::NKernel::TAnnotationContext&,
        std::ostream*,
        const std::unordered_set<std::string>*) const override
    {
        std::vector<NScheduler::TScanRowGroup> groups;
        for (size_t i = 0; i < Batches.size(); ++i) {
            groups.push_back({.RowGroup = i, .RowCount = Batches[i].RowCount});
        }
        return groups;
    }

    std::unique_ptr<ISource> MakeSource(
        std::optional<std::vector<int>> rowGroups,
        std::optional<std::unordered_set<std::string>>,
        std::vector<TDictionaryColumn>,
        std::shared_ptr<TStringCodes>) const override
    {
        std::vector<TRowSet> batches;
        if (!rowGroups) {
            batches = Batches;
        } else {
            for (const auto group : *rowGroups) {
                batches.push_back(Batches.at(static_cast<size_t>(group)));
            }
        }
        return std::make_unique<TReader>(*this, std::move(batches));
    }

    std::atomic<bool> Ended = false;

private:
    struct TReader final : ISource {
        TReader(const TWaitingStream& stream, std::vector<TRowSet> batches)
            : Stream(stream)
            , Batches(std::move(batches))
        {}

        TSchema Schema(NQumir::NAst::TTypeFactory& types) const override
        {
            return Stream.Schema(types);
        }

        const TStatsPtr Stats() const override
        {
            return nullptr;
        }

        bool Next(TRowSet& rowSet) override
        {
            if (Index >= Batches.size()) {
                return false;
            }
            rowSet = Batches[Index++];
            return true;
        }

        bool NextFiltered(TRowSet& rowSet, IScanFilter& filter) override
        {
            return NextFilteredBatch(*this, rowSet, filter);
        }

        bool Waiting() const override
        {
            return !Stream.Ended.load();
        }

        const TWaitingStream& Stream;
        std::vector<TRowSet> Batches;
        size_t Index = 0;
    };
};

// A stream joined with a table passes its rows on while it waits for more (#1221). A filter on
// the stream runs its scan lanes in the filter's tasks, which wait for it.
TEST(ExecPlanBuilder, StreamJoinDeliversRowsBeforeTheStreamEnds) {
    // Two partitions of 8 rows; each kind matches one row of syms.
    const std::vector<int64_t> kinds{0, 1, 2, 3, 0, 1, 2, 3};
    for (const bool filtered : {false, true}) {
        const std::string sql = std::string("SELECT e.ts, s.name FROM events e JOIN syms s ON e.kind = s.id")
            + (filtered ? " WHERE e.ts + 1 > 0" : "");
        TWaitingStream events({"ts", "kind"}, {
            TBatch(I64(Range(0, 8)), I64(kinds)),
            TBatch(I64(Range(8, 8)), I64(kinds)),
        });
        TMockTable syms({"id", "name"}, TBatch(I64({0, 1, 2, 3}), I64({10, 11, 12, 13})));
        const std::unordered_map<std::string, ITable*> sources{{"events", &events}, {"syms", &syms}};
        const auto settings = MultiSettings();
        auto plan = BuildSqlPlan(sql, sources);
        auto lowered = NScheduler::LowerPlanToGraph(plan, SharedTestTypes(), settings, nullptr, TestAnnotation());
        // Only the shuffles of the stream, the left input, pass on their open batches early.
        std::vector<std::pair<std::string, bool>> shuffles;
        for (const auto& record : lowered.NodeSpecs) {
            if (const auto* shuffle = record ? std::get_if<NScheduler::THashShuffleNode>(&record->Body) : nullptr) {
                shuffles.emplace_back(record->DebugLabel, shuffle->StreamInput);
            }
        }
        std::ranges::sort(shuffles);
        EXPECT_EQ(shuffles, (std::vector<std::pair<std::string, bool>>{
            {"join-left-repartition", true}, {"join-left-repartition", true}, {"join-right-repartition", false}}))
            << sql;
        const auto fused = std::ranges::any_of(lowered.Graph->Nodes(), [](const auto& node) {
            return node->DebugKind != "source" && !ScanLaneLabel(*node).empty();
        });
        EXPECT_EQ(fused, filtered) << sql;
        TCollectSink sink;
        NScheduler::AttachSink(lowered, sink);
        FinalizeKernels(lowered.Kernels, SharedTestTypes(), lowered.Annotation, settings.Kernel.Backend);
        NScheduler::TThreadedScheduler scheduler(
            Unwrap(lowered.Graph->Seal()), TestWorkerPool(), settings.Scheduler.WorkerCount);
        ASSERT_TRUE(Succeeded(scheduler.Start()));

        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        while (sink.Rows.load() < 16 && std::chrono::steady_clock::now() < deadline) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        EXPECT_EQ(sink.Rows.load(), 16u) << sql;

        // The end wakes the scans that wait, fused or not; the others ignore the wake.
        events.Ended = true;
        for (const auto& node : lowered.Graph->Nodes()) {
            if (!ScanLaneLabel(*node).empty()) {
                scheduler.Schedule(node.get());
            }
        }
        EXPECT_TRUE(Succeeded(scheduler.Wait())) << sql;
        EXPECT_EQ(sink.Rows.load(), 16u) << sql;
    }
}

// One spool of `segments` segments that `references` references read; each
// consumer lane reads its own completion lane, reference * segments + lane.
void ExpectOneCteSpool(const NScheduler::TGraphSpec& spec, uint32_t segments, uint32_t references)
{
    ASSERT_EQ(spec.CteSpools.size(), 1u);
    EXPECT_EQ(spec.CteSpools[0].Segments, segments);
    ASSERT_EQ(spec.CteConsumerStates.size(), references);
    for (const auto& state : spec.CteConsumerStates) {
        EXPECT_EQ(state.Spool, 0u);
    }
    EXPECT_EQ(CountNodes<NScheduler::TCteProducerNode>(spec), segments);
    EXPECT_EQ(CountNodes<NScheduler::TCtePublishNode>(spec), 1u);
    std::vector<uint32_t> completionLanes;
    for (const auto& node : spec.Nodes) {
        if (const auto* consumer = std::get_if<NScheduler::TCteConsumerNode>(&node.Body)) {
            completionLanes.push_back(consumer->In.Lane);
        }
    }
    std::ranges::sort(completionLanes);
    std::vector<uint32_t> expected(segments * references);
    std::iota(expected.begin(), expected.end(), 0u);
    EXPECT_EQ(completionLanes, expected);
}

constexpr std::string_view CteReadTwiceSql =
    "WITH c AS (SELECT id, d9 FROM t WHERE id % 5 = 0) "
    "SELECT id, d9 FROM c UNION ALL SELECT id, d9 FROM c WHERE id > 100";

// A CTE read once is always inlined, so it has no records to check.
TEST(ExecPlanBuilder, CteReadTwiceGraphRunsFromItsSerializedSpec) {
    // One scan lane fills a one-segment spool.
    const auto rows = ExpectQueryFromSpec(
        std::string(CteReadTwiceSql), SingleSettings(), false, [](const NScheduler::TGraphSpec& spec) {
            ExpectOneCteSpool(spec, 1, 2);
        });
    EXPECT_EQ(rows.size(), 1u + 83u);
}

TEST(ExecPlanBuilder, ParallelCteSpoolGraphRunsFromItsSerializedSpec) {
    // Four scan lanes fill four segments.
    const auto rows = ExpectQueryFromSpec(
        std::string(CteReadTwiceSql), MultiSettings(), false, [](const NScheduler::TGraphSpec& spec) {
            ExpectOneCteSpool(spec, 4, 2);
        });
    EXPECT_EQ(rows.size(), 1u + 83u);
}

TEST(ExecPlanBuilder, NestedCteSpoolsGraphRunsFromItsSerializedSpec) {
    // b reads a, so the consumer states of the two references to each CTE
    // point at two different spools.
    const auto rows = ExpectQueryFromSpec(
        "WITH a AS (SELECT id, d9 FROM t WHERE id % 5 = 0), b AS (SELECT id, d9 FROM a WHERE id > 100) "
        "SELECT id, d9 FROM a UNION ALL SELECT id, d9 FROM b UNION ALL SELECT id, d9 FROM b WHERE d9 > 0",
        MultiSettings(), false, [](const NScheduler::TGraphSpec& spec) {
            EXPECT_EQ(spec.CteSpools.size(), 2u);
            std::vector<uint32_t> spools;
            for (const auto& state : spec.CteConsumerStates) {
                spools.push_back(state.Spool);
            }
            std::ranges::sort(spools);
            EXPECT_EQ(spools, (std::vector<uint32_t>{0, 0, 1, 1}));
        });
    EXPECT_EQ(rows.size(), 1u + 100u);
}

TEST(ExecPlanBuilder, MultiKeepsRealPartialAndCombineStages) {
    TSplitMockSource source({"k"});
    const std::unordered_map<std::string, ITable*> sources{{"t", &source}};
    constexpr std::string_view sql = "SELECT count(*) AS c FROM t";

    auto singleSettings = SingleSettings();
    singleSettings.Aggregate.CascadeGlobal = NScheduler::EGlobalCascadeMode::On;
    auto multiSettings = MultiSettings();
    multiSettings.Aggregate.CascadeGlobal = NScheduler::EGlobalCascadeMode::On;

    auto single = Lower(sql, sources, singleSettings);
    auto multi = Lower(sql, sources, multiSettings);

    EXPECT_EQ(CountKind(single.Exec, EExecPlanNodeKind::Aggregate), 1u);
    EXPECT_EQ(CountKind(multi.Exec, EExecPlanNodeKind::Aggregate), 2u);
    std::vector<EAggregatePhase> phases;
    for (const auto& node : multi.Exec.Nodes) {
        if (node.Kind == EExecPlanNodeKind::Aggregate) {
            phases.push_back(node.AggregatePhase);
        }
    }
    EXPECT_EQ(phases,
        (std::vector<EAggregatePhase>{
            EAggregatePhase::Partial, EAggregatePhase::Final}));
    EXPECT_GT(multi.PhysicalTasks, single.PhysicalTasks);
    ExpectKernelBindings(single);
    ExpectKernelBindings(multi);
}

TEST(ExecPlanBuilder, AutoGlobalCascadeFollowsTheInputEstimate) {
    constexpr std::string_view sql = "SELECT count(*) AS c FROM t";
    auto phases = [](const TBuiltPlan& built) {
        std::vector<EAggregatePhase> result;
        for (const auto& node : built.Exec.Nodes) {
            if (node.Kind == EExecPlanNodeKind::Aggregate) {
                result.push_back(node.AggregatePhase);
            }
        }
        return result;
    };
    const std::vector<EAggregatePhase> cascade{
        EAggregatePhase::Partial, EAggregatePhase::Final};
    const std::vector<EAggregatePhase> gather{EAggregatePhase::Single};

    // Auto: a large estimated input cascades, a small one gathers.
    TStatsSplitMockSource large(100'000'000, 1'000);
    TStatsSplitMockSource small(1'000, 10);
    auto settings = MultiSettings();
    ASSERT_EQ(settings.Aggregate.CascadeGlobal, NScheduler::EGlobalCascadeMode::Auto);
    EXPECT_EQ(phases(Lower(sql, {{"t", &large}}, settings)), cascade);
    EXPECT_EQ(phases(Lower(sql, {{"t", &small}}, settings)), gather);

    // The bound is the grouped partial aggregate's one.
    settings.Aggregate.PartialMinInputRows = 1'000;
    EXPECT_EQ(phases(Lower(sql, {{"t", &small}}, settings)), cascade);
    settings.Aggregate.PartialMinInputRows = 1'001;
    EXPECT_EQ(phases(Lower(sql, {{"t", &small}}, settings)), gather);

    // Without an estimate auto gathers.
    TSplitMockSource unknown({"k"});
    settings = MultiSettings();
    EXPECT_EQ(phases(Lower(sql, {{"t", &unknown}}, settings)), gather);

    // true and false override the estimate; one lane never cascades.
    settings.Aggregate.CascadeGlobal = NScheduler::EGlobalCascadeMode::On;
    EXPECT_EQ(phases(Lower(sql, {{"t", &small}}, settings)), cascade);
    EXPECT_EQ(phases(Lower(sql, {{"t", &large}}, SingleSettings())), gather);
    settings.Aggregate.CascadeGlobal = NScheduler::EGlobalCascadeMode::Off;
    EXPECT_EQ(phases(Lower(sql, {{"t", &large}}, settings)), gather);
}

TEST(ExecPlanBuilder, GroupedPartialAggregateHasDistributedPhaseBoundary) {
    TStatsSplitMockSource source(100'000'000, 5'000'000);
    const std::unordered_map<std::string, ITable*> sources{{"t", &source}};
    constexpr std::string_view sql =
        "SELECT k, count(*) AS c FROM t GROUP BY k";

    auto settings = MultiSettings();
    auto built = Lower(sql, sources, settings);

    std::vector<const TExecPlanNode*> aggregates;
    for (const auto& node : built.Exec.Nodes) {
        if (node.Kind == EExecPlanNodeKind::Aggregate) {
            aggregates.push_back(&node);
        }
    }
    ASSERT_EQ(aggregates.size(), 2u);
    EXPECT_EQ(aggregates[0]->AggregatePhase, EAggregatePhase::Partial);
    EXPECT_EQ(aggregates[1]->AggregatePhase, EAggregatePhase::Final);
    ASSERT_EQ(aggregates[1]->Inputs.size(), 1u);
    EXPECT_EQ(aggregates[1]->Inputs[0], aggregates[0]->Id);

    ASSERT_EQ(built.Repartitions.size(), 1u);
    EXPECT_EQ(built.Repartitions[0].Sources, 4u);
    EXPECT_EQ(built.Repartitions[0].Destinations, 2u);
    ASSERT_EQ(built.Repartitions[0].KeyColumns, (std::vector<int64_t>{0}));
    EXPECT_EQ(static_cast<const NQumir::NAst::TStructType&>(*aggregates[0]->OutputType).Fields[0].first, "t.k");
    ExpectKernelBindings(built);

    settings.Aggregate.EnablePartial = false;
    auto disabled = Lower(sql, sources, settings);
    EXPECT_EQ(CountKind(disabled.Exec, EExecPlanNodeKind::Aggregate), 1u);
    const auto aggregate = std::ranges::find_if(
        disabled.Exec.Nodes,
        [](const auto& node) {
            return node.Kind == EExecPlanNodeKind::Aggregate;
        });
    ASSERT_NE(aggregate, disabled.Exec.Nodes.end());
    EXPECT_EQ(aggregate->AggregatePhase, EAggregatePhase::Single);
}

TEST(ExecPlanBuilder, CteConsumersShareTypedMaterialization) {
    TSplitMockSource source({"k", "v"});
    const std::unordered_map<std::string, ITable*> sources{{"t", &source}};
    constexpr std::string_view sql =
        "WITH x AS (SELECT k, v FROM t) "
        "SELECT p.k, q.v FROM x p JOIN x q ON p.k = q.k";

    auto built = Lower(sql, sources, MultiSettings());

    ASSERT_EQ(CountKind(built.Exec, EExecPlanNodeKind::CteProducer), 1u);
    ASSERT_EQ(CountKind(built.Exec, EExecPlanNodeKind::CteConsumer), 2u);
    std::optional<size_t> materialization;
    for (const auto& node : built.Exec.Nodes) {
        if (node.Kind != EExecPlanNodeKind::CteProducer &&
            node.Kind != EExecPlanNodeKind::CteConsumer)
        {
            continue;
        }
        ASSERT_TRUE(node.MaterializationId);
        if (!materialization) {
            materialization = node.MaterializationId;
        }
        EXPECT_EQ(node.MaterializationId, materialization);
    }
    ExpectKernelBindings(built);
}

TEST(ExecPlanBuilder, AutoScanTasksAreChosenPerSourceBeforeJoinShuffle) {
    TStatsSplitMockSource large(100'000'000, 5'000'000);
    TSplitMockSource small({"k"});
    const std::unordered_map<std::string, ITable*> sources{
        {"l", &large}, {"r", &small},
    };
    auto settings = MultiSettings();
    settings.Scheduler.WorkerCount = 2;
    settings.ScanSplit.MaxScanTasks = 0;
    auto standalone = Lower("SELECT k FROM l", sources, settings);
    EXPECT_EQ(standalone.SourceLanes.at("source l"), 4u);

    constexpr std::string_view sql =
        "SELECT l.k FROM l JOIN r ON l.k = r.k";
    auto joined = Lower(sql, sources, settings);
    EXPECT_EQ(joined.SourceLanes.at("source l"), 2u);
    EXPECT_EQ(joined.SourceLanes.at("source r"), 1u);
    ASSERT_EQ(joined.Repartitions.size(), 2u);
    EXPECT_EQ(joined.Repartitions[0].Sources, 2u);
    EXPECT_EQ(joined.Repartitions[1].Sources, 1u);
    EXPECT_EQ(joined.Repartitions[0].Destinations, 2u);
    EXPECT_EQ(joined.Repartitions[1].Destinations, 2u);

    settings.ScanSplit.MaxScanTasks = 4;
    auto explicitTasks = Lower(sql, sources, settings);
    EXPECT_EQ(explicitTasks.SourceLanes.at("source l"), 4u);
    EXPECT_EQ(explicitTasks.SourceLanes.at("source r"), 4u);
    ExpectSameSemanticPlan(joined.Exec, explicitTasks.Exec);
}

TEST(ExecPlanBuilder, AutoScanJoinBudgetReachesSharedCteMaterialization) {
    TSplitMockSource source({"k"});
    const std::unordered_map<std::string, ITable*> sources{{"t", &source}};
    auto settings = MultiSettings();
    settings.Scheduler.WorkerCount = 2;
    settings.ScanSplit.MaxScanTasks = 0;
    settings.ScanSplit.TargetRowsPerTask = 1;
    // The producer is first reached by a consumer without a downstream join.
    constexpr std::string_view sql =
        "WITH x AS (SELECT k FROM t) "
        "SELECT k FROM x UNION ALL "
        "SELECT p.k FROM x p JOIN x q ON p.k = q.k";
    auto built = Lower(sql, sources, settings);
    EXPECT_EQ(built.SourceLanes.at("source t"), 2u);
    EXPECT_EQ(CountKind(built.Exec, EExecPlanNodeKind::CteProducer), 1u);
    ExpectKernelBindings(built);
}

} // namespace

int main(int argc, char** argv) {
    testing::InitGoogleTest(&argc, argv);
    NQumir::NCodeGen::TLLVMInitializer initializer;
    return RUN_ALL_TESTS();
}
