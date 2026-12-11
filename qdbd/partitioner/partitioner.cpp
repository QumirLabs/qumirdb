#include "partitioner.h"

#include <qdb/scheduler/connections/local.h>
#include <qdb/scheduler/port.h>
#include <qdb/scheduler/tasks/cte_spool.h>
#include <qdb/scheduler/tasks/row_join_build.h>
#include <qdb/scheduler/tasks/runtime_adapter.h>

#include <algorithm>
#include <cassert>
#include <limits>
#include <map>
#include <memory>
#include <stack>
#include <stdexcept>
#include <tuple>
#include <utility>

namespace NQdb {
namespace NScheduler {
namespace {

// Producer lanes -> publish task or publish task -> consumer lanes of a CTE.
bool IsCteEdge(const TTaskEdge& edge) {
    return dynamic_cast<const TCtePublishTask*>(edge.Src->Task)
        || dynamic_cast<const TCtePublishTask*>(edge.Dst->Task);
}

// Dictionary codes index a dictionary of their process: only dense rows cross a cut.
bool CarriesDictionaryCodes(const IConnection& connection) {
    return std::ranges::any_of(connection.RowLayouts(), &TValueLayout::Dictionary);
}

// Build task -> probe lanes of a shared row join table, which lives in the
// process of its build task.
bool PublishesRowJoinTable(const TTaskEdge& edge) {
    return dynamic_cast<const TRowJoinBuildTask*>(edge.Src->Task);
}

// The input broadcast of a row join build task: replicas read its other lanes.
bool FeedsRowJoinTable(const TTaskEdge& edge) {
    return dynamic_cast<const TRowJoinBuildTask*>(edge.Dst->Task);
}

} // namespace

TPartitioner::TPartitioner(const TSealedTaskGraph& graph, int partitions)
    : Partitions_(partitions)
{
    if (partitions <= 0) {
        throw std::invalid_argument("partitions must be positive");
    }
    if (!graph) {
        throw std::invalid_argument("partitioner needs a sealed graph");
    }
    // Copied: Apply replaces the graph's subgraphs.
    const auto roots = graph.Graphs().front();
    Roots_.assign(roots.begin(), roots.end());
}

void TPartitioner::Do() {
    Colors_.clear();
    SplitEdges_.clear();
    Plan_ = {};

    Color();

    // Colors_ is a hash map: walk the nodes by slot to keep the plan order stable.
    std::vector<TTaskNode*> nodes;
    for (const auto& [node, color] : Colors_) {
        nodes.push_back(node);
    }
    std::ranges::sort(nodes, {}, &TTaskNode::ExecutionSlot);

    std::vector<TTaskEdge*> cuts;
    for (auto* node : nodes) {
        for (auto* edge : node->Outbound) {
            if (Colors_.at(node) != Colors_.at(edge->Dst)) {
                SplitEdges_.insert(edge);
                cuts.push_back(edge);
            }
        }
    }

    Partition(cuts);
}

void TPartitioner::Partition(const std::vector<TTaskEdge*>& cuts) {
    // Dependency splits by filter, sink color and source color.
    std::map<std::tuple<const IRuntimeFilterProbe*, int, int>, size_t> filterSplits;
    // CTE edges by connection, sink color and source color, in plan order.
    std::map<std::tuple<const IConnection*, int, int>, size_t> cteSplits;
    std::vector<std::vector<TTaskEdge*>> cteEdges;
    // Hash shuffle edges by shuffle and destination color, in plan order.
    std::map<std::pair<const TTaskNode*, int>, size_t> shuffleSplits;
    std::vector<std::vector<TTaskEdge*>> shuffleEdges;
    // Row join table edges by build task and probe color, in plan order.
    std::map<std::pair<const TTaskNode*, int>, size_t> replicaSplits;
    std::vector<std::vector<TTaskEdge*>> replicaEdges;
    for (auto* edge : cuts) {
        if (edge->Kind == ETaskEdgeKind::Dependency) {
            const auto* probe = dynamic_cast<const TRuntimeFilterTask*>(edge->Dst->Task);
            if (!probe) {
                // Not planned: Apply rejects such a cut.
                continue;
            }
            const int sinkColor = Colors_.at(edge->Src);
            const int sourceColor = Colors_.at(edge->Dst);
            const auto [it, added] = filterSplits.try_emplace(
                {probe->Filter(), sinkColor, sourceColor}, Plan_.DependencySplits.size());
            if (added) {
                Plan_.DependencySplits.push_back({
                    .SinkColor = sinkColor,
                    .SourceColor = sourceColor,
                    .SinkTask = std::make_unique<TRuntimeFilterSinkTask>(),
                    .SourceTask = std::make_unique<TRuntimeFilterSourceTask>(),
                });
            }
            Plan_.DependencySplits[it->second].Edges.push_back(edge);
            continue;
        }
        // These edges carry only finish signals: the spool's rows cross with
        // one split per connection and pair of colors.
        if (IsCteEdge(*edge)) {
            const auto [it, added] = cteSplits.try_emplace(
                {edge->Connection, Colors_.at(edge->Src), Colors_.at(edge->Dst)}, cteEdges.size());
            if (added) {
                cteEdges.emplace_back();
            }
            cteEdges[it->second].push_back(edge);
            continue;
        }
        if (PublishesRowJoinTable(*edge)) {
            const auto [it, added] = replicaSplits.try_emplace({edge->Src, Colors_.at(edge->Dst)}, replicaEdges.size());
            if (added) {
                replicaEdges.emplace_back();
            }
            replicaEdges[it->second].push_back(edge);
            continue;
        }
        if (auto* oneToOne = dynamic_cast<TOneToOneConnection*>(edge->Connection)) {
            assert(edge->SrcLane == edge->DstLane);
            PlanSplit(*edge, EReboundPort::DestinationInput, oneToOne->Capacity());
        } else if (auto* gather = dynamic_cast<TGatherConnection*>(edge->Connection)) {
            assert(edge->DstLane == 0);
            if (dynamic_cast<const THashShuffleTask*>(edge->Src->Task)) {
                const auto [it, added] = shuffleSplits.try_emplace(
                    {edge->Src, Colors_.at(edge->Dst)}, shuffleEdges.size());
                if (added) {
                    shuffleEdges.emplace_back();
                }
                shuffleEdges[it->second].push_back(edge);
                continue;
            }
            PlanSplit(*edge, EReboundPort::SourceOutput, gather->Capacity());
        } else if (auto* broadcast = dynamic_cast<TBroadcastConnection*>(edge->Connection)) {
            assert(edge->SrcLane == 0);
            PlanSplit(*edge, EReboundPort::DestinationInput, broadcast->Capacity());
        } else {
            throw std::logic_error("unsupported connection for partitioning");
        }
    }
    for (auto& edges : shuffleEdges) {
        PlanShuffleSplit(std::move(edges));
    }
    for (auto& edges : cteEdges) {
        PlanCteSplit(std::move(edges));
    }
    for (auto& edges : replicaEdges) {
        PlanReplicaSplit(std::move(edges));
    }
}

// The probe lanes of a row join table in another process read a replica of its
// build task there, which reads a new lane of the build's input broadcast: a
// node's probe lanes read only a table built on that node.
void TPartitioner::PlanReplicaSplit(std::vector<TTaskEdge*> edges) {
    const auto& input = *BroadcastInput(*edges.front()->Src);
    auto connection = std::make_unique<TOneToOneConnection>(
        static_cast<const TBroadcastConnection*>(input.Connection)->Capacity());
    const auto layouts = input.Connection->RowLayouts();
    connection->SetRowLayouts(std::vector<TValueLayout>(layouts.begin(), layouts.end()));
    const int sourceColor = Colors_.at(edges.front()->Dst);
    Plan_.Splits.push_back({
        .Edges = std::move(edges),
        .SinkColor = Colors_.at(input.Src),
        .SourceColor = sourceColor,
        .NewConnection = std::move(connection),
        .SinkTask = std::make_unique<TSinkTask>(nullptr, nullptr, TInputPort{}),
        .SourceTask = std::make_unique<TSourceTask>(nullptr, nullptr, TOutputPort{}),
        .RelayTask = std::make_unique<TRowJoinBuildTask>(nullptr, TInputPort{}, TOutputPort{}),
        .Replica = true,
    });
}

// The partitions a shuffle lane sends to one other color cross in one stream:
// the lane routes them all to the sink, and a relay there with the lane's hash
// routes them to their consumers. ApplySplit writes the relay's record.
void TPartitioner::PlanShuffleSplit(std::vector<TTaskEdge*> edges) {
    auto& edge = *edges.front();
    const auto capacity = static_cast<const TGatherConnection*>(edge.Connection)->Capacity();
    if (edges.size() == 1) {
        PlanSplit(edge, EReboundPort::SourceOutput, capacity);
        return;
    }
    const auto layouts = edge.Connection->RowLayouts();
    auto newConnection = [&] {
        auto connection = std::make_unique<TOneToOneConnection>(capacity);
        connection->SetRowLayouts(std::vector<TValueLayout>(layouts.begin(), layouts.end()));
        return connection;
    };
    const size_t outputs = edges.size();
    Plan_.Splits.push_back({
        .Edges = std::move(edges),
        .ReboundPort = EReboundPort::SourceOutput,
        .SinkColor = Colors_.at(edge.Src),
        .SourceColor = Colors_.at(edge.Dst),
        .NewConnection = newConnection(),
        .SinkTask = std::make_unique<TSinkTask>(nullptr, nullptr, TInputPort{}),
        .SourceTask = std::make_unique<TSourceTask>(nullptr, nullptr, TOutputPort{}),
        .RelayTask = std::make_unique<THashShuffleTask>(nullptr, TInputPort{}, std::vector<TOutputPort>(outputs)),
        .RelayConnection = newConnection(),
    });
}

// Producer lanes -> publish: the sink reads the lanes through a new gather and
// the source finishes them in the publish task's input. Publish -> consumer
// lanes: the sink reads their lanes, the source finishes a new broadcast to them.
void TPartitioner::PlanCteSplit(std::vector<TTaskEdge*> edges) {
    const size_t lanes = edges.size();
    const bool segments = dynamic_cast<const TCtePublishTask*>(edges.front()->Dst->Task);
    std::unique_ptr<IConnection> connection;
    if (segments) {
        connection = std::make_unique<TGatherConnection>();
        connection->Resize(lanes, 1);
    } else {
        connection = std::make_unique<TBroadcastConnection>();
        connection->Resize(1, lanes);
    }
    const int sinkColor = Colors_.at(edges.front()->Src);
    const int sourceColor = Colors_.at(edges.front()->Dst);
    Plan_.Splits.push_back({
        .Edges = std::move(edges),
        .ReboundPort = segments ? EReboundPort::SourceOutput : EReboundPort::DestinationInput,
        .SinkColor = sinkColor,
        .SourceColor = sourceColor,
        .NewConnection = std::move(connection),
        .SinkTask = std::make_unique<TCteSinkTask>(
            nullptr, std::vector<uint32_t>{}, std::vector<TInputPort>(segments ? 1 : lanes)),
        .SourceTask = std::make_unique<TCteSourceTask>(
            nullptr, false, std::vector<TOutputPort>(segments ? lanes : 1)),
    });
}

void TPartitioner::PlanSplit(TTaskEdge& edge, EReboundPort reboundPort, size_t capacity) {
    auto connection = std::make_unique<TOneToOneConnection>(capacity);
    const auto layouts = edge.Connection->RowLayouts();
    connection->SetRowLayouts(
        std::vector<TValueLayout>(layouts.begin(), layouts.end()));
    // The placeholder tasks stay unbound: Apply binds them to the new edges.
    Plan_.Splits.push_back({
        .Edges = {&edge},
        .ReboundPort = reboundPort,
        .SinkColor = Colors_.at(edge.Src),
        .SourceColor = Colors_.at(edge.Dst),
        .NewConnection = std::move(connection),
        .SinkTask = std::make_unique<TSinkTask>(nullptr, nullptr, TInputPort{}),
        .SourceTask = std::make_unique<TSourceTask>(nullptr, nullptr, TOutputPort{}),
    });
}

void TPartitioner::Color() {
    std::unordered_map<TTaskNode*, int> inDegree;
    std::unordered_set<TTaskNode*> visited;
    std::stack<TTaskNode*> st;
    for (auto* root : Roots_) {
        st.push(root);
        visited.insert(root);
    }

    std::vector<TTaskNode*> currentLevel;
    while (!st.empty()) {
        auto node = st.top();
        st.pop();
        int count = 0;
        for (auto& edge : node->Inbound) {
            if (edge->Kind == ETaskEdgeKind::Rowset) {
                auto next = edge->Src;
                if (!visited.contains(next)) {
                    visited.insert(next);
                    st.push(next);
                }

                ++count;
            }
        }
        inDegree[node] = count;
        if (count == 0) {
            currentLevel.push_back(node);
        }
    }

    std::vector<std::vector<TTaskNode*>> levels;

    while (!currentLevel.empty()) {
        levels.push_back(currentLevel);
        std::vector<TTaskNode*> nextLevel;

        for (auto* node : currentLevel) {
            for (auto& edge : node->Outbound) {
                if (edge->Kind == ETaskEdgeKind::Rowset) {
                    auto* next = edge->Dst;
                    if (--inDegree[next] == 0) {
                        nextLevel.push_back(next);
                    }
                }
            }
        }

        currentLevel.swap(nextLevel);
    }

    static constexpr int invalidColor = std::numeric_limits<int>::max();

    for (auto levelIt = levels.rbegin(); levelIt != levels.rend(); ++levelIt) {
        auto& level = *levelIt;
        std::vector<int> budget(Partitions_);

        auto place = [&](TTaskNode* node) {
            int color = invalidColor;
            int colorUsage = std::numeric_limits<int>::max();

            bool pinned = false;
            for (auto* edge : node->Outbound) {
                if (edge->Kind == ETaskEdgeKind::Rowset) {
                    auto* parent = edge->Dst;
                    auto it = Colors_.find(parent);
                    if (it == Colors_.end()) {
                        continue;
                    }
                    // A build task joins a probe lane of its table, and its input broadcast
                    // joins it: each replica on another node costs one transfer.
                    if (CarriesDictionaryCodes(*edge->Connection) || PublishesRowJoinTable(*edge)
                        || FeedsRowJoinTable(*edge))
                    {
                        color = it->second;
                        pinned = true;
                        break;
                    }
                    if (colorUsage > budget[it->second]) {
                        color = it->second;
                        colorUsage = budget[it->second];
                    }
                }
            }

            auto it = std::min_element(budget.begin(), budget.end());
            int globalMin = it - budget.begin();

            if (!pinned && (color == invalidColor || budget[color] != budget[globalMin])) {
                color = globalMin;
            }

            Colors_[node] = color;
            ++budget[color];
        };

        for (auto* node : level) {
            place(node);
        }
    }
}

} // namespace NScheduler
} // namespace NQdb
