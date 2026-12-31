#pragma once

#include <qdb/exec/stage.h>
#include <qdb/exec/instrumentation/operator.h>
#include <qdb/scheduler/connection.h>
#include <qdb/scheduler/task.h>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <functional>
#include <iosfwd>
#include <memory>
#include <span>
#include <string>
#include <vector>

#include <qumir/error.h>

namespace NQdb {
namespace NScheduler {

using TTaskGroupId = uint64_t;
inline constexpr TTaskGroupId InvalidTaskGroupId = 0;

struct TTaskEdge;
enum class ETaskEdgeKind { Rowset, Dependency };

// A stage that runs in a task before the task's own, a step of a pipeline
// (kernel/state/pipeline.oz). Instrumentation reports it as its own stage.
struct TFusedStage {
    TExecStageId ExecStageId = InvalidExecStageId;
    std::string DebugKind;
    // InstrumentationColumnWidths of the rows it hands on.
    std::vector<int64_t> Widths;

    void Fields(this auto& self, auto& v)
    {
        v(self.ExecStageId);
        v(self.DebugKind);
        v(self.Widths);
    }
};

struct TTaskNode {
    size_t ExecutionSlot = 0;
    ITask* Task = nullptr;
    std::unique_ptr<TOperatorInstrumentation> Instrumentation;
    TExecStageId ExecStageId = InvalidExecStageId;
    // Physical grouping within one lowering. Most tasks reuse their ExecStageId here and
    // plumbing takes IDs from a separate counter, so the same ID can appear in two stages.
    // ExecStageId remains the semantic identity; this ID only groups plumbing and lanes.
    TTaskGroupId TaskGroupId = InvalidTaskGroupId;
    std::string DebugKind;
    std::string DebugLabel;
    std::vector<TFusedStage> FusedStages;
    std::vector<TTaskEdge*> Inbound;
    std::vector<TTaskEdge*> Outbound;
    std::atomic<ETaskState> State = ETaskState::Fresh;
    // Outbound edges that keep the node alive (see Retire) and whose consumer is
    // not retired yet; set when the graph is sealed.
    std::atomic<size_t> LiveConsumers = 0;
    // Finished or abandoned (see Retire): the node never runs again.
    std::atomic<bool> Retired = false;
};

struct TTaskEdge {
    TTaskNode* Src = nullptr;
    TTaskNode* Dst = nullptr;
    IConnection* Connection = nullptr;
    ETaskEdgeKind Kind = ETaskEdgeKind::Rowset;
    size_t SrcLane = 0;
    size_t DstLane = 0;
    // Stable semantic-stage input. This is distinct from DstLane: all left
    // join partitions target input 0 and all right partitions target input 1.
    size_t ExecInput = 0;
};

// A root has no rowset output; Graphs() lists the roots of each subgraph.
bool IsRoot(const TTaskNode& node);

// The wake of a neighbour, or an event: an external wake or a producer's finish.
enum class EWake { Neighbour, Event };
struct TWakeup {
    TTaskNode* Node;
    EWake Kind;
};

// Adds the neighbours of `node` to wake after a run that answered `result`, the same ones in every
// scheduler (docs/arch/scheduler_runtime.md, Connections). For the worker that ran the node, before
// another run of the node can start.
//
// Consumers: of the lanes that the run pushed into or finished; all of them after FINISHED, as an
// event. Behind a dependency edge, ITask::TryNotifyDependency decides.
// Producers: those that waited for room in a lane that the run has emptied. After NEED_DATA, of the
// inputs that the node wants (ITask::WantsInput), also those that nobody has woken yet, and all behind
// a dependency edge.
void CollectWakes(const TTaskNode& node, ETaskResult result, std::vector<TWakeup>& wakes);

// Retires a finished node and closes its input lanes (IConnection::Close), which
// wakes a producer that waits for room in one. A producer that is not a root and
// whose consumers are all retired is abandoned and retired the same way, and so on
// upstream: nobody needs its output. A dependency edge into a root does not count:
// the root that waits on an abandoned producer is woken as by its finish.
void Retire(TTaskNode& node, std::vector<TWakeup>& wakes);

// A node woken from outside the graph (e.g. by a remote channel) under `Id`.
struct TExternalNode {
    uint64_t Id = 0;
    TTaskNode* Node = nullptr;
};

// The side of a cut edge whose port moves to the new connection: Dst's input
// for a one-to-one or broadcast cut, Src's output for a gather cut, so the
// gather keeps all its producer lanes.
enum class EReboundPort { SourceOutput, DestinationInput };

// Cuts rowset edges into Src -> SinkTask and SourceTask -> Dst, the sink in
// Src's color and the source in Dst's color: one edge, or edges of one
// connection that share the side that is not rebound. The rebound side of
// Edges[j] moves to lane j of NewConnection. The placeholder tasks come with
// one unbound port per distinct lane of their new edges; Apply binds them.
//
// With a RelayTask, the edges share Src and Src's output is rebound: all its
// ports of the edges move to lane 0 of NewConnection, and the relay, in the
// source's color, reads the source through RelayConnection and writes the
// cut edges' lanes in Src's place.
struct TEdgeSplit {
    std::vector<TTaskEdge*> Edges;
    EReboundPort ReboundPort = EReboundPort::DestinationInput;
    int SinkColor = 0;
    int SourceColor = 0;
    std::unique_ptr<IConnection> NewConnection;
    std::unique_ptr<ITask> SinkTask;
    std::unique_ptr<ITask> SourceTask;
    std::unique_ptr<ITask> RelayTask;
    std::unique_ptr<IConnection> RelayConnection;
};

// Cuts dependency edges that all run from SinkColor to SourceColor into
// Src -> SinkTask for each of their Srcs and SourceTask -> Dst for each Dst, so
// every Dst then waits for every Src: the edges of one runtime filter.
struct TDependencySplit {
    std::vector<TTaskEdge*> Edges;
    int SinkColor = 0;
    int SourceColor = 0;
    std::unique_ptr<ITask> SinkTask;
    std::unique_ptr<ITask> SourceTask;
};

struct TSplitPlan {
    std::vector<TEdgeSplit> Splits;
    std::vector<TDependencySplit> DependencySplits;
};

// A split after Apply: the placeholders and the colors they connect.
struct TCut {
    TTaskNode* Sink = nullptr;
    TTaskNode* Source = nullptr;
    int SinkColor = 0;
    int SourceColor = 0;
    ETaskEdgeKind Kind = ETaskEdgeKind::Rowset;
    // See TEdgeSplit::RelayTask.
    TTaskNode* Relay = nullptr;
};

// A validated, frozen graph; only TTaskGraph::Seal() and Apply() make a non-empty one.
class TSealedTaskGraph {
public:
    TSealedTaskGraph() = default;

    explicit operator bool() const {
        return !Graphs_.empty();
    }

    // See TTaskGraph::Graphs().
    std::span<const std::vector<TTaskNode*>> Graphs() const {
        return Graphs_;
    }

    // See TTaskGraph::Cuts().
    std::span<const TCut> Cuts() const {
        return Cuts_;
    }

    size_t TaskCount() const {
        return TaskCount_;
    }

    // The node marked external under `id`, or nullptr.
    TTaskNode* ExternalNode(uint64_t id) const;

private:
    friend class TTaskGraph;

    TSealedTaskGraph(
        std::span<const std::vector<TTaskNode*>> graphs,
        size_t taskCount,
        std::span<const TExternalNode> externals,
        std::span<const TCut> cuts)
        : Graphs_(graphs)
        , TaskCount_(taskCount)
        , Externals_(externals)
        , Cuts_(cuts)
    {}

    std::span<const std::vector<TTaskNode*>> Graphs_;
    size_t TaskCount_ = 0;
    // Sorted by Id.
    std::span<const TExternalNode> Externals_;
    std::span<const TCut> Cuts_;
};

class TTaskGraph {
public:
    TTaskNode& AddNode(ITask& task);
    TTaskNode& AddOwnedNode(std::unique_ptr<ITask> task);
    // Gives the owned task of `node` to `wrap`; the node runs the task wrap returns instead.
    void WrapTask(TTaskNode& node, const std::function<std::unique_ptr<ITask>(std::unique_ptr<ITask>)>& wrap);
    IConnection& AddConnection(std::unique_ptr<IConnection> connection);
    // Drops `connection`, which no edge and no task port uses; the connections after it move
    // down by one id.
    void RemoveConnection(IConnection& connection);

    TTaskEdge& AddEdge(
        TTaskNode& src,
        TTaskNode& dst,
        IConnection& connection,
        size_t srcLane = 0,
        size_t dstLane = 0,
        size_t execInput = 0);

    TTaskEdge& AddOwnedEdge(
        TTaskNode& src,
        TTaskNode& dst,
        std::unique_ptr<IConnection> connection,
        size_t srcLane = 0,
        size_t dstLane = 0,
        size_t execInput = 0);

    // Carries wakeups and demand, but no rowsets or exec-stage input.
    TTaskEdge& AddDependencyEdge(TTaskNode& producer, TTaskNode& consumer);

    // Names a node that is woken from outside the graph; ids must be unique.
    void MarkExternal(TTaskNode& node, uint64_t id);

    // Builds adjacency, validates and freezes the graph.
    std::expected<TSealedTaskGraph, NQumir::TError> Seal();
    // Cuts the plan's edges of a sealed graph, once, into one subgraph per color
    // (0..K-1). Throws std::logic_error on a bad plan, then the graph may only be
    // destroyed. Sealed views taken before Apply become invalid.
    TSealedTaskGraph Apply(TSplitPlan&& plan);
    void SetConnectionStatsEnabled(bool enabled);
    void Print(std::ostream& out) const;
    void PrintConnectionStats(std::ostream& out) const;

    const std::vector<std::unique_ptr<TTaskNode>>& Nodes() const;
    const std::vector<std::unique_ptr<TTaskEdge>>& Edges() const;
    const std::vector<TTaskNode*>& Leaves() const;
    // The subgraphs, each given by its roots (nodes without a rowset output) in
    // ExecutionSlot order. Seal() makes one of all roots; Apply() makes one per
    // color, so Graphs()[c] is the fragment of color c.
    const std::vector<std::vector<TTaskNode*>>& Graphs() const;
    // The cuts of Apply() in plan order, the rowset ones first; empty if not split.
    // Cut i's sink and source are external under base + 2i and base + 2i + 1,
    // base = past the largest old id.
    std::span<const TCut> Cuts() const;
    // Owned connections in creation order.
    std::span<const std::unique_ptr<IConnection>> Connections() const;
    // Marked nodes; sorted by id once the graph is sealed.
    std::span<const TExternalNode> Externals() const;

private:
    void CheckMutable() const;
    void Build();
    std::expected<void, NQumir::TError> Validate() const;

    // Task-local observers and ports remain valid through task destruction.
    std::vector<std::unique_ptr<TTaskNode>> Nodes_;
    std::vector<std::unique_ptr<IConnection>> OwnedConnections_;
    std::vector<std::unique_ptr<ITask>> OwnedTasks_;
    std::vector<std::unique_ptr<TTaskEdge>> Edges_;
    std::vector<TTaskNode*> Leaves_;
    std::vector<TExternalNode> Externals_;
    std::vector<TCut> Cuts_;
    std::vector<std::vector<TTaskNode*>> Graphs_;
    bool Sealed_ = false;
    bool Split_ = false;
};

} // namespace NScheduler
} // namespace NQdb
