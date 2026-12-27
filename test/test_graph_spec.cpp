#include <gtest/gtest.h>

#include <qdb/io/parquet/source.h>
#include <qdb/io/parquet/table_cache.h>
#include <qdb/plan/types/nullable.h>
#include <qdb/scheduler/connections/local.h>
#include <qdb/scheduler/impl/single_threaded_scheduler.h>
#include <qdb/scheduler/lowering/plan_lowerer.h>
#include <qdb/scheduler/spec/graph_spec.h>
#include <qdb/scheduler/tasks/runtime_adapter.h>
#include <qdb/scheduler/tasks/scan_morsels.h>

#include <algorithm>
#include <filesystem>
#include <initializer_list>
#include <memory>
#include <sstream>
#include <string>
#include <thread>
#include <unordered_set>
#include <utility>
#include <vector>

#include "expected_result.h"
#include "mock_source.h"
#include "test_types.h"
#include "test_util.h"

using namespace NQdb;
using namespace NQdb::NScheduler;

namespace {

std::string PrintGraph(const TTaskGraph& graph)
{
    std::ostringstream out;
    graph.Print(out);
    return out.str();
}

TNodeSpec Node(std::string kind, std::string label, TNodeBody body)
{
    return TNodeSpec{
        .ExecStageId = 4,
        .TaskGroupId = 9,
        .DebugKind = std::move(kind),
        .DebugLabel = std::move(label),
        .Body = std::move(body),
    };
}

// source -> broadcast -> two forwards -> gather -> sink writer.
TGraphSpec FanOutSpec()
{
    TGraphSpec spec;
    spec.Connections = {
        {.Kind = EConnectionKind::Broadcast, .Capacity = 2, .SrcCount = 1, .DstCount = 2,
            .DebugName = "broadcast", .RowLayouts = {{.Width = 8}, {.Width = 1, .Bitmap = true}}},
        {.Kind = EConnectionKind::Gather, .Capacity = 3, .SrcCount = 2, .DstCount = 1,
            .DebugName = "gather"},
    };
    spec.Nodes = {
        Node("source", "in", TRemoteSourceNode{.Out = {0, 0}}),
        Node("forward", "left", TForwardNode{.In = {0, 0}, .Out = {1, 0}}),
        Node("forward", "right", TForwardNode{.In = {0, 1}, .Out = {1, 1}}),
        Node("sink", "out", TSinkWriterNode{.In = {1, 0}}),
    };
    spec.Edges = {
        {.Src = 0, .Dst = 1, .Connection = 0, .SrcLane = 0, .DstLane = 0},
        {.Src = 0, .Dst = 2, .Connection = 0, .SrcLane = 0, .DstLane = 1},
        {.Src = 1, .Dst = 3, .Connection = 1, .SrcLane = 0, .DstLane = 0},
        {.Src = 2, .Dst = 3, .Connection = 1, .SrcLane = 1, .DstLane = 0, .ExecInput = 1},
        {.Src = 0, .Dst = 3, .Kind = ETaskEdgeKind::Dependency},
    };
    spec.Externals = {{.Id = 5, .Node = 0}};
    return spec;
}

struct TCountingSink : ISink {
    void Write(const TRowSet& rowSet) override
    {
        Rows += rowSet.RowCount;
    }

    int64_t Rows = 0;
};

// The same graph as FanOutSpec, built with the scheduler API.
std::unique_ptr<TTaskGraph> BuildFanOutByHand(ISink& sink)
{
    auto graph = std::make_unique<TTaskGraph>();
    auto broadcast = std::make_unique<TBroadcastConnection>(2);
    broadcast->Resize(1, 2);
    broadcast->SetDebugName("broadcast");
    broadcast->SetRowLayouts({TValueLayout{.Width = 8}, TValueLayout{.Width = 1, .Bitmap = true}});
    auto& broadcastRef = graph->AddConnection(std::move(broadcast));
    auto gather = std::make_unique<TGatherConnection>(3);
    gather->Resize(2, 1);
    gather->SetDebugName("gather");
    auto& gatherRef = graph->AddConnection(std::move(gather));

    auto forwardCode = std::make_shared<TUnaryCode>([](void*, TRowSet&) {});
    auto forward = [&](size_t lane) {
        return std::make_unique<TUnaryTask>(forwardCode, std::shared_ptr<void>{},
            TInputPort{.Connection = &broadcastRef, .Lane = lane},
            TOutputPort{.Connection = &gatherRef, .Lane = lane});
    };
    auto sinkCode = std::make_shared<TSinkCode>([](void* state, const TRowSet& rowSet) {
        static_cast<ISink*>(state)->Write(rowSet);
        return ETaskResult::OK;
    });
    auto& source = graph->AddOwnedNode(std::make_unique<TSourceTask>(
        nullptr, nullptr, TOutputPort{.Connection = &broadcastRef}));
    auto& left = graph->AddOwnedNode(forward(0));
    auto& right = graph->AddOwnedNode(forward(1));
    auto& out = graph->AddOwnedNode(std::make_unique<TSinkTask>(
        sinkCode, std::shared_ptr<void>(std::shared_ptr<void>{}, &sink),
        TInputPort{.Connection = &gatherRef}));
    for (auto [node, kind] : {std::pair{&source, "source"}, {&left, "forward"},
             {&right, "forward"}, {&out, "sink"}}) {
        node->DebugKind = kind;
    }
    graph->AddEdge(source, left, broadcastRef, 0, 0);
    graph->AddEdge(source, right, broadcastRef, 0, 1);
    graph->AddEdge(left, out, gatherRef, 0, 0);
    graph->AddEdge(right, out, gatherRef, 1, 0, 1);
    graph->AddDependencyEdge(source, out);
    graph->MarkExternal(source, 5);
    return graph;
}

} // namespace

TEST(GraphSpec, SerializesAndDeserializes)
{
    const auto spec = FanOutSpec();
    const auto bytes = SerializeGraphSpec(spec);
    EXPECT_EQ(SerializeGraphSpec(DeserializeGraphSpec(bytes)), bytes);

    const auto decoded = DeserializeGraphSpec(bytes);
    ASSERT_EQ(decoded.Connections.size(), 2u);
    EXPECT_EQ(decoded.Connections[0].Kind, EConnectionKind::Broadcast);
    EXPECT_TRUE(decoded.Connections[0].RowLayouts[1].Bitmap);
    EXPECT_EQ(decoded.Nodes[3].DebugLabel, "out");
    EXPECT_TRUE(std::holds_alternative<TSinkWriterNode>(decoded.Nodes[3].Body));
    EXPECT_EQ(decoded.Edges[4].Kind, ETaskEdgeKind::Dependency);
    EXPECT_FALSE(decoded.Edges[4].Connection.has_value());
    EXPECT_EQ(decoded.Externals[0].Id, 5u);
}

TEST(GraphSpec, SumRunsNodeRoundTrip)
{
    TGraphSpec spec;
    spec.Nodes.push_back(Node("sum_runs", "partial", TSumRunsNode{
        .In = {0, 1}, .Out = {2, 3}, .Kernel = 6, .KeyWidth = 8, .SumWidth = 16}));
    const auto bytes = SerializeGraphSpec(spec);
    const auto back = DeserializeGraphSpec(bytes);
    EXPECT_EQ(SerializeGraphSpec(back), bytes);
    ASSERT_EQ(back.Nodes.size(), 1u);
    const auto* node = std::get_if<TSumRunsNode>(&back.Nodes[0].Body);
    ASSERT_NE(node, nullptr);
    EXPECT_EQ(node->In.Connection, 0u);
    EXPECT_EQ(node->In.Lane, 1u);
    EXPECT_EQ(node->Out.Connection, 2u);
    EXPECT_EQ(node->Out.Lane, 3u);
    EXPECT_EQ(node->Kernel, 6u);
    EXPECT_EQ(node->KeyWidth, 8u);
    EXPECT_EQ(node->SumWidth, 16u);
}

TEST(GraphSpec, RowLayoutWidthKeepsInt32)
{
    auto spec = FanOutSpec();
    spec.Connections[0].RowLayouts[0].Width = 0x7fffffff;
    spec.Connections[0].RowLayouts[1].Width = -5;
    spec.Connections[0].RowLayouts[1].Dictionary = true;
    const auto bytes = SerializeGraphSpec(spec);
    const auto back = DeserializeGraphSpec(bytes);
    EXPECT_EQ(back.Connections[0].RowLayouts[0].Width, 0x7fffffff);
    EXPECT_EQ(back.Connections[0].RowLayouts[1].Width, -5);
    EXPECT_FALSE(back.Connections[0].RowLayouts[0].Dictionary);
    EXPECT_TRUE(back.Connections[0].RowLayouts[1].Dictionary);
    EXPECT_EQ(SerializeGraphSpec(back), bytes);
    // Each layout is a 4-byte width plus 1-byte bitmap and dictionary flags.
    auto bare = spec;
    bare.Connections[0].RowLayouts.clear();
    EXPECT_EQ(bytes.size() - SerializeGraphSpec(bare).size(), 2 * (4 + 1 + 1));
}

TEST(GraphSpec, RejectsTruncatedInput)
{
    const auto bytes = SerializeGraphSpec(FanOutSpec());
    for (size_t size = 0; size < bytes.size(); ++size) {
        EXPECT_THROW(DeserializeGraphSpec(std::string_view(bytes).substr(0, size)),
            std::runtime_error) << size;
    }
    EXPECT_THROW(DeserializeGraphSpec(bytes + "x"), std::runtime_error);
}

TEST(GraphSpec, ScanPipelineRecordsRoundTrip)
{
    using TRowGroups = std::optional<std::vector<int32_t>>;
    TGraphSpec spec;
    for (const auto& rowGroups : {TRowGroups{}, TRowGroups{std::vector<int32_t>{}}, TRowGroups{{1, 3}}}) {
        spec.Nodes.push_back(Node("source", "t", TParquetScanNode{
            .Out = {0, 2}, .Path = "/data/t.parquet",
            .Columns = std::vector<std::string>{"a", "b"}, .RowGroups = rowGroups}));
    }
    spec.Nodes.push_back(Node("source", "u", TParquetScanNode{.Path = "/data/u.parquet", .EventTimeColumn = "ts"}));
    spec.Nodes.push_back(Node("source", "t", TParquetScanNode{
        .Path = "/data/t.parquet", .RowGroups = std::vector<int32_t>{4, 5, 6},
        .Morsels = TScanMorselsSpec{
            .Queue = 7, .Ends = {1, 3}, .RuntimeFilters = {{.Filter = 2, .Key = 1, .Column = "b"}}},
        .DictionaryColumns = {{.Name = "a"}, {.Name = "b", .Interned = true}},
        .Pipeline = TScanPipelineSpec{.Kernel = 5, .Plan = {
            .WindowRows = 4096, .InputLayouts = {4, 4}, .OutputLayouts = {4}, .Steps = {TFilterPlanData{}}}}}));
    spec.Nodes.push_back(Node("pipeline", "", TPipelineNode{
        .In = {0, 2}, .Out = {1, 2}, .Kernel = 2, .Plan = {.Steps = {TFilterPlanData{}}}}));
    spec.Nodes.push_back(Node("pipeline", "", TPipelineNode{.Kernel = 4, .Plan = {
        .InputLayouts = {8, -1, 0},
        .OutputLayouts = {0, -1, 8},
        .Steps = {
            TFilterPlanData{.KeptInputColumns = std::vector<int32_t>{2, 0}},
            TProjectPlanData{
                .Columns = {{.Index = 1}, {.Computed = true, .Index = 0}, {.Computed = true, .Index = 1}},
                .ComputedWidths = {16, 8},
                .ComputedIsString = {true, false},
                .ComputedIsNullable = {false, true},
            },
        },
    }}));
    spec.Nodes.back().FusedStages = {{.ExecStageId = 3, .DebugKind = "filter", .Widths = {8, -1, 1}}};
    spec.Regexes = {{.Pattern = "a+", .Replacement = "b"}, {.Pattern = "^x", .Replacement = ""}};

    const auto bytes = SerializeGraphSpec(spec);
    const auto back = DeserializeGraphSpec(bytes);
    EXPECT_EQ(SerializeGraphSpec(back), bytes);
    for (size_t size = 0; size < bytes.size(); ++size) {
        EXPECT_THROW(DeserializeGraphSpec(std::string_view(bytes).substr(0, size)),
            std::runtime_error) << size;
    }

    ASSERT_EQ(back.Nodes.size(), 7u);
    EXPECT_FALSE(std::get<TParquetScanNode>(back.Nodes[0].Body).RowGroups);
    EXPECT_EQ(std::get<TParquetScanNode>(back.Nodes[1].Body).RowGroups, TRowGroups{std::vector<int32_t>{}});
    const auto& scan = std::get<TParquetScanNode>(back.Nodes[2].Body);
    EXPECT_EQ(scan.RowGroups, (TRowGroups{{1, 3}}));
    EXPECT_EQ(scan.Path, "/data/t.parquet");
    EXPECT_EQ(scan.Columns, (std::vector<std::string>{"a", "b"}));
    EXPECT_EQ(scan.Out.Lane, 2u);
    EXPECT_FALSE(scan.Morsels);
    EXPECT_FALSE(scan.EventTimeColumn);
    EXPECT_FALSE(std::get<TParquetScanNode>(back.Nodes[3].Body).Columns);
    EXPECT_EQ(std::get<TParquetScanNode>(back.Nodes[3].Body).EventTimeColumn, "ts");
    const auto& morsels = std::get<TParquetScanNode>(back.Nodes[4].Body).Morsels;
    ASSERT_TRUE(morsels);
    EXPECT_EQ(morsels->Queue, 7u);
    EXPECT_EQ(morsels->Ends, (std::vector<uint32_t>{1, 3}));
    EXPECT_EQ(morsels->RuntimeFilters,
        (std::vector<TScanRuntimeFilterSpec>{{.Filter = 2, .Key = 1, .Column = "b"}}));
    EXPECT_EQ(std::get<TParquetScanNode>(back.Nodes[4].Body).DictionaryColumns,
        (std::vector<TDictionaryColumn>{{.Name = "a"}, {.Name = "b", .Interned = true}}));
    EXPECT_TRUE(std::get<TParquetScanNode>(back.Nodes[2].Body).DictionaryColumns.empty());
    EXPECT_FALSE(scan.Pipeline);
    const auto& scanPipeline = std::get<TParquetScanNode>(back.Nodes[4].Body).Pipeline;
    ASSERT_TRUE(scanPipeline);
    EXPECT_EQ(scanPipeline->Kernel, 5u);
    EXPECT_EQ(scanPipeline->Plan.WindowRows, 4096);
    EXPECT_EQ(scanPipeline->Plan.InputLayouts, (std::vector<int64_t>{4, 4}));
    EXPECT_EQ(scanPipeline->Plan.OutputLayouts, (std::vector<int64_t>{4}));
    EXPECT_EQ(scanPipeline->Plan.Steps.size(), 1u);

    const auto& filter = std::get<TPipelineNode>(back.Nodes[5].Body);
    EXPECT_EQ(filter.Kernel, 2u);
    ASSERT_EQ(filter.Plan.Steps.size(), 1u);
    EXPECT_FALSE(std::get<TFilterPlanData>(filter.Plan.Steps[0]).KeptInputColumns);

    ASSERT_EQ(back.Nodes[6].FusedStages.size(), 1u);
    EXPECT_EQ(back.Nodes[6].FusedStages[0].ExecStageId, 3u);
    EXPECT_EQ(back.Nodes[6].FusedStages[0].DebugKind, "filter");
    EXPECT_EQ(back.Nodes[6].FusedStages[0].Widths, (std::vector<int64_t>{8, -1, 1}));
    const auto& pipeline = std::get<TPipelineNode>(back.Nodes[6].Body);
    EXPECT_EQ(pipeline.Kernel, 4u);
    EXPECT_EQ(pipeline.Plan.InputLayouts, (std::vector<int64_t>{8, -1, 0}));
    EXPECT_EQ(pipeline.Plan.OutputLayouts, (std::vector<int64_t>{0, -1, 8}));
    EXPECT_FALSE(pipeline.Plan.Sink);
    ASSERT_EQ(pipeline.Plan.Steps.size(), 2u);
    EXPECT_EQ(std::get<TFilterPlanData>(pipeline.Plan.Steps[0]).KeptInputColumns,
        (std::vector<int32_t>{2, 0}));
    const auto& project = std::get<TProjectPlanData>(pipeline.Plan.Steps[1]);
    ASSERT_EQ(project.Columns.size(), 3u);
    EXPECT_FALSE(project.Columns[0].Computed);
    EXPECT_EQ(project.Columns[0].Index, 1);
    EXPECT_TRUE(project.Columns[2].Computed);
    EXPECT_EQ(project.Columns[2].Index, 1);
    EXPECT_EQ(project.ComputedWidths, (std::vector<size_t>{16, 8}));
    EXPECT_EQ(project.ComputedIsString, (std::vector<bool>{true, false}));
    EXPECT_EQ(project.ComputedIsNullable, (std::vector<bool>{false, true}));

    ASSERT_EQ(back.Regexes.size(), 2u);
    EXPECT_EQ(back.Regexes[1].Pattern, "^x");
    EXPECT_EQ(back.Regexes[0].Replacement, "b");
}

TEST(GraphSpec, SortMergeWindowRecordsRoundTrip)
{
    const std::vector<TSortKey> keys = {
        {.Column = "k", .Direction = ESortDirection::Desc, .Nulls = ESortNulls::Last},
        {.Column = "v"},
    };
    const std::vector<TSortColumnRef> keyColumns = {
        {.Index = 0, .Value = {.Kind = EValueKind::Decimal, .Width = 16, .Scale = 2, .Nullable = true}},
        {.Index = 1, .Value = {.Kind = EValueKind::Unsigned, .Width = 4}},
    };

    TGraphSpec spec;
    spec.Nodes.push_back(Node("sort", "sort", TSortNode{.In = {0, 1}, .Out = {2, 3}, .Plan = {
        .Kernel = 4, .Words = {-1, 1024, 3, 1, 2, 1, 0, 0, 0}}}));
    spec.Nodes.push_back(Node("top-sort", "top-sort", TSortNode{.Plan = {
        .Kernel = 5, .Words = {100, 1024, 3, 1, 2, 1, 0, 0, 0}}}));
    spec.Nodes.push_back(Node("merge", "merge", TSortMergeNode{
        .In = {{0, 0}, {1, 0}, {2, 0}}, .Out = {3, 1},
        .Plan = {.OutputLayouts = {{.Width = 16}, {.Width = 4}, {}}, .Keys = keys, .KeyColumns = keyColumns}}));
    spec.Nodes.push_back(Node("window", "window", TWindowNode{.In = {4, 0}, .Out = {5, 0}, .Plan = {
        .Kernel = 9, .Words = {1, 0, 0, 3, 100, 0}}}));

    const auto bytes = SerializeGraphSpec(spec);
    const auto back = DeserializeGraphSpec(bytes);
    EXPECT_EQ(SerializeGraphSpec(back), bytes);
    for (size_t size = 0; size < bytes.size(); ++size) {
        EXPECT_THROW(DeserializeGraphSpec(std::string_view(bytes).substr(0, size)),
            std::runtime_error) << size;
    }

    ASSERT_EQ(back.Nodes.size(), 4u);
    const auto& sort = std::get<TSortNode>(back.Nodes[0].Body);
    EXPECT_EQ(sort.In.Lane, 1u);
    EXPECT_EQ(sort.Out.Connection, 2u);
    EXPECT_EQ(sort.Plan.Kernel, 4u);
    EXPECT_EQ(sort.Plan.Words, (std::vector<int64_t>{-1, 1024, 3, 1, 2, 1, 0, 0, 0}));
    const auto& top = std::get<TSortNode>(back.Nodes[1].Body).Plan;
    EXPECT_EQ(top.Kernel, 5u);
    EXPECT_EQ(top.Words[0], 100);

    const auto& merge = std::get<TSortMergeNode>(back.Nodes[2].Body);
    ASSERT_EQ(merge.In.size(), 3u);
    EXPECT_EQ(merge.In[2].Connection, 2u);
    EXPECT_EQ(merge.Out.Lane, 1u);
    ASSERT_EQ(merge.Plan.OutputLayouts.size(), 3u);
    EXPECT_EQ(merge.Plan.OutputLayouts[1].Width, 4);
    EXPECT_EQ(merge.Plan.Keys[0].Direction, ESortDirection::Desc);
    EXPECT_EQ(merge.Plan.Keys[0].Nulls, ESortNulls::Last);
    const auto& decimal = merge.Plan.KeyColumns[0].Value;
    EXPECT_EQ(decimal.Kind, EValueKind::Decimal);
    EXPECT_EQ(decimal.Width, 16);
    EXPECT_EQ(decimal.Scale, 2);
    EXPECT_TRUE(decimal.Nullable);
    EXPECT_EQ(merge.Plan.KeyColumns[1].Value.Kind, EValueKind::Unsigned);
    EXPECT_FALSE(merge.Plan.KeyColumns[1].Value.Nullable);

    const auto& window = std::get<TWindowNode>(back.Nodes[3].Body);
    EXPECT_EQ(window.Plan.Kernel, 9u);
    EXPECT_EQ(window.Plan.Words, (std::vector<int64_t>{1, 0, 0, 3, 100, 0}));
}

TEST(GraphSpec, PipelineAggregateAndHashShuffleRecordsRoundTrip)
{
    TGraphSpec spec;
    spec.Nodes.push_back(Node("hash-shuffle", "aggregate-repartition", THashShuffleNode{
        .In = {0, 1},
        .Out = {{1, 1}, {2, 1}},
        .Routes = {1, THashShuffleNode::NoRoute, 0},
        .Hash = TAggregateHashPlanData{.Kernel = 3, .KeyColumns = {0, 2}},
        .InputLayouts = {{.Width = 8}, {.Width = 16}, {}, {.Bitmap = true}},
        .TargetOutputBatchRows = 4096,
        .MaxOutputBatchRows = 65536,
        .TargetOutputBatchBytes = 1 << 20,
        .UseInputHash = true,
    }));
    spec.Nodes.push_back(Node("aggregate", "aggregate", TPipelineNode{
        .In = {2, 1},
        .Out = {3, 1},
        .Kernel = 5,
        .Plan = {
            .WindowRows = 2048,
            .InputLayouts = {8, -1},
            .Steps = {TFilterPlanData{}},
            .Sink = TPipelineSink{
                .StringMetadataBuffers = {1, 3},
                .Table = {
                    .Layout = EAggregateTableLayout::Row,
                    .InitialCapacity = 64,
                    .InitialGroups = 40,
                    .RowSwitchGroups = 7,
                    .RowExpectedGroups = 9,
                },
            },
        },
    }));

    const auto bytes = SerializeGraphSpec(spec);
    const auto back = DeserializeGraphSpec(bytes);
    EXPECT_EQ(SerializeGraphSpec(back), bytes);
    for (size_t size = 0; size < bytes.size(); ++size) {
        EXPECT_THROW(DeserializeGraphSpec(std::string_view(bytes).substr(0, size)),
            std::runtime_error) << size;
    }

    ASSERT_EQ(back.Nodes.size(), 2u);
    const auto& shuffle = std::get<THashShuffleNode>(back.Nodes[0].Body);
    EXPECT_EQ(shuffle.In.Lane, 1u);
    ASSERT_EQ(shuffle.Out.size(), 2u);
    EXPECT_EQ(shuffle.Out[1].Connection, 2u);
    EXPECT_EQ(shuffle.Out[1].Lane, 1u);
    EXPECT_EQ(shuffle.Routes, (std::vector<uint32_t>{1, THashShuffleNode::NoRoute, 0}));
    const auto& hash = std::get<TAggregateHashPlanData>(shuffle.Hash);
    EXPECT_EQ(hash.Kernel, 3u);
    EXPECT_EQ(hash.KeyColumns, (std::vector<int64_t>{0, 2}));
    ASSERT_EQ(shuffle.InputLayouts.size(), 4u);
    EXPECT_EQ(shuffle.InputLayouts[1].Width, 16);
    EXPECT_FALSE(shuffle.InputLayouts[1].Bitmap);
    EXPECT_EQ(shuffle.InputLayouts[2].Width, 0);
    EXPECT_FALSE(shuffle.InputLayouts[2].Bitmap);
    EXPECT_TRUE(shuffle.InputLayouts[3].Bitmap);
    EXPECT_EQ(shuffle.TargetOutputBatchRows, 4096u);
    EXPECT_EQ(shuffle.MaxOutputBatchRows, 65536u);
    EXPECT_EQ(shuffle.TargetOutputBatchBytes, 1u << 20);
    EXPECT_TRUE(shuffle.UseInputHash);

    const auto& pipeline = std::get<TPipelineNode>(back.Nodes[1].Body);
    EXPECT_EQ(pipeline.Out.Connection, 3u);
    EXPECT_EQ(pipeline.Kernel, 5u);
    EXPECT_EQ(pipeline.Plan.WindowRows, 2048);
    EXPECT_EQ(pipeline.Plan.InputLayouts, (std::vector<int64_t>{8, -1}));
    EXPECT_EQ(pipeline.Plan.Steps.size(), 1u);
    ASSERT_TRUE(pipeline.Plan.Sink);
    const auto& aggregate = *pipeline.Plan.Sink;
    EXPECT_FALSE(aggregate.Partial);
    EXPECT_EQ(aggregate.StringMetadataBuffers, (std::vector<int64_t>{1, 3}));
    EXPECT_EQ(aggregate.Table.Layout, EAggregateTableLayout::Row);
    EXPECT_EQ(aggregate.Table.InitialCapacity, 64);
    EXPECT_EQ(aggregate.Table.InitialGroups, 40);
    EXPECT_EQ(aggregate.Table.RowSwitchGroups, 7);
    EXPECT_EQ(aggregate.Table.RowExpectedGroups, 9);
}

TEST(GraphSpec, PartialWindowedAndGroupingSetsAggregateRecordsRoundTrip)
{
    TGraphSpec spec;
    spec.Nodes.push_back(Node("aggregate", "aggregate partial", TPipelineNode{
        .In = {0, 3},
        .Out = {1, 3},
        .Kernel = 5,
        .Plan = {.WindowRows = 1024, .Sink = TPipelineSink{
            .StringMetadataBuffers = {1},
            .Table = {.InitialCapacity = 256, .RowSwitchGroups = 11},
            .Partial = TPartialAggregatePolicy{.SampleRows = 1000, .MinReduction = 16, .MaxGroups = 4096},
            .PassThrough = TProjectPlanData{
                .Columns = {{.Index = 0}, {.Computed = true, .Index = 0}},
                .ComputedWidths = {8},
                .ComputedIsString = {false},
                .ComputedIsNullable = {true},
            },
        }},
    }));
    spec.Nodes.push_back(Node("aggregate", "aggregate partial", TPipelineNode{
        .In = {0, 1},
        .Out = {1, 1},
        .Kernel = 5,
        .Plan = {.WindowRows = 1024, .Sink = TPipelineSink{.Partial = TPartialAggregatePolicy{}}},
    }));
    spec.Nodes.push_back(Node("aggregate", "aggregate windowed", TPipelineNode{
        .In = {0, 2},
        .Out = {1, 2},
        .Kernel = 6,
        .Plan = {.WindowRows = 1024, .Sink = TPipelineSink{.Window = TAggregateWindow{.Column = 4, .Width = 2}}},
    }));
    spec.Nodes.push_back(Node("aggregate", "aggregate", TGroupingSetsAggregateNode{
        .In = {1, 0},
        .Out = {2, 0},
        .Kernel = 7,
        .StringMetadataBuffers = {2},
        .Table = {.Layout = EAggregateTableLayout::Row, .InitialGroups = 12},
        .MergeStringMetadataBuffers = {4, 5},
        .MergeTable = {.InitialCapacity = 64},
        .Sets = {{0, 1}, {0}, {}},
        .NumKeys = 2,
    }));

    const auto bytes = SerializeGraphSpec(spec);
    const auto back = DeserializeGraphSpec(bytes);
    EXPECT_EQ(SerializeGraphSpec(back), bytes);
    for (size_t size = 0; size < bytes.size(); ++size) {
        EXPECT_THROW(DeserializeGraphSpec(std::string_view(bytes).substr(0, size)),
            std::runtime_error) << size;
    }

    ASSERT_EQ(back.Nodes.size(), 4u);
    const auto& node = std::get<TPipelineNode>(back.Nodes[0].Body);
    EXPECT_EQ(node.In.Lane, 3u);
    EXPECT_EQ(node.Out.Connection, 1u);
    EXPECT_EQ(node.Kernel, 5u);
    EXPECT_EQ(node.Plan.WindowRows, 1024);
    ASSERT_TRUE(node.Plan.Sink);
    const auto& partial = *node.Plan.Sink;
    EXPECT_EQ(partial.StringMetadataBuffers, (std::vector<int64_t>{1}));
    EXPECT_EQ(partial.Table.InitialCapacity, 256);
    EXPECT_EQ(partial.Table.RowSwitchGroups, 11);
    ASSERT_TRUE(partial.Partial);
    EXPECT_EQ(partial.Partial->SampleRows, 1000u);
    EXPECT_EQ(partial.Partial->MinReduction, 16u);
    EXPECT_EQ(partial.Partial->MaxGroups, 4096);
    ASSERT_TRUE(partial.PassThrough);
    ASSERT_EQ(partial.PassThrough->Columns.size(), 2u);
    EXPECT_FALSE(partial.PassThrough->Columns[0].Computed);
    EXPECT_TRUE(partial.PassThrough->Columns[1].Computed);
    EXPECT_EQ(partial.PassThrough->ComputedWidths, (std::vector<size_t>{8}));
    EXPECT_EQ(partial.PassThrough->ComputedIsNullable, (std::vector<bool>{true}));

    const auto& bounded = std::get<TPipelineNode>(back.Nodes[1].Body).Plan.Sink;
    ASSERT_TRUE(bounded);
    EXPECT_TRUE(bounded->Partial);
    EXPECT_FALSE(bounded->PassThrough);
    EXPECT_FALSE(bounded->Window);

    const auto& windowed = std::get<TPipelineNode>(back.Nodes[2].Body).Plan.Sink;
    ASSERT_TRUE(windowed);
    EXPECT_FALSE(windowed->Partial);
    ASSERT_TRUE(windowed->Window);
    EXPECT_EQ(windowed->Window->Column, 4);
    EXPECT_EQ(windowed->Window->Width, 2);

    const auto& sets = std::get<TGroupingSetsAggregateNode>(back.Nodes[3].Body);
    EXPECT_EQ(sets.Out.Connection, 2u);
    EXPECT_EQ(sets.Kernel, 7u);
    EXPECT_EQ(sets.StringMetadataBuffers, (std::vector<int64_t>{2}));
    EXPECT_EQ(sets.Table.Layout, EAggregateTableLayout::Row);
    EXPECT_EQ(sets.Table.InitialGroups, 12);
    EXPECT_EQ(sets.MergeStringMetadataBuffers, (std::vector<int64_t>{4, 5}));
    EXPECT_EQ(sets.MergeTable.InitialCapacity, 64);
    EXPECT_EQ(sets.Sets, (std::vector<std::vector<size_t>>{{0, 1}, {0}, {}}));
    EXPECT_EQ(sets.NumKeys, 2u);
}

TEST(GraphSpec, JoinAndJoinHashShuffleRecordsRoundTrip)
{
    TGraphSpec spec;
    spec.Nodes.push_back(Node("hash-shuffle", "join-right-repartition", THashShuffleNode{
        .In = {0, 2},
        .Out = {{1, 2}},
        .Hash = TJoinHashPlanData{.Kernel = 5, .Entry = 1, .KeyColumns = {1, 0}},
        .InputLayouts = {{.Width = 4}},
        .StreamInput = true,
    }));
    spec.Nodes.push_back(Node("join", "join inner", THashJoinNode{
        .Left = {1, 0},
        .Right = {2, 0},
        .Out = {3, 1},
        .Kernels = {.LeftKeyColumns = {0, 2}, .RightKeyColumns = {1, 3}, .Kernel = 6},
        .JoinType = EJoinType::LeftAnti,
        .BuildSide = EJoinBuildSide::Right,
    }));
    spec.Nodes.push_back(Node("join", "join left", TRowJoinNode{
        .Left = {1, 1},
        .Right = {2, 1},
        .Out = {3, 0},
        .Kernels = {
            .BuildKeyColumns = {4},
            .ProbeKeyColumns = {5},
            .ProbeWidths = {8, -1},
            .Kernel = 7,
        },
        .BuildSide = EJoinBuildSide::Left,
        .ProbeHoldBytes = 1 << 24,
    }));
    spec.Nodes.push_back(Node("join", "cross-join full", TCrossJoinNode{
        .Left = {4, 2},
        .Right = {5, 2},
        .Out = {6, 2},
        .Kernel = 9,
        .JoinType = EJoinType::Full,
    }));

    const auto bytes = SerializeGraphSpec(spec);
    const auto back = DeserializeGraphSpec(bytes);
    EXPECT_EQ(SerializeGraphSpec(back), bytes);
    for (size_t size = 0; size < bytes.size(); ++size) {
        EXPECT_THROW(DeserializeGraphSpec(std::string_view(bytes).substr(0, size)),
            std::runtime_error) << size;
    }

    ASSERT_EQ(back.Nodes.size(), 4u);
    const auto& shuffle = std::get<THashShuffleNode>(back.Nodes[0].Body);
    const auto& hash = std::get<TJoinHashPlanData>(shuffle.Hash);
    EXPECT_EQ(hash.Kernel, 5u);
    EXPECT_EQ(hash.Entry, 1u);
    EXPECT_EQ(hash.KeyColumns, (std::vector<int64_t>{1, 0}));
    ASSERT_EQ(shuffle.InputLayouts.size(), 1u);
    EXPECT_EQ(shuffle.InputLayouts[0].Width, 4);
    EXPECT_TRUE(shuffle.StreamInput);

    const auto& hashJoin = std::get<THashJoinNode>(back.Nodes[1].Body);
    EXPECT_EQ(hashJoin.Left.Connection, 1u);
    EXPECT_EQ(hashJoin.Right.Connection, 2u);
    EXPECT_EQ(hashJoin.Out.Lane, 1u);
    EXPECT_EQ(hashJoin.Kernels.LeftKeyColumns, (std::vector<int64_t>{0, 2}));
    EXPECT_EQ(hashJoin.Kernels.RightKeyColumns, (std::vector<int64_t>{1, 3}));
    EXPECT_EQ(hashJoin.Kernels.Kernel, 6u);
    EXPECT_EQ(hashJoin.JoinType, EJoinType::LeftAnti);
    EXPECT_EQ(hashJoin.BuildSide, EJoinBuildSide::Right);

    const auto& rowJoin = std::get<TRowJoinNode>(back.Nodes[2].Body);
    EXPECT_EQ(rowJoin.Left.Lane, 1u);
    EXPECT_EQ(rowJoin.Right.Lane, 1u);
    EXPECT_EQ(rowJoin.Out.Connection, 3u);
    const auto& kernels = rowJoin.Kernels;
    EXPECT_EQ(kernels.BuildKeyColumns, (std::vector<int64_t>{4}));
    EXPECT_EQ(kernels.ProbeKeyColumns, (std::vector<int64_t>{5}));
    EXPECT_EQ(kernels.ProbeWidths, (std::vector<int64_t>{8, -1}));
    EXPECT_EQ(kernels.Kernel, 7u);
    EXPECT_EQ(rowJoin.BuildSide, EJoinBuildSide::Left);
    EXPECT_EQ(rowJoin.ProbeHoldBytes, 1u << 24);

    const auto& cross = std::get<TCrossJoinNode>(back.Nodes[3].Body);
    EXPECT_EQ(cross.Left.Connection, 4u);
    EXPECT_EQ(cross.Right.Connection, 5u);
    EXPECT_EQ(cross.Out.Connection, 6u);
    EXPECT_EQ(cross.Out.Lane, 2u);
    EXPECT_EQ(cross.Kernel, 9u);
    EXPECT_EQ(cross.JoinType, EJoinType::Full);
}

TEST(GraphSpec, LimitAndLateMaterializeRecordsRoundTrip)
{
    TGraphSpec spec;
    spec.Nodes.push_back(Node("limit", "limit", TLimitNode{
        .In = {0, 1},
        .Out = {1, 2},
        .Limit = 1'000'000'000'000,
        .Offset = 7,
    }));
    spec.Nodes.push_back(Node("late-lookup", "late-lookup", TLateLookupNode{
        .In = {1, 3},
        .Out = {2, 4},
        .Path = "/data/hits.parquet",
        .Columns = {"URL", "Title"},
        .LocatorColumn = 2,
    }));
    spec.Nodes.push_back(Node("late-materialize", "late-materialize", TLateMergeNode{
        .In = {{2, 0}, {2, 1}, {2, 2}},
        .Out = {3, 5},
    }));

    const auto bytes = SerializeGraphSpec(spec);
    const auto back = DeserializeGraphSpec(bytes);
    EXPECT_EQ(SerializeGraphSpec(back), bytes);
    for (size_t size = 0; size < bytes.size(); ++size) {
        EXPECT_THROW(DeserializeGraphSpec(std::string_view(bytes).substr(0, size)),
            std::runtime_error) << size;
    }

    ASSERT_EQ(back.Nodes.size(), 3u);
    const auto& limit = std::get<TLimitNode>(back.Nodes[0].Body);
    EXPECT_EQ(limit.In.Lane, 1u);
    EXPECT_EQ(limit.Out.Connection, 1u);
    EXPECT_EQ(limit.Out.Lane, 2u);
    EXPECT_EQ(limit.Limit, 1'000'000'000'000);
    EXPECT_EQ(limit.Offset, 7);

    const auto& lookup = std::get<TLateLookupNode>(back.Nodes[1].Body);
    EXPECT_EQ(lookup.In.Connection, 1u);
    EXPECT_EQ(lookup.In.Lane, 3u);
    EXPECT_EQ(lookup.Out.Lane, 4u);
    EXPECT_EQ(lookup.Path, "/data/hits.parquet");
    EXPECT_EQ(lookup.Columns, (std::vector<std::string>{"URL", "Title"}));
    EXPECT_EQ(lookup.LocatorColumn, 2);

    const auto& merge = std::get<TLateMergeNode>(back.Nodes[2].Body);
    ASSERT_EQ(merge.In.size(), 3u);
    EXPECT_EQ(merge.In[2].Connection, 2u);
    EXPECT_EQ(merge.In[2].Lane, 2u);
    EXPECT_EQ(merge.Out.Connection, 3u);
    EXPECT_EQ(merge.Out.Lane, 5u);
}

TEST(GraphSpec, CteRecordsAndTablesRoundTrip)
{
    TGraphSpec spec;
    spec.CteSpools = {{.Segments = 4}, {.Segments = 1}};
    spec.CteConsumerStates = {{.Spool = 1}, {.Spool = 0}, {.Spool = 0}};
    spec.Nodes.push_back(Node("cte-producer", "cte-producer 2", TCteProducerNode{
        .In = {0, 3},
        .Out = {1, 3},
        .Spool = 0,
        .Segment = 3,
    }));
    spec.Nodes.push_back(Node("cte-publish", "cte-publish 2", TCtePublishNode{
        .In = {1, 0},
        .Out = {2, 0},
        .Spool = 1,
    }));
    // Lane 2 of reference 1 over a four-segment spool.
    spec.Nodes.push_back(Node("cte-consumer", "cte-consumer 2", TCteConsumerNode{
        .In = {2, 6},
        .Out = {3, 2},
        .State = 2,
        .Lane = 2,
    }));
    spec.Nodes.push_back(Node("remote-sink", "", TCteSinkNode{
        .In = {{2, 1}, {2, 5}},
        .Spool = 0,
        .Segments = {3, 1},
    }));
    spec.Nodes.push_back(Node("remote-source", "", TCteSourceNode{
        .Out = {{4, 0}},
        .Spool = 0,
        .Seal = true,
    }));

    const auto bytes = SerializeGraphSpec(spec);
    const auto back = DeserializeGraphSpec(bytes);
    EXPECT_EQ(SerializeGraphSpec(back), bytes);
    for (size_t size = 0; size < bytes.size(); ++size) {
        EXPECT_THROW(DeserializeGraphSpec(std::string_view(bytes).substr(0, size)),
            std::runtime_error) << size;
    }

    ASSERT_EQ(back.CteSpools.size(), 2u);
    EXPECT_EQ(back.CteSpools[0].Segments, 4u);
    EXPECT_EQ(back.CteSpools[1].Segments, 1u);
    ASSERT_EQ(back.CteConsumerStates.size(), 3u);
    EXPECT_EQ(back.CteConsumerStates[0].Spool, 1u);
    EXPECT_EQ(back.CteConsumerStates[1].Spool, 0u);
    EXPECT_EQ(back.CteConsumerStates[2].Spool, 0u);

    ASSERT_EQ(back.Nodes.size(), 5u);
    const auto& producer = std::get<TCteProducerNode>(back.Nodes[0].Body);
    EXPECT_EQ(producer.In.Lane, 3u);
    EXPECT_EQ(producer.Out.Connection, 1u);
    EXPECT_EQ(producer.Out.Lane, 3u);
    EXPECT_EQ(producer.Spool, 0u);
    EXPECT_EQ(producer.Segment, 3u);

    const auto& publish = std::get<TCtePublishNode>(back.Nodes[1].Body);
    EXPECT_EQ(publish.In.Connection, 1u);
    EXPECT_EQ(publish.Out.Connection, 2u);
    EXPECT_EQ(publish.Spool, 1u);

    const auto& consumer = std::get<TCteConsumerNode>(back.Nodes[2].Body);
    EXPECT_EQ(consumer.In.Connection, 2u);
    EXPECT_EQ(consumer.In.Lane, 6u);
    EXPECT_EQ(consumer.Out.Connection, 3u);
    EXPECT_EQ(consumer.Out.Lane, 2u);
    EXPECT_EQ(consumer.State, 2u);
    EXPECT_EQ(consumer.Lane, 2u);

    const auto& sink = std::get<TCteSinkNode>(back.Nodes[3].Body);
    EXPECT_EQ(sink.In, (std::vector<TPortSpec>{{2, 1}, {2, 5}}));
    EXPECT_EQ(sink.Spool, 0u);
    EXPECT_EQ(sink.Segments, (std::vector<uint32_t>{3, 1}));
    const auto& source = std::get<TCteSourceNode>(back.Nodes[4].Body);
    EXPECT_EQ(source.Out, (std::vector<TPortSpec>{{4, 0}}));
    EXPECT_EQ(source.Spool, 0u);
    EXPECT_TRUE(source.Seal);
}

TEST(GraphSpec, RuntimeFilterRecordsAndTableRoundTrip)
{
    TGraphSpec spec;
    spec.RuntimeFilterKernel = 11;
    spec.RuntimeFilterBindings = {
        {.Id = 3, .ProducerCount = 4, .BloomBytes = 1u << 21},
        {.Id = 9, .ProducerCount = 1, .BloomBytes = 64},
    };
    spec.Nodes.push_back(Node("runtime-filter", "runtime-filter 9", TRuntimeFilterNode{
        .In = {0, 2},
        .Out = {1, 3},
        .Hash = {.Kernel = 5, .Entry = 1, .KeyColumns = {2, 0}},
        .Filter = 1,
    }));
    spec.Nodes.push_back(Node("runtime-filter-build", "runtime-filter-build 3", TRuntimeFilterBuildNode{
        .In = {2, 1},
        .Out = {3, 0},
        .Hash = {.Kernel = 5, .Entry = 0, .KeyColumns = {1}},
        .Filter = 0,
        .KeyRanges = true,
    }));
    spec.Nodes.push_back(Node("runtime-filter-sink", "", TRuntimeFilterSinkNode{.Filter = 1}));
    spec.Nodes.push_back(Node("runtime-filter-source", "", TRuntimeFilterSourceNode{.Filter = 0}));

    const auto bytes = SerializeGraphSpec(spec);
    const auto back = DeserializeGraphSpec(bytes);
    EXPECT_EQ(SerializeGraphSpec(back), bytes);
    for (size_t size = 0; size < bytes.size(); ++size) {
        EXPECT_THROW(DeserializeGraphSpec(std::string_view(bytes).substr(0, size)),
            std::runtime_error) << size;
    }

    ASSERT_TRUE(back.RuntimeFilterKernel);
    EXPECT_EQ(*back.RuntimeFilterKernel, 11u);
    ASSERT_EQ(back.RuntimeFilterBindings.size(), 2u);
    EXPECT_EQ(back.RuntimeFilterBindings[0].Id, 3u);
    EXPECT_EQ(back.RuntimeFilterBindings[0].ProducerCount, 4u);
    EXPECT_EQ(back.RuntimeFilterBindings[0].BloomBytes, 1u << 21);
    EXPECT_EQ(back.RuntimeFilterBindings[1].Id, 9u);
    EXPECT_EQ(back.RuntimeFilterBindings[1].BloomBytes, 64u);

    ASSERT_EQ(back.Nodes.size(), 4u);
    EXPECT_EQ(std::get<TRuntimeFilterSinkNode>(back.Nodes[2].Body).Filter, 1u);
    EXPECT_EQ(std::get<TRuntimeFilterSourceNode>(back.Nodes[3].Body).Filter, 0u);
    const auto& filter = std::get<TRuntimeFilterNode>(back.Nodes[0].Body);
    EXPECT_EQ(filter.In.Lane, 2u);
    EXPECT_EQ(filter.Out.Connection, 1u);
    EXPECT_EQ(filter.Out.Lane, 3u);
    EXPECT_EQ(filter.Hash.Kernel, 5u);
    EXPECT_EQ(filter.Hash.Entry, 1u);
    EXPECT_EQ(filter.Hash.KeyColumns, (std::vector<int64_t>{2, 0}));
    EXPECT_EQ(filter.Filter, 1u);

    const auto& build = std::get<TRuntimeFilterBuildNode>(back.Nodes[1].Body);
    EXPECT_EQ(build.In.Lane, 1u);
    EXPECT_EQ(build.Out.Connection, 3u);
    EXPECT_EQ(build.Hash.Entry, 0u);
    EXPECT_EQ(build.Hash.KeyColumns, (std::vector<int64_t>{1}));
    EXPECT_EQ(build.Filter, 0u);
    EXPECT_TRUE(build.KeyRanges);
}

TEST(GraphSpec, MaterializedGraphMatchesHandBuiltGraph)
{
    TCountingSink sink;
    auto graph = MaterializeGraph(DeserializeGraphSpec(SerializeGraphSpec(FanOutSpec())), &sink);
    auto byHand = BuildFanOutByHand(sink);
    ASSERT_TRUE(graph->Seal());
    ASSERT_TRUE(byHand->Seal());
    EXPECT_EQ(PrintGraph(*graph), PrintGraph(*byHand));
    EXPECT_EQ(graph->Nodes()[2]->ExecutionSlot, 2u);
    EXPECT_EQ(graph->Nodes()[1]->ExecStageId, 4u);
    EXPECT_EQ(graph->Nodes()[1]->TaskGroupId, 9u);
    EXPECT_EQ(graph->Nodes()[1]->DebugLabel, "left");
    EXPECT_EQ(graph->Connections()[0]->RowLayouts().size(), 2u);
}

TEST(GraphSpec, ExtractReturnsTheSameSpec)
{
    TCountingSink sink;
    const auto spec = FanOutSpec();
    auto graph = MaterializeGraph(spec, &sink);
    ASSERT_TRUE(graph->Seal());
    EXPECT_EQ(SerializeGraphSpec(ExtractGraphSpec(*graph, spec.Nodes)), SerializeGraphSpec(spec));
    EXPECT_THROW(ExtractGraphSpec(*graph, {}), std::logic_error);
}

TEST(GraphSpec, LoweredPlanWithAllRecordsExtractsAndMaterializes)
{
    TCountingSink sink;
    const auto spec = FanOutSpec();
    TLoweredPlan lowered;
    lowered.Graph = MaterializeGraph(spec, &sink);
    ASSERT_TRUE(lowered.Graph->Seal());
    EXPECT_FALSE(ExtractLoweredGraphSpec(lowered));

    for (const auto& node : spec.Nodes) {
        lowered.NodeSpecs.push_back(node);
    }
    const auto extracted = ExtractLoweredGraphSpec(lowered);
    ASSERT_TRUE(extracted);
    auto again = MaterializeGraph(*extracted, &sink);
    ASSERT_TRUE(again->Seal());
    EXPECT_EQ(PrintGraph(*again), PrintGraph(*lowered.Graph));

    lowered.NodeSpecs[1].reset();
    std::vector<uint32_t> missing;
    EXPECT_FALSE(ExtractLoweredGraphSpec(lowered, &missing));
    EXPECT_EQ(missing, std::vector<uint32_t>{1});
}

struct TForeignConnection : IConnection {
    EConnectionKind Kind() const override
    {
        return EConnectionKind::OneToOne;
    }

    void Resize(size_t, size_t) override
    {}

    size_t SrcCount() const override
    {
        return 1;
    }

    size_t DstCount() const override
    {
        return 1;
    }

    bool CanPush(size_t) const override
    {
        return true;
    }

    bool Push(size_t, TRowSet&&) override
    {
        return true;
    }

    bool PushWatermark(size_t, uint64_t) override
    {
        return true;
    }

    void Finish(size_t) override
    {}

    EFetchResult Fetch(size_t, TRowSet&, uint64_t*) override
    {
        return EFetchResult::NO_DATA;
    }

    bool Readable(size_t, size_t) const override
    {
        return false;
    }
};

TEST(GraphSpec, ExtractRejectsNonLocalConnectionAndMissingRowsetConnection)
{
    TCountingSink sink;
    const auto spec = FanOutSpec();

    auto foreign = MaterializeGraph(spec, &sink);
    foreign->AddConnection(std::make_unique<TForeignConnection>());
    EXPECT_THROW(ExtractGraphSpec(*foreign, spec.Nodes), std::logic_error);

    auto bare = MaterializeGraph(spec, &sink);
    auto& src = *bare->Nodes()[0];
    auto& dst = *bare->Nodes()[3];
    bare->AddOwnedEdge(src, dst, nullptr);
    EXPECT_THROW(ExtractGraphSpec(*bare, spec.Nodes), std::logic_error);
}

TEST(GraphSpec, RejectsInvalidSpecs)
{
    auto spec = FanOutSpec();
    EXPECT_THROW(MaterializeGraph(spec), std::runtime_error);

    spec.Edges[0].Dst = 17;
    TCountingSink sink;
    EXPECT_THROW(MaterializeGraph(spec, &sink), std::runtime_error);

    spec = FanOutSpec();
    spec.Edges[0].Connection.reset();
    EXPECT_THROW(MaterializeGraph(spec, &sink), std::runtime_error);

    spec = FanOutSpec();
    std::get<TForwardNode>(spec.Nodes[1].Body).In.Connection = 9;
    EXPECT_THROW(MaterializeGraph(spec, &sink), std::runtime_error);

    // Kernel 0 has no slot.
    spec = FanOutSpec();
    spec.Nodes[1].Body = TPipelineNode{.In = {0, 0}, .Out = {1, 0}, .Plan = {.Steps = {TFilterPlanData{}}}};
    EXPECT_THROW(MaterializeGraph(spec, &sink), std::runtime_error);

    // A shuffle needs an output per partition, each inside the graph; kernel 0
    // has a slot, so the outputs are what throws.
    spec = FanOutSpec();
    spec.Nodes[1].Body = THashShuffleNode{.In = {0, 0}};
    const std::vector<std::shared_ptr<TKernelSlot>> slots{std::make_shared<TKernelSlot>()};
    EXPECT_THROW(MaterializeGraph(spec, &sink, slots), std::runtime_error);
    spec.Nodes[1].Body = THashShuffleNode{.In = {0, 0}, .Out = {{1, 0}, {9, 0}}};
    EXPECT_THROW(MaterializeGraph(spec, &sink, slots), std::runtime_error);
    // A route names an output, or none for a partition that never comes.
    spec.Nodes[1].Body = THashShuffleNode{.In = {0, 0}, .Out = {{1, 0}}, .Routes = {0, THashShuffleNode::NoRoute}};
    EXPECT_NO_THROW(MaterializeGraph(spec, &sink, slots));
    std::get<THashShuffleNode>(spec.Nodes[1].Body).Routes = {0, 1};
    EXPECT_THROW(MaterializeGraph(spec, &sink, slots), std::runtime_error);

    // A join hash has entries 0 and 1 only.
    spec = FanOutSpec();
    spec.Nodes[1].Body = THashShuffleNode{.In = {0, 0}, .Out = {{1, 0}}, .Hash = TJoinHashPlanData{.Entry = 2}};
    EXPECT_THROW(MaterializeGraph(spec, &sink, slots), std::runtime_error);

    // CTE records index the spool and consumer state tables.
    spec = FanOutSpec();
    spec.Nodes[1].Body = TCtePublishNode{.In = {0, 0}, .Out = {1, 0}};
    EXPECT_THROW(MaterializeGraph(spec, &sink), std::runtime_error);
    spec.CteSpools = {{.Segments = 2}};
    EXPECT_NO_THROW(MaterializeGraph(spec, &sink));
    spec.Nodes[1].Body = TCteProducerNode{.In = {0, 0}, .Out = {1, 0}, .Segment = 2};
    EXPECT_THROW(MaterializeGraph(spec, &sink), std::runtime_error);
    spec.Nodes[1].Body = TCteConsumerNode{.In = {0, 0}, .Out = {1, 0}};
    EXPECT_THROW(MaterializeGraph(spec, &sink), std::runtime_error);
    spec.CteConsumerStates = {{.Spool = 0}};
    EXPECT_NO_THROW(MaterializeGraph(spec, &sink));
    spec.Nodes[1].Body = TCteConsumerNode{.In = {0, 0}, .Out = {1, 0}, .Lane = 2};
    EXPECT_THROW(MaterializeGraph(spec, &sink), std::runtime_error);
    spec.CteConsumerStates = {{.Spool = 1}};
    EXPECT_THROW(MaterializeGraph(spec, &sink), std::runtime_error);
    spec.CteConsumerStates.clear();
    spec.Nodes[1].Body = TCteSourceNode{.Out = {{1, 0}}};
    EXPECT_NO_THROW(MaterializeGraph(spec, &sink));
    spec.Nodes[1].Body = TCteSourceNode{.Out = {{1, 0}}, .Spool = 1};
    EXPECT_THROW(MaterializeGraph(spec, &sink), std::runtime_error);

    // A pass-through whose computed column has no string and nullable flags.
    spec = FanOutSpec();
    auto expectMessage = [&](const char* message) {
        try {
            MaterializeGraph(spec, &sink, slots);
            ADD_FAILURE() << "no exception, expected: " << message;
        } catch (const std::runtime_error& error) {
            EXPECT_NE(std::string(error.what()).find(message), std::string::npos) << error.what();
        }
    };
    const auto partialPipeline = [](TProjectPlanData passThrough) {
        return TPipelineNode{.In = {0, 0}, .Out = {1, 0}, .Plan = {.WindowRows = 1024, .Sink = TPipelineSink{
            .Partial = TPartialAggregatePolicy{}, .PassThrough = std::move(passThrough)}}};
    };
    spec.Nodes[1].Body = partialPipeline(TProjectPlanData{.ComputedWidths = {8}});
    expectMessage("must have a width, a string flag and a nullable flag each");
    // A computed column index past the computed widths.
    spec.Nodes[1].Body = partialPipeline(TProjectPlanData{
        .Columns = {{.Computed = true, .Index = 1}},
        .ComputedWidths = {8},
        .ComputedIsString = {false},
        .ComputedIsNullable = {false}});
    expectMessage("project column index is out of range");
    // A pipeline runs something, in windows.
    spec.Nodes[1].Body = TPipelineNode{.In = {0, 0}, .Out = {1, 0}};
    expectMessage("a pipeline has a step or a sink");
    spec.Nodes[1].Body = TPipelineNode{.In = {0, 0}, .Out = {1, 0}, .Plan = {.Sink = TPipelineSink{}}};
    expectMessage("a pipeline runs in windows");

    // Runtime filters need the runtime-filter kernel; records index the filter table.
    spec = FanOutSpec();
    spec.RuntimeFilterBindings = {{.Id = 3, .ProducerCount = 1}};
    EXPECT_THROW(MaterializeGraph(spec, &sink, slots), std::runtime_error);
    spec.RuntimeFilterKernel = 0;
    EXPECT_NO_THROW(MaterializeGraph(spec, &sink, slots));
    spec.Nodes[1].Body = TRuntimeFilterBuildNode{.In = {0, 0}, .Out = {1, 0}, .Filter = 1};
    EXPECT_THROW(MaterializeGraph(spec, &sink, slots), std::runtime_error);
    spec.Nodes[1].Body = TRuntimeFilterBuildNode{.In = {0, 0}, .Out = {1, 0}};
    {
        const auto graph = MaterializeGraph(spec, &sink, slots);
        EXPECT_TRUE(dynamic_cast<TRuntimeFilterBuildTask*>(graph->Nodes()[1]->Task));
    }
    spec.Nodes[1].Body = TRuntimeFilterNode{.In = {0, 0}, .Out = {1, 0}, .Filter = 1};
    EXPECT_THROW(MaterializeGraph(spec, &sink, slots), std::runtime_error);
    spec.Nodes[1].Body = TRuntimeFilterNode{.In = {0, 0}, .Out = {1, 0}};
    EXPECT_NO_THROW(MaterializeGraph(spec, &sink, slots));
    spec.Nodes[1].Body = TRuntimeFilterSinkNode{.Filter = 1};
    EXPECT_THROW(MaterializeGraph(spec, &sink, slots), std::runtime_error);
    spec.Nodes[1].Body = TRuntimeFilterSourceNode{.Filter = 1};
    EXPECT_THROW(MaterializeGraph(spec, &sink, slots), std::runtime_error);
    spec.Nodes[1].Body = TRuntimeFilterSinkNode{.Filter = 0};
    {
        const auto graph = MaterializeGraph(spec, &sink, slots);
        EXPECT_TRUE(dynamic_cast<TRuntimeFilterSinkTask*>(graph->Nodes()[1]->Task));
    }
    spec.Nodes[1].Body = TRuntimeFilterSourceNode{.Filter = 0};
    {
        const auto graph = MaterializeGraph(spec, &sink, slots);
        EXPECT_TRUE(dynamic_cast<TRuntimeFilterSourceTask*>(graph->Nodes()[1]->Task));
    }
}

TEST(GraphSpec, RebindPortMovesTheMatchingPortOfItsKind)
{
    TNodeBody body = THashJoinNode{.Left = {0, 1}, .Right = {1, 0}, .Out = {2, 0}};
    EXPECT_FALSE(RebindPort(body, EPortKind::Output, {1, 0}, {5, 0}));
    EXPECT_TRUE(RebindPort(body, EPortKind::Input, {1, 0}, {5, 0}));
    EXPECT_EQ(std::get<THashJoinNode>(body).Right, (TPortSpec{5, 0}));
    EXPECT_EQ(std::get<THashJoinNode>(body).Left, (TPortSpec{0, 1}));

    body = THashShuffleNode{.In = {0, 0}, .Out = {{1, 0}, {1, 1}}};
    EXPECT_TRUE(RebindPort(body, EPortKind::Output, {1, 1}, {6, 0}));
    EXPECT_EQ(std::get<THashShuffleNode>(body).Out, (std::vector<TPortSpec>{{1, 0}, {6, 0}}));
}

// Chain a: remote source 0 -> forward 1 -> remote sink 2 over connections 0, 1;
// chain b: nodes 3..5 over connections 2, 3, with a dependency edge.
TEST(GraphSpec, SubgraphRenumbersItsNodesConnectionsAndExternals)
{
    TGraphSpec spec;
    spec.Connections = {{.DebugName = "a0"}, {.DebugName = "a1"}, {.DebugName = "b0"}, {.DebugName = "b1"}};
    for (uint32_t chain = 0; chain < 2; ++chain) {
        const uint32_t in = 2 * chain;
        spec.Nodes.push_back(Node("source", "", TRemoteSourceNode{.Out = {in, 0}}));
        spec.Nodes.push_back(Node("forward", "", TForwardNode{.In = {in, 0}, .Out = {in + 1, 0}}));
        spec.Nodes.push_back(Node("sink", "", TRemoteSinkNode{.In = {in + 1, 0}}));
        spec.Edges.push_back({.Src = 3 * chain, .Dst = 3 * chain + 1, .Connection = in});
        spec.Edges.push_back({.Src = 3 * chain + 1, .Dst = 3 * chain + 2, .Connection = in + 1});
    }
    spec.Edges.push_back({.Src = 3, .Dst = 5, .Kind = ETaskEdgeKind::Dependency});
    spec.Externals = {{.Id = 0, .Node = 2}, {.Id = 1, .Node = 3}, {.Id = 2, .Node = 0}, {.Id = 3, .Node = 5}};
    spec.CteSpools = {{.Segments = 1}};

    const std::vector<uint32_t> chainB{3, 4, 5};
    const auto part = SubgraphSpec(spec, chainB);
    ASSERT_EQ(part.Connections.size(), 2u);
    EXPECT_EQ(part.Connections[0].DebugName, "b0");
    EXPECT_EQ(part.Connections[1].DebugName, "b1");
    ASSERT_EQ(part.Nodes.size(), 3u);
    EXPECT_EQ(std::get<TForwardNode>(part.Nodes[1].Body).In, (TPortSpec{0, 0}));
    EXPECT_EQ(std::get<TForwardNode>(part.Nodes[1].Body).Out, (TPortSpec{1, 0}));
    ASSERT_EQ(part.Edges.size(), 3u);
    EXPECT_EQ(part.Edges[1].Connection, 1u);
    EXPECT_EQ(part.Edges[2].Src, 0u);
    EXPECT_EQ(part.Edges[2].Dst, 2u);
    ASSERT_EQ(part.Externals.size(), 2u);
    EXPECT_EQ(part.Externals[0].Id, 1u);
    EXPECT_EQ(part.Externals[0].Node, 0u);
    EXPECT_EQ(part.Externals[1].Id, 3u);
    EXPECT_EQ(part.Externals[1].Node, 2u);
    EXPECT_EQ(part.CteSpools.size(), 1u);
    EXPECT_TRUE(Succeeded(MaterializeGraph(part)->Seal()));

    // Edges must not cross the subgraph's border; the tasks of a CTE spool may,
    // as CTE sinks and sources carry its rows.
    EXPECT_THROW(SubgraphSpec(spec, std::vector<uint32_t>{0, 1}), std::runtime_error);
    EXPECT_THROW(SubgraphSpec(spec, std::vector<uint32_t>{4, 3, 5}), std::runtime_error);
    spec.Nodes[1].Body = TCteProducerNode{.In = {0, 0}, .Out = {1, 0}};
    spec.Nodes[4].Body = TCtePublishNode{.In = {2, 0}, .Out = {3, 0}};
    EXPECT_NO_THROW(SubgraphSpec(spec, chainB));
}

TEST(GraphSpec, ForwardChainRunsRows)
{
    TGraphSpec spec;
    spec.Connections = {
        {.Kind = EConnectionKind::OneToOne, .Capacity = 2},
        {.Kind = EConnectionKind::OneToOne, .Capacity = 2},
    };
    spec.Nodes = {
        Node("source", "", TRemoteSourceNode{.Out = {0, 0}}),
        Node("forward", "", TForwardNode{.In = {0, 0}, .Out = {1, 0}}),
        Node("sink", "", TSinkWriterNode{.In = {1, 0}}),
    };
    spec.Edges = {
        {.Src = 0, .Dst = 1, .Connection = 0},
        {.Src = 1, .Dst = 2, .Connection = 1},
    };

    TCountingSink sink;
    auto graph = MaterializeGraph(DeserializeGraphSpec(SerializeGraphSpec(spec)), &sink);
    // The compute actor binds remote sources; the test plays that part.
    int produced = 0;
    static_cast<TSourceTask*>(graph->Nodes()[0]->Task)->BindCode(
        std::make_shared<TSourceCode>([&produced](void*, TRowSet& rowSet) {
            if (produced == 3) {
                return ETaskResult::FINISHED;
            }
            rowSet = TRowSet{.RowCount = 10 + produced++, .RefCount = 1};
            return ETaskResult::OK;
        }),
        nullptr);
    const auto sealed = Unwrap(graph->Seal());

    TSingleThreadedScheduler scheduler(sealed);
    ASSERT_TRUE(Succeeded(scheduler.Run()));
    EXPECT_EQ(sink.Rows, 10 + 11 + 12);
}

namespace {

// 16 row groups of 16 rows; row group g holds the ids 16 * g to 16 * g + 15.
constexpr const char* DecimalsPath = QDB_TEST_DATA_DIR "/regtest/cases/decimal_parquet/tables/decimals.parquet";

std::vector<int32_t> RowGroupIds(std::initializer_list<int32_t> rowGroups)
{
    std::vector<int32_t> ids;
    for (const auto rowGroup : rowGroups) {
        for (int32_t row = 0; row < 16; ++row) {
            ids.push_back(16 * rowGroup + row);
        }
    }
    return ids;
}

// Appends the ids of a batch whose column 0 is the int32 id.
void AppendIds(const TRowSet& rowSet, std::vector<int32_t>& ids)
{
    const auto* data = reinterpret_cast<const int32_t*>(rowSet.Columns[0].Data);
    ids.insert(ids.end(), data, data + rowSet.RowCount);
}

struct TIdSink : ISink {
    void Write(const TRowSet& rowSet) override
    {
        AppendIds(rowSet, Ids);
    }

    std::vector<int32_t> Ids;
};

TNodeSpec MorselLane(uint32_t lane, std::vector<int32_t> rowGroups, std::vector<uint32_t> ends)
{
    return Node("source", "t", TParquetScanNode{
        .Out = {0, lane}, .Path = DecimalsPath, .Columns = std::vector<std::string>{"d9", "id"},
        .RowGroups = std::move(rowGroups),
        .Morsels = TScanMorselsSpec{.Queue = 3, .Ends = std::move(ends)}});
}

// A probe of fixed key ranges, ready once the test says so.
struct TKeyRangeProbe final : IRuntimeFilterProbe {
    bool Ready() const override
    {
        return IsReady;
    }

    size_t MayContainBatch(std::span<const uint64_t>, std::span<uint8_t>, TRuntimeFilterProbeState&, size_t,
        std::span<const uint8_t>) const override
    {
        return 0;
    }

    std::span<const TRuntimeFilterKeyRange> KeyRanges() const override
    {
        return Ranges;
    }

    bool IsReady = false;
    std::vector<TRuntimeFilterKeyRange> Ranges;
};

} // namespace

// A lane that runs alone takes the morsels another lane put into the queue,
// and that lane then finds nothing left; each morsel is read once.
TEST(GraphSpec, ScanLanesShareTheMorselsOfTheirScan)
{
    auto table = std::make_shared<TParquetFile>(DecimalsPath);
    auto queue = std::make_shared<TScanMorselQueue>();
    queue->Add({{0, 1}, {2}});
    queue->Add({{7}, {9}});
    auto lane = [&] {
        return TMorselSourceState{
            .Table = table, .Columns = std::unordered_set<std::string>{"id"}, .Queue = queue};
    };
    auto fast = lane();
    auto slow = lane();
    const auto code = MakeMorselSourceCode();
    auto read = [&](TMorselSourceState& state, std::vector<int32_t>& ids) {
        TRowSet rowSet{};
        const auto result = code->Next(&state, rowSet);
        if (result == ETaskResult::OK) {
            AppendIds(rowSet, ids);
            Release(&rowSet);
        }
        return result;
    };

    std::vector<int32_t> slowIds;
    ASSERT_EQ(read(slow, slowIds), ETaskResult::OK);
    EXPECT_EQ(slowIds, RowGroupIds({0, 1}));
    std::vector<int32_t> fastIds;
    while (read(fast, fastIds) == ETaskResult::OK) {
    }
    EXPECT_EQ(fastIds, RowGroupIds({2, 7, 9}));
    EXPECT_EQ(read(slow, slowIds), ETaskResult::FINISHED);
    EXPECT_EQ(slowIds, RowGroupIds({0, 1}));
}

// A lane reads whole the morsels it takes before the filter is ready; after
// that it skips their row groups whose id statistics miss the key range.
TEST(GraphSpec, ScanLanesSkipRowGroupsOutsideAReadyFilterRange)
{
    auto table = std::make_shared<TParquetFile>(DecimalsPath);
    auto probe = std::make_shared<TKeyRangeProbe>();
    probe->Ranges = {{.Min = 16 * 5 + 3, .Max = 16 * 7}};
    auto queue = std::make_shared<TScanMorselQueue>();
    queue->Add({{0, 1}, {2}, {5, 7}, {9}});
    for (int lane = 0; lane < 2; ++lane) {
        queue->AddRuntimeFilter({.Probe = probe, .Key = 0, .Column = "id"});
    }
    TMorselSourceState lane{.Table = table, .Columns = std::unordered_set<std::string>{"id"}, .Queue = queue};
    const auto code = MakeMorselSourceCode();
    std::vector<int32_t> ids;
    TRowSet rowSet{};
    ASSERT_EQ(code->Next(&lane, rowSet), ETaskResult::OK);
    AppendIds(rowSet, ids);
    Release(&rowSet);
    probe->IsReady = true;
    while (code->Next(&lane, rowSet) == ETaskResult::OK) {
        AppendIds(rowSet, ids);
        Release(&rowSet);
    }
    EXPECT_EQ(ids, RowGroupIds({0, 1, 5, 7}));
    ASSERT_EQ(lane.FilterStates.size(), 1u);
    EXPECT_EQ(lane.FilterStates[0]->SkippedRowGroups, 2u);
}

// The lanes of one scan in a materialized graph fill one queue: together they
// read each of their row groups once.
TEST(GraphSpec, MaterializedScanLanesFillOneMorselQueue)
{
    TGraphSpec spec;
    spec.Connections = {{.Kind = EConnectionKind::Gather, .Capacity = 2, .SrcCount = 2, .DstCount = 1}};
    spec.Nodes = {
        MorselLane(0, {0, 1, 2, 5}, {2, 3, 4}),
        MorselLane(1, {7, 9}, {1, 2}),
        Node("sink", "out", TSinkWriterNode{.In = {0, 0}}),
    };
    spec.Edges = {
        {.Src = 0, .Dst = 2, .Connection = 0, .SrcLane = 0, .DstLane = 0},
        {.Src = 1, .Dst = 2, .Connection = 0, .SrcLane = 1, .DstLane = 0, .ExecInput = 1},
    };

    TIdSink sink;
    auto graph = MaterializeGraph(DeserializeGraphSpec(SerializeGraphSpec(spec)), &sink);
    const auto sealed = Unwrap(graph->Seal());
    TSingleThreadedScheduler scheduler(sealed);
    ASSERT_TRUE(Succeeded(scheduler.Run()));
    std::ranges::sort(sink.Ids);
    EXPECT_EQ(sink.Ids, RowGroupIds({0, 1, 2, 5, 7, 9}));

    // The morsels tile the lane's row groups in order.
    for (const auto& ends : {std::vector<uint32_t>{2, 2, 4}, {1, 3}, {1, 5}, {}}) {
        spec.Nodes[0] = MorselLane(0, {0, 1, 2, 5}, ends);
        EXPECT_THROW(MaterializeGraph(spec, &sink), std::runtime_error);
    }
    spec.Nodes[0] = MorselLane(0, {0, 1, 2, 5}, {2, 3, 4});
    std::get<TParquetScanNode>(spec.Nodes[0].Body).RowGroups.reset();
    EXPECT_THROW(MaterializeGraph(spec, &sink), std::runtime_error);
}

// An event-time scan sends the time of its last row after each batch, through the hooks of the
// mock (ISource::TrackEventTime): a NULL time, whatever its bytes, leaves W as it is. A scan of
// morsels or of a Parquet file cannot track it.
TEST(GraphSpec, EventTimeScanSendsTheTimeOfItsLastRow)
{
    // The bytes under a NULL are 9 and 20: read as times, they would raise W.
    std::vector<std::vector<int64_t>> times{{3, 5}, {7, 9}, {20}, {8}};
    std::vector<uint8_t> masks{0b11, 0b01, 0b0, 0b1};
    std::vector<TColumn> columns(times.size());
    std::vector<TRowSet> batches;
    for (size_t i = 0; i < times.size(); ++i) {
        columns[i] = TColumn{.Data = reinterpret_cast<char*>(times[i].data()), .Mask = &masks[i]};
        batches.push_back(TRowSet{.ColumnCount = 1, .RowCount = static_cast<int64_t>(times[i].size()),
            .Columns = &columns[i], .RefCount = 1});
    }
    auto& types = TestTypes();
    TMockSource table({"ts"}, {MakeNullableType(types, types.MakeInteger())}, batches);
    table.Stream = true;
    TGraphSpec spec;
    spec.Connections = {{.Capacity = 8}};
    spec.Nodes = {Node("source", "t", TParquetScanNode{.Out = {0, 0}, .Path = table.Path(), .EventTimeColumn = "ts"})};
    const auto resolver = [&table](const std::string&) -> std::shared_ptr<const ITable> {
        return Borrow(table);
    };
    auto graph = MaterializeGraph(DeserializeGraphSpec(SerializeGraphSpec(spec)), nullptr, {}, nullptr, resolver);
    auto& source = *static_cast<TSourceTask*>(graph->Nodes()[0]->Task);
    while (source.Execute() == ETaskResult::OK) {
    }
    EXPECT_EQ(LaneItems(*graph->Connections()[0]),
        (std::vector<std::string>{"r2", "w5", "r2", "w7", "r1", "r1", "w8"}));

    spec.Nodes[0] = MorselLane(0, {0, 1, 2, 5}, {2, 3, 4});
    EXPECT_NO_THROW(MaterializeGraph(spec));
    std::get<TParquetScanNode>(spec.Nodes[0].Body).EventTimeColumn = "id";
    EXPECT_THROW(MaterializeGraph(spec), std::runtime_error);
    spec.Nodes[0] = Node("source", "t", TParquetScanNode{.Path = DecimalsPath});
    EXPECT_NO_THROW(MaterializeGraph(spec));
    std::get<TParquetScanNode>(spec.Nodes[0].Body).EventTimeColumn = "id";
    EXPECT_THROW(MaterializeGraph(spec), std::logic_error);
}

TEST(GraphSpec, MaterializationsReuseCachedTableUntilFileIdentityChanges)
{
    namespace fs = std::filesystem;
    const auto path = (fs::temp_directory_path() / "graph_spec_table_cache.parquet").string();
    fs::copy_file(QDB_TEST_DATA_DIR "/regtest/cases/decimal_parquet/tables/decimals.parquet", path,
        fs::copy_options::overwrite_existing);

    TGraphSpec spec;
    spec.Connections = {{.Kind = EConnectionKind::Gather, .Capacity = 2, .SrcCount = 1, .DstCount = 1}};
    spec.Nodes = {
        Node("source", "t", TParquetScanNode{.Out = {0, 0}, .Path = path}),
        Node("sink", "out", TSinkWriterNode{.In = {0, 0}}),
    };
    spec.Edges = {{.Src = 0, .Dst = 1, .Connection = 0, .SrcLane = 0, .DstLane = 0}};

    TCountingSink sink;
    auto cache = std::make_shared<TTableCache>();
    const TTableResolver resolver = [cache](const std::string& tablePath) {
        return cache->Open(tablePath);
    };
    auto table = cache->Open(path);
    MaterializeGraph(spec, &sink, {}, nullptr, resolver);
    MaterializeGraph(spec, &sink, {}, nullptr, resolver);
    EXPECT_EQ(cache->Open(path), table);

    // A scan of a changed file replaces the entry; the old table dies with its last user.
    std::weak_ptr<const ITable> old = table;
    table.reset();
    fs::last_write_time(path, fs::last_write_time(path) + std::chrono::seconds(10));
    MaterializeGraph(spec, &sink, {}, nullptr, resolver);
    EXPECT_TRUE(old.expired());

    // A replacement that keeps the mtime still changes the identity (inode and size).
    table = cache->Open(path);
    const void* before = table.get();
    table.reset();
    const auto mtime = fs::last_write_time(path);
    const auto replacement = path + ".new";
    fs::copy_file(QDB_TEST_DATA_DIR "/regtest/cases/decimal_input/tables/amounts.parquet", replacement,
        fs::copy_options::overwrite_existing);
    fs::last_write_time(replacement, mtime);
    fs::rename(replacement, path);
    EXPECT_EQ(fs::last_write_time(path), mtime);
    EXPECT_NE(cache->Open(path).get(), before);
    fs::remove(path);
}

TEST(GraphSpec, TableCacheOpensConcurrently)
{
    namespace fs = std::filesystem;
    std::vector<std::string> paths;
    for (const char* name : {"a", "b"}) {
        paths.push_back((fs::temp_directory_path() / (std::string("graph_spec_cache_threads_") + name + ".parquet")).string());
        fs::copy_file(QDB_TEST_DATA_DIR "/regtest/cases/decimal_parquet/tables/decimals.parquet", paths.back(),
            fs::copy_options::overwrite_existing);
    }
    TTableCache cache;
    constexpr size_t Threads = 8;
    std::vector<std::vector<std::shared_ptr<const ITable>>> opened(Threads);
    std::vector<std::thread> threads;
    for (size_t i = 0; i < Threads; ++i) {
        threads.emplace_back([&, i] {
            for (int round = 0; round < 20; ++round) {
                for (const auto& path : paths) {
                    opened[i].push_back(cache.Open(path));
                }
            }
        });
    }
    for (auto& thread : threads) {
        thread.join();
    }
    // Every thread ends with the one table that is stored for the path.
    for (size_t p = 0; p < paths.size(); ++p) {
        const auto stored = cache.Open(paths[p]);
        EXPECT_NE(stored, cache.Open(paths[1 - p]));
        for (const auto& list : opened) {
            EXPECT_EQ(list[2 * 19 + p], stored);
        }
    }
    for (const auto& path : paths) {
        fs::remove(path);
    }
}

int main(int argc, char** argv)
{
    testing::InitGoogleTest(&argc, argv);
    return RUN_ALL_TESTS();
}
