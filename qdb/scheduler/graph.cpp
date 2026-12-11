#include <qdb/scheduler/graph.h>

#include <qdb/scheduler/port.h>

#include <algorithm>
#include <cassert>
#include <deque>
#include <format>
#include <map>
#include <numeric>
#include <optional>
#include <ostream>
#include <ranges>
#include <set>
#include <stdexcept>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace NQdb {
namespace NScheduler {
namespace {

bool IsRowsetEdge(const TTaskEdge* edge) {
    return edge->Kind == ETaskEdgeKind::Rowset;
}

// A root retires only when it finishes, so through a dependency edge it would
// keep a producer alive after the readers of its output are gone.
bool KeepsProducerAlive(const TTaskEdge* edge) {
    return IsRowsetEdge(edge) || !IsRoot(*edge->Dst);
}

const char* ConnectionKindName(EConnectionKind kind) {
    switch (kind) {
        case EConnectionKind::OneToOne:
            return "one-to-one";
        case EConnectionKind::Gather:
            return "gather";
        case EConnectionKind::Broadcast:
            return "broadcast";
    }
    return "unknown";
}

void Rebind(TTaskNode& node, const TPortRebind& rebind) {
    if (!node.Task->RebindPort(rebind)) {
        throw std::logic_error(std::format(
            "split plan: task n{} has no {} port to rebind",
            node.ExecutionSlot,
            rebind.Kind == EPortKind::Input ? "input" : "output"));
    }
}

// Replaces the split's edges, all from Src, by Src -> sink, source -> relay and
// relay -> each Dst. The relay takes Src's lane in the cut edges' connections.
TTaskNode& AddRelay(
    TTaskGraph& graph,
    TEdgeSplit& split,
    IConnection& connection,
    TTaskNode& sink,
    TTaskNode& source,
    std::vector<std::unique_ptr<TTaskEdge>>& edges,
    std::vector<std::optional<int>>& colors)
{
    auto& src = *split.Edges.front()->Src;
    auto& relayConnection = graph.AddConnection(std::move(split.RelayConnection));
    auto& relay = graph.AddOwnedNode(std::move(split.RelayTask));
    relay.ExecStageId = src.ExecStageId;
    relay.TaskGroupId = src.TaskGroupId;
    relay.DebugKind = src.DebugKind;
    relay.DebugLabel = src.DebugLabel;
    colors.resize(graph.Nodes().size());
    colors[relay.ExecutionSlot] = split.SourceColor;

    Rebind(sink, {.Kind = EPortKind::Input, .To = &connection});
    Rebind(source, {.Kind = EPortKind::Output, .To = &relayConnection});
    Rebind(relay, {.Kind = EPortKind::Input, .To = &relayConnection});
    edges.push_back(std::make_unique<TTaskEdge>(TTaskEdge{.Src = &src, .Dst = &sink, .Connection = &connection}));
    edges.push_back(std::make_unique<TTaskEdge>(
        TTaskEdge{.Src = &source, .Dst = &relay, .Connection = &relayConnection}));
    for (const auto* edge : split.Edges) {
        Rebind(src, {
            .Kind = EPortKind::Output,
            .From = edge->Connection,
            .FromLane = edge->SrcLane,
            .To = &connection,
        });
        Rebind(relay, {.Kind = EPortKind::Output, .To = edge->Connection, .ToLane = edge->SrcLane});
        auto relayEdge = std::make_unique<TTaskEdge>(*edge);
        relayEdge->Src = &relay;
        edges.push_back(std::move(relayEdge));
    }
    return relay;
}

// The rowset input of a task that reads a broadcast, else null.
const TTaskEdge* BroadcastInput(const TTaskNode& node) {
    const auto it = std::ranges::find_if(node.Inbound, [](const TTaskEdge* edge) {
        return IsRowsetEdge(edge) && edge->Connection->Kind() == EConnectionKind::Broadcast;
    });
    return it == node.Inbound.end() ? nullptr : *it;
}

// Replaces the split's edges, all from Src, by producer -> sink through a new
// lane of Src's input broadcast, source -> replica and replica -> each Dst.
// The replica takes Src's lane in the cut edges' connections.
TTaskNode& AddReplica(
    TTaskGraph& graph,
    TEdgeSplit& split,
    IConnection& connection,
    TTaskNode& sink,
    TTaskNode& source,
    std::vector<std::unique_ptr<TTaskEdge>>& edges,
    std::vector<std::optional<int>>& colors)
{
    auto& src = *split.Edges.front()->Src;
    const auto& input = *BroadcastInput(src);
    auto& broadcast = *input.Connection;
    const auto lane = broadcast.DstCount();
    broadcast.Resize(broadcast.SrcCount(), lane + 1);
    auto& replica = graph.AddOwnedNode(std::move(split.RelayTask));
    replica.ExecStageId = src.ExecStageId;
    replica.TaskGroupId = src.TaskGroupId;
    replica.DebugKind = src.DebugKind;
    replica.DebugLabel = src.DebugLabel;
    colors.resize(graph.Nodes().size());
    colors[replica.ExecutionSlot] = split.SourceColor;

    Rebind(sink, {.Kind = EPortKind::Input, .To = &broadcast, .ToLane = lane});
    Rebind(source, {.Kind = EPortKind::Output, .To = &connection});
    Rebind(replica, {.Kind = EPortKind::Input, .To = &connection});
    edges.push_back(std::make_unique<TTaskEdge>(TTaskEdge{
        .Src = input.Src, .Dst = &sink, .Connection = &broadcast, .SrcLane = input.SrcLane, .DstLane = lane}));
    edges.push_back(std::make_unique<TTaskEdge>(
        TTaskEdge{.Src = &source, .Dst = &replica, .Connection = &connection, .ExecInput = input.ExecInput}));
    std::set<std::pair<const IConnection*, size_t>> outputs;
    for (const auto* edge : split.Edges) {
        if (outputs.emplace(edge->Connection, edge->SrcLane).second) {
            Rebind(replica, {.Kind = EPortKind::Output, .To = edge->Connection, .ToLane = edge->SrcLane});
        }
        auto replicaEdge = std::make_unique<TTaskEdge>(*edge);
        replicaEdge->Src = &replica;
        edges.push_back(std::move(replicaEdge));
    }
    return replica;
}

// Replaces split.Edges by Src -> sink and source -> Dst. The new edges start
// as copies of the cut ones; the rebound side of edge j then uses lane j of the
// new connection.
TCut Cut(
    TTaskGraph& graph,
    TEdgeSplit& split,
    std::vector<std::unique_ptr<TTaskEdge>>& edges,
    std::vector<std::optional<int>>& colors)
{
    auto& connection = graph.AddConnection(std::move(split.NewConnection));
    auto& sink = graph.AddOwnedNode(std::move(split.SinkTask));
    sink.DebugKind = "remote-sink";
    auto& source = graph.AddOwnedNode(std::move(split.SourceTask));
    source.DebugKind = "remote-source";
    colors.resize(graph.Nodes().size());
    colors[sink.ExecutionSlot] = split.SinkColor;
    colors[source.ExecutionSlot] = split.SourceColor;
    TCut cut{.Sink = &sink, .Source = &source, .SinkColor = split.SinkColor, .SourceColor = split.SourceColor};
    if (split.Replica) {
        cut.Relay = &AddReplica(graph, split, connection, sink, source, edges, colors);
        return cut;
    }
    if (split.RelayTask) {
        cut.Relay = &AddRelay(graph, split, connection, sink, source, edges, colors);
        return cut;
    }

    // One placeholder port per distinct lane: a gather's sink reads one lane
    // of the new connection, a broadcast's source writes one.
    std::set<std::pair<const IConnection*, size_t>> sinkLanes;
    std::set<std::pair<const IConnection*, size_t>> sourceLanes;
    for (size_t lane = 0; lane < split.Edges.size(); ++lane) {
        const auto& edge = *split.Edges[lane];
        auto sinkEdge = std::make_unique<TTaskEdge>(edge);
        sinkEdge->Dst = &sink;
        sinkEdge->ExecInput = 0;
        auto sourceEdge = std::make_unique<TTaskEdge>(edge);
        sourceEdge->Src = &source;
        if (split.ReboundPort == EReboundPort::SourceOutput) {
            Rebind(*edge.Src, {
                .Kind = EPortKind::Output,
                .From = edge.Connection,
                .FromLane = edge.SrcLane,
                .To = &connection,
                .ToLane = lane,
            });
            sinkEdge->Connection = &connection;
            sinkEdge->SrcLane = lane;
            sinkEdge->DstLane = 0;
        } else {
            Rebind(*edge.Dst, {
                .Kind = EPortKind::Input,
                .From = edge.Connection,
                .FromLane = edge.DstLane,
                .To = &connection,
                .ToLane = lane,
            });
            sourceEdge->Connection = &connection;
            sourceEdge->SrcLane = 0;
            sourceEdge->DstLane = lane;
        }
        if (sinkLanes.emplace(sinkEdge->Connection, sinkEdge->DstLane).second) {
            Rebind(sink, {.Kind = EPortKind::Input, .To = sinkEdge->Connection, .ToLane = sinkEdge->DstLane});
        }
        if (sourceLanes.emplace(sourceEdge->Connection, sourceEdge->SrcLane).second) {
            Rebind(source, {.Kind = EPortKind::Output, .To = sourceEdge->Connection, .ToLane = sourceEdge->SrcLane});
        }
        edges.push_back(std::move(sinkEdge));
        edges.push_back(std::move(sourceEdge));
    }
    return cut;
}

// Replaces split.Edges by Src -> sink for each distinct Src and source -> Dst
// for each distinct Dst.
TCut CutDependencies(
    TTaskGraph& graph,
    TDependencySplit& split,
    std::vector<std::unique_ptr<TTaskEdge>>& edges,
    std::vector<std::optional<int>>& colors)
{
    auto& sink = graph.AddOwnedNode(std::move(split.SinkTask));
    sink.DebugKind = "runtime-filter-sink";
    auto& source = graph.AddOwnedNode(std::move(split.SourceTask));
    source.DebugKind = "runtime-filter-source";
    colors.resize(graph.Nodes().size());
    colors[sink.ExecutionSlot] = split.SinkColor;
    colors[source.ExecutionSlot] = split.SourceColor;

    auto add = [&](TTaskNode& src, TTaskNode& dst) {
        edges.push_back(std::make_unique<TTaskEdge>(TTaskEdge{
            .Src = &src, .Dst = &dst, .Kind = ETaskEdgeKind::Dependency}));
    };
    std::unordered_set<const TTaskNode*> srcs;
    std::unordered_set<const TTaskNode*> dsts;
    for (const auto* edge : split.Edges) {
        if (srcs.insert(edge->Src).second) {
            add(*edge->Src, sink);
        }
    }
    for (const auto* edge : split.Edges) {
        if (dsts.insert(edge->Dst).second) {
            add(source, *edge->Dst);
        }
    }
    return {
        .Sink = &sink,
        .Source = &source,
        .SinkColor = split.SinkColor,
        .SourceColor = split.SourceColor,
        .Kind = ETaskEdgeKind::Dependency,
    };
}

// Union-find over rowset edges: each piece takes the color of its remote
// sinks and sources. A dependency edge is a scheduling gate within one
// fragment, so one between colors must have been cut.
std::vector<std::vector<TTaskNode*>> GroupByColor(
    const std::vector<std::unique_ptr<TTaskNode>>& nodes,
    const std::vector<std::unique_ptr<TTaskEdge>>& edges,
    const std::vector<std::optional<int>>& colors)
{
    std::vector<size_t> parent(nodes.size());
    std::iota(parent.begin(), parent.end(), size_t{0});
    auto find = [&](size_t slot) {
        while (parent[slot] != slot) {
            parent[slot] = parent[parent[slot]];
            slot = parent[slot];
        }
        return slot;
    };
    for (const auto& edge : edges) {
        if (IsRowsetEdge(edge.get())) {
            parent[find(edge->Src->ExecutionSlot)] = find(edge->Dst->ExecutionSlot);
        }
    }

    std::vector<std::optional<int>> pieceColors(nodes.size());
    for (size_t slot = 0; slot < colors.size(); ++slot) {
        if (!colors[slot]) {
            continue;
        }
        auto& pieceColor = pieceColors[find(slot)];
        if (pieceColor && *pieceColor != *colors[slot]) {
            throw std::logic_error(std::format(
                "split plan gives one subgraph colors {} and {}", *pieceColor, *colors[slot]));
        }
        pieceColor = colors[slot];
    }
    auto colorOf = [&](const TTaskNode& node) {
        const auto& color = pieceColors[find(node.ExecutionSlot)];
        if (!color) {
            throw std::logic_error(std::format(
                "split plan leaves task n{} without a color", node.ExecutionSlot));
        }
        return *color;
    };

    for (const auto& edge : edges) {
        if (!IsRowsetEdge(edge.get()) && colorOf(*edge->Src) != colorOf(*edge->Dst)) {
            throw std::logic_error(std::format(
                "split plan: dependency edge n{} -> n{} crosses colors {} and {}",
                edge->Src->ExecutionSlot,
                edge->Dst->ExecutionSlot,
                colorOf(*edge->Src),
                colorOf(*edge->Dst)));
        }
    }

    std::map<int, std::vector<TTaskNode*>> roots;
    for (const auto& node : nodes) {
        const int color = colorOf(*node);
        if (IsRoot(*node)) {
            roots[color].push_back(node.get());
        }
    }
    std::vector<std::vector<TTaskNode*>> graphs;
    for (auto& [color, colorRoots] : roots) {
        graphs.push_back(std::move(colorRoots));
    }
    return graphs;
}

// `node` reads no more input: closes its lanes, so a broadcast feeds only its other
// consumers, and abandons each producer it was the last live consumer of.
void ReleaseInputs(const TTaskNode& node, const std::function<void(TTaskNode&)>& abandoned) {
    for (auto* edge : node.Inbound) {
        if (IsRowsetEdge(edge)) {
            edge->Connection->Close(edge->DstLane);
        }
        if (!KeepsProducerAlive(edge)) {
            continue;
        }
        auto& producer = *edge->Src;
        if (producer.LiveConsumers.fetch_sub(1, std::memory_order_acq_rel) == 1
            && !IsRoot(producer)
            && !producer.Retired.exchange(true, std::memory_order_acq_rel))
        {
            ReleaseInputs(producer, abandoned);
            if (abandoned) {
                abandoned(producer);
            }
        }
    }
}

} // namespace

bool IsRoot(const TTaskNode& node) {
    return std::ranges::none_of(node.Outbound, IsRowsetEdge);
}

void Retire(TTaskNode& node, const std::function<void(TTaskNode&)>& abandoned) {
    if (!node.Retired.exchange(true, std::memory_order_acq_rel)) {
        ReleaseInputs(node, abandoned);
    }
}

TTaskNode& TTaskGraph::AddNode(ITask& task) {
    CheckMutable();
    auto node = std::make_unique<TTaskNode>();
    node->Task = &task;
    node->ExecutionSlot = Nodes_.size();
    auto* ptr = node.get();
    Nodes_.push_back(std::move(node));
    return *ptr;
}

TTaskNode& TTaskGraph::AddOwnedNode(std::unique_ptr<ITask> task) {
    CheckMutable();
    auto* ptr = task.get();
    OwnedTasks_.push_back(std::move(task));
    return AddNode(*ptr);
}

void TTaskGraph::MarkExternal(TTaskNode& node, uint64_t id) {
    CheckMutable();
    if (std::ranges::none_of(Nodes_, [&](const auto& owned) { return owned.get() == &node; })) {
        throw std::logic_error("cannot mark a node from another task graph as external");
    }
    Externals_.push_back({id, &node});
}

TTaskNode* TSealedTaskGraph::ExternalNode(uint64_t id) const {
    auto it = std::ranges::lower_bound(Externals_, id, {}, &TExternalNode::Id);
    return it != Externals_.end() && it->Id == id ? it->Node : nullptr;
}

IConnection& TTaskGraph::AddConnection(std::unique_ptr<IConnection> connection) {
    CheckMutable();
    auto* ptr = connection.get();
    connection->SetId(OwnedConnections_.size());
    OwnedConnections_.push_back(std::move(connection));
    return *ptr;
}

TTaskEdge& TTaskGraph::AddEdge(
    TTaskNode& src,
    TTaskNode& dst,
    IConnection& connection,
    size_t srcLane,
    size_t dstLane,
    size_t execInput)
{
    CheckMutable();
    auto edge = std::make_unique<TTaskEdge>();
    edge->Src = &src;
    edge->Dst = &dst;
    edge->Connection = &connection;
    edge->SrcLane = srcLane;
    edge->DstLane = dstLane;
    edge->ExecInput = execInput;
    auto* ptr = edge.get();
    Edges_.push_back(std::move(edge));
    return *ptr;
}

TTaskEdge& TTaskGraph::AddOwnedEdge(
    TTaskNode& src,
    TTaskNode& dst,
    std::unique_ptr<IConnection> connection,
    size_t srcLane,
    size_t dstLane,
    size_t execInput)
{
    CheckMutable();
    if (!connection) {
        auto edge = std::make_unique<TTaskEdge>();
        edge->Src = &src;
        edge->Dst = &dst;
        edge->SrcLane = srcLane;
        edge->DstLane = dstLane;
        edge->ExecInput = execInput;
        auto* ptr = edge.get();
        Edges_.push_back(std::move(edge));
        return *ptr;
    }

    auto& stored = AddConnection(std::move(connection));
    return AddEdge(src, dst, stored, srcLane, dstLane, execInput);
}

TTaskEdge& TTaskGraph::AddDependencyEdge(
    TTaskNode& producer, TTaskNode& consumer)
{
    CheckMutable();
    auto edge = std::make_unique<TTaskEdge>();
    edge->Src = &producer;
    edge->Dst = &consumer;
    edge->Kind = ETaskEdgeKind::Dependency;
    auto* ptr = edge.get();
    Edges_.push_back(std::move(edge));
    return *ptr;
}

void TTaskGraph::Build() {
    Leaves_.clear();

    for (auto& node : Nodes_) {
        node->Inbound.clear();
        node->Outbound.clear();
        node->State.store(ETaskState::Idle, std::memory_order_release);
        node->Retired.store(false, std::memory_order_release);
    }

    // Validate() and ExternalNode() rely on Externals_ being sorted by id.
    std::ranges::stable_sort(Externals_, {}, &TExternalNode::Id);

    for (auto& edge : Edges_) {
        edge->Src->Outbound.push_back(edge.get());
        edge->Dst->Inbound.push_back(edge.get());
    }

    for (auto& node : Nodes_) {
        node->LiveConsumers.store(
            std::ranges::count_if(node->Outbound, KeepsProducerAlive), std::memory_order_release);
        if (std::ranges::none_of(node->Inbound, IsRowsetEdge)) {
            Leaves_.push_back(node.get());
        }
    }
}

std::expected<TSealedTaskGraph, NQumir::TError> TTaskGraph::Seal() {
    if (!Sealed_) {
        Build();
        if (auto valid = Validate(); !valid) {
            return std::unexpected(std::move(valid.error()));
        }
        // One subgraph of all roots; only Apply() splits it.
        Graphs_.assign(1, {});
        for (const auto& node : Nodes_) {
            if (IsRoot(*node)) {
                Graphs_.front().push_back(node.get());
            }
        }
        Sealed_ = true;
    }
    return TSealedTaskGraph(Graphs_, Nodes_.size(), Externals_, Cuts_);
}

TSealedTaskGraph TTaskGraph::Apply(TSplitPlan&& plan) {
    if (!Sealed_) {
        throw std::logic_error("split plan applies only to a sealed task graph");
    }
    if (plan.Splits.empty() && plan.DependencySplits.empty()) {
        return TSealedTaskGraph(Graphs_, Nodes_.size(), Externals_, Cuts_);
    }
    if (Split_) {
        throw std::logic_error("task graph is already split");
    }
    // Each rowset edge maps to its split's index.
    std::unordered_map<const TTaskEdge*, size_t> splits;
    std::set<int> planColors;
    for (size_t i = 0; i < plan.Splits.size(); ++i) {
        const auto& split = plan.Splits[i];
        if (split.Edges.empty() || std::ranges::find(split.Edges, nullptr) != split.Edges.end()
            || !split.NewConnection || !split.SinkTask || !split.SourceTask)
        {
            throw std::logic_error("split plan has an incomplete split");
        }
        const auto* src = split.Edges.front()->Src;
        const bool sharedSrc = std::ranges::all_of(split.Edges, [&](const auto* edge) { return edge->Src == src; });
        if (split.Replica && (!split.RelayTask || !sharedSrc || !BroadcastInput(*src))) {
            throw std::logic_error("split plan replicates edges that do not share a Src reading a broadcast");
        }
        if (!split.Replica && split.RelayTask
            && (!split.RelayConnection || split.ReboundPort != EReboundPort::SourceOutput || !sharedSrc))
        {
            throw std::logic_error("split plan relays edges that do not share their rebound Src");
        }
        for (const auto* edge : split.Edges) {
            if (!IsRowsetEdge(edge)) {
                throw std::logic_error("split plan cuts a dependency edge as a rowset edge");
            }
            if (!splits.emplace(edge, i).second) {
                throw std::logic_error("split plan cuts one edge twice");
            }
        }
        planColors.insert(split.SinkColor);
        planColors.insert(split.SourceColor);
    }
    // Each dependency edge maps to its split's index past the rowset cuts.
    std::unordered_map<const TTaskEdge*, size_t> dependencySplits;
    for (size_t i = 0; i < plan.DependencySplits.size(); ++i) {
        const auto& split = plan.DependencySplits[i];
        if (split.Edges.empty() || !split.SinkTask || !split.SourceTask) {
            throw std::logic_error("split plan has an incomplete dependency split");
        }
        for (const auto* edge : split.Edges) {
            if (!edge || IsRowsetEdge(edge)) {
                throw std::logic_error("split plan cuts a rowset edge as a dependency edge");
            }
            if (!dependencySplits.emplace(edge, plan.Splits.size() + i).second) {
                throw std::logic_error("split plan cuts one edge twice");
            }
        }
        planColors.insert(split.SinkColor);
        planColors.insert(split.SourceColor);
    }
    if (*planColors.begin() != 0 || *planColors.rbegin() != static_cast<int>(planColors.size()) - 1) {
        throw std::logic_error("split plan colors must be 0..K-1 without gaps");
    }
    const auto known = std::ranges::count_if(Edges_, [&](const auto& edge) {
        return splits.contains(edge.get()) || dependencySplits.contains(edge.get());
    });
    if (static_cast<size_t>(known) != splits.size() + dependencySplits.size()) {
        throw std::logic_error("split plan cuts an edge of another task graph");
    }

    Sealed_ = false;
    uint64_t externalBase = Externals_.empty() ? 0 : Externals_.back().Id + 1;
    Cuts_.resize(plan.Splits.size() + plan.DependencySplits.size());
    std::vector<std::optional<int>> colors(Nodes_.size());
    std::vector<std::unique_ptr<TTaskEdge>> edges;
    edges.reserve(Edges_.size() + splits.size());
    auto addCut = [&](size_t index, const TCut& cut) {
        Cuts_[index] = cut;
        Externals_.push_back({externalBase + 2 * index, cut.Sink});
        Externals_.push_back({externalBase + 2 * index + 1, cut.Source});
    };
    // A split's new edges take the place of its first edge.
    for (auto& edge : Edges_) {
        if (auto it = splits.find(edge.get()); it != splits.end()) {
            const auto index = it->second;
            if (!Cuts_[index].Sink) {
                addCut(index, Cut(*this, plan.Splits[index], edges, colors));
            }
        } else if (auto found = dependencySplits.find(edge.get()); found != dependencySplits.end()) {
            const auto index = found->second;
            if (!Cuts_[index].Sink) {
                addCut(index, CutDependencies(*this, plan.DependencySplits[index - plan.Splits.size()], edges, colors));
            }
        } else {
            edges.push_back(std::move(edge));
        }
    }
    Edges_ = std::move(edges);
    Build();
    if (auto valid = Validate(); !valid) {
        throw std::logic_error(std::string("split plan breaks the task graph: ") + valid.error().what());
    }
    Graphs_ = GroupByColor(Nodes_, Edges_, colors);
    Split_ = true;
    Sealed_ = true;
    return TSealedTaskGraph(Graphs_, Nodes_.size(), Externals_, Cuts_);
}

void TTaskGraph::CheckMutable() const {
    if (Sealed_) {
        throw std::logic_error("cannot modify a sealed task graph");
    }
}

std::expected<void, NQumir::TError> TTaskGraph::Validate() const {
    if (Nodes_.empty()) {
        return std::unexpected(NQumir::TError("task graph is empty"));
    }

    std::unordered_set<const TTaskNode*> nodes;
    nodes.reserve(Nodes_.size());
    size_t leafCount = 0;
    for (auto& node : Nodes_) {
        if (!node->Task) {
            return std::unexpected(NQumir::TError("task graph contains a node without a task"));
        }
        nodes.insert(node.get());
        if (std::ranges::none_of(node->Inbound, IsRowsetEdge)) {
            ++leafCount;
        }
    }

    assert(std::ranges::is_sorted(Externals_, {}, &TExternalNode::Id));
    for (size_t i = 1; i < Externals_.size(); ++i) {
        if (Externals_[i].Id == Externals_[i - 1].Id) {
            return std::unexpected(NQumir::TError(std::format(
                "task graph has duplicate external node id {}", Externals_[i].Id)));
        }
    }

    if (leafCount == 0) {
        return std::unexpected(NQumir::TError("task graph has no source leaf"));
    }

    for (auto& edge : Edges_) {
        if (!edge->Src || !edge->Dst) {
            return std::unexpected(NQumir::TError("task graph contains an edge without endpoints"));
        }
        if (!nodes.contains(edge->Src) || !nodes.contains(edge->Dst)) {
            return std::unexpected(NQumir::TError("task graph contains an edge with unknown endpoints"));
        }
        if (edge->Kind == ETaskEdgeKind::Dependency) {
            if (edge->Connection) {
                return std::unexpected(NQumir::TError("dependency edge must not carry a rowset connection"));
            }
            continue;
        }
        if (!edge->Connection) {
            return std::unexpected(NQumir::TError("task graph contains an edge without a connection"));
        }
        if (edge->SrcLane >= edge->Connection->SrcCount()) {
            return std::unexpected(NQumir::TError("task graph contains an invalid source lane id"));
        }
        if (edge->DstLane >= edge->Connection->DstCount()) {
            return std::unexpected(NQumir::TError("task graph contains an invalid destination lane id"));
        }
    }

    // A dependency edge must not turn a data-flow DAG into a scheduling cycle
    // (a probe cannot gate its own build-side producer). An acyclic graph has
    // a root downstream of every node, so a run from the roots pulls every task.
    std::unordered_map<const TTaskNode*, size_t> pending;
    for (const auto& node : Nodes_) {
        pending.emplace(node.get(), node->Inbound.size());
    }
    std::deque<const TTaskNode*> ready;
    for (const auto& [node, count] : pending) {
        if (count == 0) {
            ready.push_back(node);
        }
    }
    size_t visited = 0;
    while (!ready.empty()) {
        const auto* node = ready.front();
        ready.pop_front();
        ++visited;
        for (const auto* edge : node->Outbound) {
            if (--pending.at(edge->Dst) == 0) {
                ready.push_back(edge->Dst);
            }
        }
    }
    if (visited != Nodes_.size()) {
        return std::unexpected(NQumir::TError("task graph contains a scheduling cycle"));
    }

    return {};
}

void TTaskGraph::SetConnectionStatsEnabled(bool enabled) {
    for (auto& connection : OwnedConnections_) {
        connection->SetStatsEnabled(enabled);
    }
}

void TTaskGraph::Print(std::ostream& out) const {
    std::unordered_map<const TTaskNode*, size_t> nodeIds;
    nodeIds.reserve(Nodes_.size());
    for (size_t i = 0; i < Nodes_.size(); ++i) {
        nodeIds.emplace(Nodes_[i].get(), i);
    }

    out << "nodes: " << Nodes_.size()
        << ", edges: " << Edges_.size()
        << ", connections: " << OwnedConnections_.size() << "\n";
    out << "leaves:";
    for (auto* leaf : Leaves_) {
        out << " n" << nodeIds[leaf];
    }
    out << "\n";
    for (size_t i = 0; i < Graphs_.size(); ++i) {
        out << "graph g" << i << " roots:";
        for (auto* root : Graphs_[i]) {
            out << " n" << nodeIds[root];
        }
        out << "\n";
    }

    for (size_t i = 0; i < OwnedConnections_.size(); ++i) {
        const auto& conn = OwnedConnections_[i];
        out << "conn c" << i
            << " " << (conn->DebugName().empty() ? "-" : conn->DebugName())
            << " " << ConnectionKindName(conn->Kind())
            << " src=" << conn->SrcCount()
            << " dst=" << conn->DstCount() << "\n";
    }

    for (size_t i = 0; i < Nodes_.size(); ++i) {
        const auto& node = Nodes_[i];
        out << "node n" << i
            << " in=" << node->Inbound.size()
            << " out=" << node->Outbound.size();
        if (!node->DebugKind.empty()) {
            out << " kind=" << node->DebugKind;
        }
        out << "\n";
    }

    for (size_t i = 0; i < Edges_.size(); ++i) {
        const auto& edge = Edges_[i];
        if (edge->Kind == ETaskEdgeKind::Dependency) {
            out << "dependency n" << nodeIds[edge->Src]
                << " -> n" << nodeIds[edge->Dst] << "\n";
            continue;
        }
        auto maybeId = edge->Connection->Id();
        out << "edge e" << i
            << " n" << nodeIds[edge->Src]
            << "[" << edge->SrcLane << "] -> n"
            << nodeIds[edge->Dst]
            << "[" << edge->DstLane << "] via c";
        if (!maybeId) {
            out << "?";
        } else {
            out << *maybeId;
        }
        out << "\n";
    }
}

void TTaskGraph::PrintConnectionStats(std::ostream& out) const {
    for (size_t i = 0; i < OwnedConnections_.size(); ++i) {
        const auto& conn = OwnedConnections_[i];
        auto stats = conn->Stats();
        out << "conn c" << i
            << " " << (conn->DebugName().empty() ? "-" : conn->DebugName())
            << " " << ConnectionKindName(conn->Kind())
            << " pushed=" << stats.Pushed
            << " popped=" << stats.Popped
            << " finished=" << stats.Finished
            << " blocked_push=" << stats.BlockedPush
            << " empty_fetch=" << stats.EmptyFetch
            << " finished_fetch=" << stats.FinishedFetch
            << "\n";
    }
}

std::span<const std::unique_ptr<IConnection>> TTaskGraph::Connections() const {
    return OwnedConnections_;
}

std::span<const TCut> TTaskGraph::Cuts() const {
    return Cuts_;
}

std::span<const TExternalNode> TTaskGraph::Externals() const {
    return Externals_;
}

const std::vector<std::unique_ptr<TTaskNode>>& TTaskGraph::Nodes() const {
    return Nodes_;
}

const std::vector<std::unique_ptr<TTaskEdge>>& TTaskGraph::Edges() const {
    return Edges_;
}

const std::vector<TTaskNode*>& TTaskGraph::Leaves() const {
    return Leaves_;
}

const std::vector<std::vector<TTaskNode*>>& TTaskGraph::Graphs() const {
    return Graphs_;
}

} // namespace NScheduler
} // namespace NQdb
