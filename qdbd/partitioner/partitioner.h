#pragma once

#include <qdb/scheduler/graph.h>

#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace NQdb {
namespace NScheduler {

// Colors a sealed graph into `partitions` fragments and plans the cuts of the
// edges between colors: rowset edges one by one, the edges of a hash shuffle
// into one color through a relay, the probe lanes of a shared row join table in
// one color through a replica of its build task, the CTE edges of one connection
// and the dependency edges into a runtime filter task by connection or filter
// and pair of colors. Apply rejects any other dependency edge between colors.
class TPartitioner {
public:
    TPartitioner(const TSealedTaskGraph& graph, int partitions);
    void Do();

    const std::unordered_map<TTaskNode*, int>& Colors() const {
        return Colors_;
    }

    // Points into the graph's edges: invalid after TTaskGraph::Apply.
    const std::unordered_set<TTaskEdge*>& SplitEdges() const {
        return SplitEdges_;
    }

    // The cuts of SplitEdges() for TTaskGraph::Apply.
    TSplitPlan TakePlan() {
        return std::exchange(Plan_, {});
    }

private:
    void Color();
    void Partition(const std::vector<TTaskEdge*>& cuts);
    void PlanSplit(TTaskEdge& edge, EReboundPort reboundPort, size_t capacity);
    void PlanShuffleSplit(std::vector<TTaskEdge*> edges);
    void PlanCteSplit(std::vector<TTaskEdge*> edges);
    void PlanReplicaSplit(std::vector<TTaskEdge*> edges);

    std::vector<TTaskNode*> Roots_;
    int Partitions_;

    std::unordered_map<TTaskNode*, int> Colors_;
    std::unordered_set<TTaskEdge*> SplitEdges_;
    TSplitPlan Plan_;
};

} // namespace NScheduler
} // namespace NQdb
