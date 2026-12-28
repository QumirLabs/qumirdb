#pragma once

#include <qdb/exec/plan_data.h>
#include <qdb/exec/runtime_filter.h>
#include <qdb/io/io.h>
#include <qdb/io/table.h>
#include <qdb/kernel/generated_fwd.h>
#include <qdb/kernel/regex.h>
#include <qdb/plan/ops/join_type.h>
#include <qdb/scheduler/connection.h>
#include <qdb/scheduler/graph.h>
#include <qdb/scheduler/port.h>

#include <cstdint>
#include <limits>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <variant>
#include <vector>

namespace NQdb {

struct TRuntimeContext;

namespace NScheduler {

class TCteConsumerState;
class TCteSpool;
class TKernelTask;
class TScanMorselQueue;
class TSourceTask;

// Plain-data description of a task graph. Connections, nodes and edges are
// referenced by their position, which is also the order they are built in.
// TODO: no versioning or compatibility checks yet.

struct TConnectionSpec {
    EConnectionKind Kind = EConnectionKind::OneToOne;
    uint64_t Capacity = 1;
    uint32_t SrcCount = 1;
    uint32_t DstCount = 1;
    std::string DebugName;
    std::vector<TValueLayout> RowLayouts;

    void Fields(this auto& self, auto& v)
    {
        v(self.Kind);
        v(self.Capacity);
        v(self.SrcCount);
        v(self.DstCount);
        v(self.DebugName);
        v(self.RowLayouts);
    }
};

struct TPortSpec {
    uint32_t Connection = 0;
    uint32_t Lane = 0;

    bool operator==(const TPortSpec&) const = default;

    void Fields(this auto& self, auto& v)
    {
        v(self.Connection);
        v(self.Lane);
    }
};

struct TForwardNode {
    TPortSpec In;
    TPortSpec Out;

    void Fields(this auto& self, auto& v)
    {
        v(self.In);
        v(self.Out);
    }
};

// A source or sink whose code the compute actor binds.
struct TRemoteSourceNode {
    TPortSpec Out;

    void Fields(this auto& self, auto& v)
    {
        v(self.Out);
    }
};

struct TRemoteSinkNode {
    TPortSpec In;

    void Fields(this auto& self, auto& v)
    {
        v(self.In);
    }
};

// Writes into the caller's ISink; query side only.
struct TSinkWriterNode {
    TPortSpec In;

    void Fields(this auto& self, auto& v)
    {
        v(self.In);
    }
};

// The lanes of one scan that run in one graph put their morsels into one
// queue, and each lane reads the morsels it takes from there.
// A runtime filter whose key range skips the row groups of a scan's morsels
// that Column's statistics show outside it.
struct TScanRuntimeFilterSpec {
    uint32_t Filter = 0;
    // The position of the column's key among the filter's join keys.
    uint32_t Key = 0;
    std::string Column;

    bool operator==(const TScanRuntimeFilterSpec&) const = default;

    void Fields(this auto& self, auto& v)
    {
        v(self.Filter);
        v(self.Key);
        v(self.Column);
    }
};

struct TScanMorselsSpec {
    // Query-scoped: the lanes of one scan share it.
    uint32_t Queue = 0;
    // Morsel i of the lane is RowGroups[Ends[i - 1], Ends[i]).
    std::vector<uint32_t> Ends;
    // The lanes of one scan list the same filters.
    std::vector<TScanRuntimeFilterSpec> RuntimeFilters;

    void Fields(this auto& self, auto& v)
    {
        v(self.Queue);
        v(self.Ends);
        v(self.RuntimeFilters);
    }
};

// A runtime filter a scan probes as it decodes its key columns, once the filter
// is published. The build lanes it waits for are the sources of the scan's
// dependency edges.
struct TScanProbeSpec {
    // The probe side of a join hash over the scan's key columns.
    TJoinHashPlanData Hash;
    uint32_t Filter = 0;

    void Fields(this auto& self, auto& v)
    {
        v(self.Hash);
        v(self.Filter);
    }
};

// A pipeline (kernel/state/pipeline.oz) that a scan lane's task runs: it reads the lane's
// batches a window at a time, so a window stays in cache from its decode to the sink.
struct TScanPipelineSpec {
    uint32_t Kernel = 0;
    TPipelinePlan Plan;

    void Fields(this auto& self, auto& v)
    {
        v(self.Kernel);
        v(self.Plan);
    }
};

// Path names the same file wherever the graph runs.
struct TParquetScanNode {
    // The rows of the scan, or of its Pipeline.
    TPortSpec Out;
    std::string Path;
    // File columns to read, sorted; nullopt reads all of them.
    std::optional<std::vector<std::string>> Columns;
    // nullopt reads the whole file; an empty list is a proven-empty scan.
    std::optional<std::vector<int32_t>> RowGroups;
    // Requires RowGroups; nullopt reads them on this lane.
    std::optional<TScanMorselsSpec> Morsels;
    // String columns read as dictionary codes, as the lowering chose them from the footer.
    std::vector<TDictionaryColumn> DictionaryColumns;
    // In plan order: the rows go on with the hashes of the last one.
    std::vector<TScanProbeSpec> Probes;
    std::optional<TScanPipelineSpec> Pipeline;
    // A stream scan's column whose event time it checks and sends as its watermark
    // (ISource::TrackEventTime). Its lane reads its row groups in order, without morsels.
    std::optional<std::string> EventTimeColumn;
    // stream:max_dedup_keys: the dedup keys the lane may keep, with event time.
    uint64_t MaxDedupKeys = std::numeric_limits<uint64_t>::max();

    void Fields(this auto& self, auto& v)
    {
        v(self.Out);
        v(self.Path);
        v(self.Columns);
        v(self.RowGroups);
        v(self.Morsels);
        v(self.DictionaryColumns);
        v(self.Probes);
        v(self.Pipeline);
        v(self.EventTimeColumn);
        v(self.MaxDedupKeys);
    }
};

// Emits one row of no columns: the input of a SELECT without FROM.
struct TOneRowNode {
    TPortSpec Out;

    void Fields(this auto& self, auto& v)
    {
        v(self.Out);
    }
};

// Filters and projects, then optionally an aggregate, in one kernel
// (kernel/state/pipeline.oz).
struct TPipelineNode {
    TPortSpec In;
    TPortSpec Out;
    uint32_t Kernel = 0;
    TPipelinePlan Plan;

    void Fields(this auto& self, auto& v)
    {
        v(self.In);
        v(self.Out);
        v(self.Kernel);
        v(self.Plan);
    }
};

// A sort, or a top-sort when the plan has Top.
struct TSortNode {
    TPortSpec In;
    TPortSpec Out;
    TSortPlanData Plan;

    void Fields(this auto& self, auto& v)
    {
        v(self.In);
        v(self.Out);
        v(self.Plan);
    }
};

// Merges the sorted runs of its inputs, one run per input.
struct TSortMergeNode {
    std::vector<TPortSpec> In;
    TPortSpec Out;
    TSortMergePlanData Plan;

    void Fields(this auto& self, auto& v)
    {
        v(self.In);
        v(self.Out);
        v(self.Plan);
    }
};

struct TWindowNode {
    TPortSpec In;
    TPortSpec Out;
    TWindowPlanData Plan;

    void Fields(this auto& self, auto& v)
    {
        v(self.In);
        v(self.Out);
        v(self.Plan);
    }
};

// One input lane of a range-partitioned window (wiki Window-parallelism):
// Out[0] gets the lane's rows, Out[1] its part of the splitter sample.
struct TWindowSampleNode {
    TPortSpec In;
    std::vector<TPortSpec> Out;
    // The window kernel, with its range entries.
    uint32_t Kernel = 0;
    uint64_t SampleRows = 0;

    void Fields(this auto& self, auto& v)
    {
        v(self.In);
        v(self.Out);
        v(self.Kernel);
        v(self.SampleRows);
    }
};

// Routes one lane of a range-partitioned window by key range: Left is the
// sorted sample, Right the lane's rows. With R ranges, Out[r] gets the rows of
// range r and Out[R + r] the lane's partial carry of range r.
struct TWindowRouteNode {
    TPortSpec Left;
    TPortSpec Right;
    std::vector<TPortSpec> Out;
    uint32_t Kernel = 0;
    std::vector<TValueLayout> CarryLayouts;

    void Fields(this auto& self, auto& v)
    {
        v(self.Left);
        v(self.Right);
        v(self.Out);
        v(self.Kernel);
        v(self.CarryLayouts);
    }
};

// The window task of one key range: Left the partial carries, Right the rows.
struct TWindowRangeNode {
    TPortSpec Left;
    TPortSpec Right;
    TPortSpec Out;
    TWindowPlanData Plan;

    void Fields(this auto& self, auto& v)
    {
        v(self.Left);
        v(self.Right);
        v(self.Out);
        v(self.Plan);
    }
};

// An aggregate table per grouping set (kernel/state/aggregate.oz): the
// sets without a superset aggregate the input, the others the groups of their
// smallest superset with the merge program.
struct TGroupingSetsAggregateNode {
    TPortSpec In;
    TPortSpec Out;
    uint32_t Kernel = 0;
    std::vector<int64_t> StringMetadataBuffers;
    TAggregateTablePlan Table;
    // Folds the groups of a superset: the combine phase's aggregate.
    std::vector<int64_t> MergeStringMetadataBuffers;
    TAggregateTablePlan MergeTable;
    // The key indexes of each set.
    std::vector<std::vector<size_t>> Sets;
    // The leading input columns that are group keys.
    size_t NumKeys = 0;

    void Fields(this auto& self, auto& v)
    {
        v(self.In);
        v(self.Out);
        v(self.Kernel);
        v(self.StringMetadataBuffers);
        v(self.Table);
        v(self.MergeStringMetadataBuffers);
        v(self.MergeTable);
        v(self.Sets);
        v(self.NumKeys);
    }
};

// Partitions its input by the hash of the keys: an aggregate hash or one side
// of a join hash.
struct THashShuffleNode {
    using THash = std::variant<TAggregateHashPlanData, TJoinHashPlanData>;

    // The route of a partition that never reaches this task.
    static constexpr uint32_t NoRoute = std::numeric_limits<uint32_t>::max();

    TPortSpec In;
    // Out[Routes[p]] receives the rows of partition p = hash mod Routes.size();
    // without Routes, Out[p] those of p = hash mod Out.size().
    std::vector<TPortSpec> Out;
    std::vector<uint32_t> Routes;
    THash Hash;
    // One per input column; without them the task forwards views of its input.
    std::vector<TValueLayout> InputLayouts;
    uint64_t TargetOutputBatchRows = 0;
    uint64_t MaxOutputBatchRows = 0;
    uint64_t TargetOutputBatchBytes = 0;
    // Reuses the hashes a runtime filter task left on the input for this key.
    bool UseInputHash = false;
    // The input is a stream (ITable::IsStream), which may never end or fill a batch.
    bool StreamInput = false;

    void Fields(this auto& self, auto& v)
    {
        v(self.In);
        v(self.Out);
        v(self.Routes);
        v(self.Hash);
        v(self.InputLayouts);
        v(self.TargetOutputBatchRows);
        v(self.MaxOutputBatchRows);
        v(self.TargetOutputBatchBytes);
        v(self.UseInputHash);
        v(self.StreamInput);
    }
};

// A join over the symmetric Robin Hood join table.
struct THashJoinNode {
    TPortSpec Left;
    TPortSpec Right;
    TPortSpec Out;
    TJoinKernelMeta Kernels;
    EJoinType JoinType = EJoinType::Inner;
    EJoinBuildSide BuildSide = EJoinBuildSide::Auto;

    void Fields(this auto& self, auto& v)
    {
        v(self.Left);
        v(self.Right);
        v(self.Out);
        v(self.Kernels);
        v(self.JoinType);
        v(self.BuildSide);
    }
};

// An equi-join over the row join table: builds BuildSide, probes the other.
struct TRowJoinNode {
    TPortSpec Left;
    TPortSpec Right;
    TPortSpec Out;
    TRowJoinKernelMeta Kernels;
    EJoinBuildSide BuildSide = EJoinBuildSide::Auto;
    // Probe bytes the task may hold while its table is being built.
    uint64_t ProbeHoldBytes = 0;

    void Fields(this auto& self, auto& v)
    {
        v(self.Left);
        v(self.Right);
        v(self.Out);
        v(self.Kernels);
        v(self.BuildSide);
        v(self.ProbeHoldBytes);
    }
};

// A keyless join of each Left batch against the buffered Right input, or, with
// StreamRight (inner joins only), of each Right batch against the buffered Left.
struct TCrossJoinNode {
    TPortSpec Left;
    TPortSpec Right;
    TPortSpec Out;
    // Index of the cross join kernel in the sink (0 without a sink).
    uint32_t Kernel = 0;
    EJoinType JoinType = EJoinType::Inner;
    bool StreamRight = false;

    void Fields(this auto& self, auto& v)
    {
        v(self.Left);
        v(self.Right);
        v(self.Out);
        v(self.Kernel);
        v(self.JoinType);
        v(self.StreamRight);
    }
};

// Skips Offset rows, then passes Limit rows.
struct TLimitNode {
    TPortSpec In;
    TPortSpec Out;
    int64_t Limit = 0;
    int64_t Offset = 0;

    void Fields(this auto& self, auto& v)
    {
        v(self.In);
        v(self.Out);
        v(self.Limit);
        v(self.Offset);
    }
};

// Reads Columns of a parquet file at the row locators of its input.
struct TLateLookupNode {
    TPortSpec In;
    TPortSpec Out;
    std::string Path;
    // File column names the lookup fetches.
    std::vector<std::string> Columns;
    // Index of the locator column in the input.
    int32_t LocatorColumn = 0;

    void Fields(this auto& self, auto& v)
    {
        v(self.In);
        v(self.Out);
        v(self.Path);
        v(self.Columns);
        v(self.LocatorColumn);
    }
};

// Joins the column slices of the lookups, one input per lookup, in order.
struct TLateMergeNode {
    std::vector<TPortSpec> In;
    TPortSpec Out;

    void Fields(this auto& self, auto& v)
    {
        v(self.In);
        v(self.Out);
    }
};

// The spool of a materialized CTE, one segment per lane of each reference.
struct TCteSpoolSpec {
    uint32_t Segments = 0;
    // Of the spooled rows, which a CTE sink sends.
    std::vector<TValueLayout> RowLayouts;

    void Fields(this auto& self, auto& v)
    {
        v(self.Segments);
        v(self.RowLayouts);
    }
};

// The read progress of one CTE reference, shared by its lanes.
struct TCteConsumerStateSpec {
    uint32_t Spool = 0;

    void Fields(this auto& self, auto& v)
    {
        v(self.Spool);
    }
};

// One lane of a CTE producer: deals the batches of In over the segments of the
// spool from Segment on, then finishes its lane of Out, the publish task's input.
struct TCteProducerNode {
    TPortSpec In;
    TPortSpec Out;
    uint32_t Spool = 0;
    uint32_t Segment = 0;

    void Fields(this auto& self, auto& v)
    {
        v(self.In);
        v(self.Out);
        v(self.Spool);
        v(self.Segment);
    }
};

// Seals the spool once every producer lane of In has finished, then finishes
// every consumer lane of Out.
struct TCtePublishNode {
    TPortSpec In;
    TPortSpec Out;
    uint32_t Spool = 0;

    void Fields(this auto& self, auto& v)
    {
        v(self.In);
        v(self.Out);
        v(self.Spool);
    }
};

// One lane of a CTE reference. In is its lane of the publish task's output:
// reference * lanes + lane.
struct TCteConsumerNode {
    TPortSpec In;
    TPortSpec Out;
    uint32_t State = 0;
    // Its lane of the reference. The graph holding it reads segment Lane; that
    // graph's lanes of the reference claim its batches together.
    uint32_t Lane = 0;

    void Fields(this auto& self, auto& v)
    {
        v(self.In);
        v(self.Out);
        v(self.State);
        v(self.Lane);
    }
};

// Sends the batches of Segments of Spool with their segment through code the
// compute actor binds, as they are appended, and finishes once every lane of
// In has finished: every segment this fragment's producer lanes write, or the
// segments of the receiving fragment's consumer lanes.
struct TCteSinkNode {
    std::vector<TPortSpec> In;
    uint32_t Spool = 0;
    std::vector<uint32_t> Segments;

    void Fields(this auto& self, auto& v)
    {
        v(self.In);
        v(self.Spool);
        v(self.Segments);
    }
};

// Appends each batch its code receives to the segment of Spool it was sent
// from, the lane that reads it, seals Spool if Seal and finishes every lane of
// Out.
struct TCteSourceNode {
    std::vector<TPortSpec> Out;
    uint32_t Spool = 0;
    bool Seal = false;

    void Fields(this auto& self, auto& v)
    {
        v(self.Out);
        v(self.Spool);
        v(self.Seal);
    }
};

// A runtime filter of a join: every build lane publishes one partial into it,
// the filter tasks probe it. Created through the binding factory.
struct TRuntimeFilterBindingSpec {
    // Query-scoped.
    uint32_t Id = 0;
    uint32_t ProducerCount = 0;
    uint64_t BloomBytes = 0;

    void Fields(this auto& self, auto& v)
    {
        v(self.Id);
        v(self.ProducerCount);
        v(self.BloomBytes);
    }
};

// Passes the rows of In whose key hash Filter may contain, once the filter is
// published. The build lanes it waits for are the sources of its dependency
// edges, so BindRuntimeFilterTask binds the task to its node.
struct TRuntimeFilterNode {
    TPortSpec In;
    TPortSpec Out;
    // The probe side of a join hash over In's key columns.
    TJoinHashPlanData Hash;
    uint32_t Filter = 0;

    void Fields(this auto& self, auto& v)
    {
        v(self.In);
        v(self.Out);
        v(self.Hash);
        v(self.Filter);
    }
};

// A build lane of Filter: adds the key hashes of In's rows to the filter, passes
// the rows to Out with those hashes and publishes its partial when In ends.
struct TRuntimeFilterBuildNode {
    TPortSpec In;
    TPortSpec Out;
    // The build side of the join hash over In's key columns.
    TJoinHashPlanData Hash;
    uint32_t Filter = 0;
    // The partial carries key ranges, from the key-range entry of the join hash.
    bool KeyRanges = false;

    void Fields(this auto& self, auto& v)
    {
        v(self.In);
        v(self.Out);
        v(self.Hash);
        v(self.Filter);
        v(self.KeyRanges);
    }
};

// Sends the merged partial of Filter's build lanes in this graph, the sources
// of its dependency edges, to a remote fragment through code the compute actor
// binds.
struct TRuntimeFilterSinkNode {
    uint32_t Filter = 0;

    void Fields(this auto& self, auto& v)
    {
        v(self.Filter);
    }
};

// Hands the partial of a remote fragment's build lanes, which its code
// receives, to Filter.
struct TRuntimeFilterSourceNode {
    uint32_t Filter = 0;

    void Fields(this auto& self, auto& v)
    {
        v(self.Filter);
    }
};

struct TSumRunsNode {
    TPortSpec In;
    TPortSpec Out;
    uint32_t Kernel = 0;
    uint32_t KeyWidth = 0;
    uint32_t SumWidth = 0;

    void Fields(this auto& self, auto& v)
    {
        v(self.In);
        v(self.Out);
        v(self.Kernel);
        v(self.KeyWidth);
        v(self.SumWidth);
    }
};

// One lane of HOP: repeats every row of In once per window that holds it.
struct THopNode {
    TPortSpec In;
    TPortSpec Out;
    THopPlanData Plan;

    void Fields(this auto& self, auto& v)
    {
        v(self.In);
        v(self.Out);
        v(self.Plan);
    }
};

using TNodeBody = std::variant<
    TForwardNode, TRemoteSourceNode, TRemoteSinkNode, TSinkWriterNode,
    TParquetScanNode, TOneRowNode, TPipelineNode, TSortNode, TSortMergeNode,
    TWindowNode, THashShuffleNode, THashJoinNode, TRowJoinNode,
    TCrossJoinNode, TLimitNode, TLateLookupNode, TLateMergeNode,
    TCteProducerNode, TCtePublishNode, TCteConsumerNode, TCteSinkNode, TCteSourceNode,
    TGroupingSetsAggregateNode, TRuntimeFilterNode, TRuntimeFilterBuildNode,
    TRuntimeFilterSinkNode, TRuntimeFilterSourceNode,
    TWindowSampleNode, TWindowRouteNode, TWindowRangeNode, TSumRunsNode, THopNode>;

struct TNodeSpec {
    uint64_t ExecStageId = InvalidExecStageId;
    TTaskGroupId TaskGroupId = InvalidTaskGroupId;
    std::string DebugKind;
    std::string DebugLabel;
    std::vector<TFusedStage> FusedStages;
    TNodeBody Body;

    void Fields(this auto& self, auto& v)
    {
        v(self.ExecStageId);
        v(self.TaskGroupId);
        v(self.DebugKind);
        v(self.DebugLabel);
        v(self.FusedStages);
        v(self.Body);
    }
};

struct TEdgeSpec {
    uint32_t Src = 0;
    uint32_t Dst = 0;
    ETaskEdgeKind Kind = ETaskEdgeKind::Rowset;
    // Set for rowset edges only.
    std::optional<uint32_t> Connection;
    uint32_t SrcLane = 0;
    uint32_t DstLane = 0;
    uint32_t ExecInput = 0;

    void Fields(this auto& self, auto& v)
    {
        v(self.Src);
        v(self.Dst);
        v(self.Kind);
        v(self.Connection);
        v(self.SrcLane);
        v(self.DstLane);
        v(self.ExecInput);
    }
};

struct TExternalSpec {
    uint64_t Id = 0;
    uint32_t Node = 0;

    void Fields(this auto& self, auto& v)
    {
        v(self.Id);
        v(self.Node);
    }
};

struct TGraphSpec {
    std::vector<TConnectionSpec> Connections;
    std::vector<TNodeSpec> Nodes;
    // In the order the edges were added.
    std::vector<TEdgeSpec> Edges;
    std::vector<TExternalSpec> Externals;
    // The query's regexes in registration order, so each keeps its id.
    std::vector<NKernel::TRegexSpec> Regexes;
    // Shared by the CTE records, which index them.
    std::vector<TCteSpoolSpec> CteSpools;
    std::vector<TCteConsumerStateSpec> CteConsumerStates;
    // The runtime-filter kernel; required when there are runtime filters.
    std::optional<uint32_t> RuntimeFilterKernel;
    // Shared by the runtime filter and build shuffle records, which index them.
    std::vector<TRuntimeFilterBindingSpec> RuntimeFilterBindings;

    void Fields(this auto& self, auto& v)
    {
        v(self.Connections);
        v(self.Nodes);
        v(self.Edges);
        v(self.Externals);
        v(self.Regexes);
        v(self.CteSpools);
        v(self.CteConsumerStates);
        v(self.RuntimeFilterKernel);
        v(self.RuntimeFilterBindings);
    }
};

std::string SerializeGraphSpec(const TGraphSpec& spec);

// Throws std::runtime_error on truncated or malformed input.
TGraphSpec DeserializeGraphSpec(std::string_view bytes);

// Query objects the node tasks of one graph bind.
struct TNodeTaskContext {
    // Kernel slots by kernel index.
    std::vector<std::shared_ptr<TKernelSlot>> Slots;
    std::shared_ptr<TRuntimeContext> Runtime;
    // The plan's tables by path; a node resolves a path it lacks with `TableResolver`,
    // else opens it with OpenTable.
    std::unordered_map<std::string, std::shared_ptr<const ITable>> Tables;
    TTableResolver TableResolver;
    // Required for SinkWriter nodes.
    ISink* Sink = nullptr;
    // Built from the CTE tables, by index. They keep the spooled rows alive, so
    // a context lives only while its graph is built.
    std::vector<std::shared_ptr<TCteSpool>> CteSpools;
    std::vector<std::shared_ptr<TCteConsumerState>> CteConsumerStates;
    // Created from the runtime filter table, by index.
    std::vector<TRuntimeFilterBinding> RuntimeFilterBindings;
    // By filter index: the producer of the build lanes of a filter that runtime
    // filter sinks send, else null.
    std::vector<std::shared_ptr<TRuntimeFilterExport>> RuntimeFilterExports;
    // By TScanMorselsSpec::Queue: filled by the scan lanes as they are built.
    std::unordered_map<uint32_t, std::shared_ptr<TScanMorselQueue>> ScanMorselQueues;
    // The codes of the interned dictionary columns, one space for all scans of the graph:
    // codes meet only within a graph, as connections between graphs carry no dictionaries.
    std::shared_ptr<TStringCodes> StringCodes;
};

// Builds the CTE spools and consumer states of the tables past those the
// context already holds, so indices match the tables. Throws
// std::runtime_error on a consumer state of an unknown spool.
void AppendCteObjects(
    const std::vector<TCteSpoolSpec>& spools, const std::vector<TCteConsumerStateSpec>& states,
    TNodeTaskContext& context);

// Creates the runtime filters of the table past those the context already
// holds through `factory`, over the context's runtime. Throws
// std::runtime_error on an incomplete binding.
void AppendRuntimeFilterBindings(
    const std::vector<TRuntimeFilterBindingSpec>& filters, IRuntimeFilterBindingFactory& factory,
    TNodeTaskContext& context);

// Builds the task of one node; port connections index `connections`. The
// lowerer builds the tasks of these kinds through this too. A runtime filter
// task stays unbound until BindRuntimeFilterTask, a runtime filter sink until
// TRuntimeFilterSinkTask::BindNode, a scan's runtime filters until
// BindScanRuntimeFilters and its probes until BindScanProbe. Throws
// std::runtime_error on an invalid body.
std::unique_ptr<ITask> MakeNodeTask(
    const TNodeBody& body, const std::vector<IConnection*>& connections, TNodeTaskContext& context);

// Binds the task MakeNodeTask built for `node` to its filter, its hash and the
// graph node `task` that holds it. Throws std::runtime_error on an invalid record.
void BindRuntimeFilterTask(
    const TRuntimeFilterNode& node, TTaskNode& task, const TNodeTaskContext& context);

// Adds the runtime filters of a scan lane, which MakeNodeTask leaves out, to
// the morsel queue of its scan.
void BindScanRuntimeFilters(const TParquetScanNode& node, const TNodeTaskContext& context);

// The scan task MakeNodeTask built for `node`, held by `task`: the task itself, or the one
// the kernel task of its fused pipeline owns.
TSourceTask& ScanTask(const TParquetScanNode& node, TTaskNode& task);

// The kernel task MakeNodeTask built for `node`, held by `task`, when its pipeline ends in a windowed
// aggregate, which drops the late rows of closed windows (TKernelTask::LateWindowRows) and may record
// the windows it closes (TKernelTask::RecordClosedWindows); null otherwise.
TKernelTask* WindowedAggregateTask(const TNodeSpec& node, const TTaskNode& task);

// Binds probe `index` of the scan task MakeNodeTask built for `node`, held by `task`.
void BindScanProbe(
    const TParquetScanNode& node, size_t index, TTaskNode& task, const TNodeTaskContext& context);

// The task of a scan lane that runs `pipeline`: its kernel task, which reads `scan`.
std::unique_ptr<ITask> MakeScanPipelineTask(
    const TScanPipelineSpec& pipeline, std::unique_ptr<TSourceTask> scan, TOutputPort output,
    const TNodeTaskContext& context);

// Builds an unsealed graph: node i has ExecutionSlot i. Remote source and sink
// tasks, runtime filter and CTE sources and sinks among them, have empty code,
// which the compute actor binds. `sink` is required for SinkWriter nodes; `slots` are the
// query's kernel slots by kernel index. The runtime context is rebuilt from the
// spec's regexes and runtime-filter kernel, the CTE objects from its CTE tables,
// and the runtime filters through `filterBindings` (local filters by default).
// Scanned files the spec's tables lack are opened through `tableResolver`, if any.
// Throws std::runtime_error on an invalid spec.
std::unique_ptr<TTaskGraph> MaterializeGraph(
    const TGraphSpec& spec, ISink* sink = nullptr,
    std::vector<std::shared_ptr<TKernelSlot>> slots = {},
    std::shared_ptr<IRuntimeFilterBindingFactory> filterBindings = nullptr,
    TTableResolver tableResolver = {});

// Moves the port of `body` bound to `from` to `to`, as ITask::RebindPort moves
// a task's port. A record's inputs are its In, Left and Right ports, its outputs
// Out. Returns whether a port matched.
bool RebindPort(TNodeBody& body, EPortKind kind, TPortSpec from, TPortSpec to);

// The part of `spec` on `nodes` (ascending node indices), with the connections
// they use; nodes and connections are renumbered in order. The regex, CTE and
// runtime filter tables stay whole, so the records' indices into them hold.
// Throws std::runtime_error on an edge between a node in `nodes` and one outside.
TGraphSpec SubgraphSpec(const TGraphSpec& spec, std::span<const uint32_t> nodes);

// Reads connections, edges and externals from a graph built by MaterializeGraph
// or by hand. The caller supplies the node records, one per graph node in
// order. Externals keep the graph's current order (sorted by id after Seal);
// regexes, CTE and runtime filter tables are left to the caller.
// Throws std::runtime_error for a connection that is not a local one and for a
// rowset edge without a connection.
TGraphSpec ExtractGraphSpec(const TTaskGraph& graph, std::vector<TNodeSpec> nodes);

} // namespace NScheduler
} // namespace NQdb
