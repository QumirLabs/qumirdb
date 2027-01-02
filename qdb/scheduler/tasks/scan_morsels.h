#pragma once

#include <qdb/exec/runtime_filter.h>
#include <qdb/io/io.h>
#include <qdb/io/table.h>

#include <atomic>
#include <cstddef>
#include <memory>
#include <optional>
#include <string>
#include <unordered_set>
#include <vector>

namespace NQdb::NScheduler {

struct TSourceCode;

// Once its filter is ready, skips the row groups whose Column statistics miss
// the filter's range of key Key, as small materialized aggregates skip buckets
// (Moerkotte, "Small Materialized Aggregates", VLDB 1998).
struct TScanRuntimeFilter {
    std::shared_ptr<IRuntimeFilterProbe> Probe;
    size_t Key = 0;
    std::string Column;

    bool operator==(const TScanRuntimeFilter&) const = default;
};

// The morsels of one scan in one graph: runs of whole row groups that its
// lanes take in turn, so a lane that falls behind leaves the rest to the
// others (Leis et al., "Morsel-driven parallelism", SIGMOD 2014).
// Lanes add their morsels and filters while the graph is built and take the
// morsels once it runs.
class TScanMorselQueue {
public:
    void Add(std::vector<std::vector<int>> morsels);
    // Each lane of the scan adds the same filters; the queue keeps one of each.
    void AddRuntimeFilter(TScanRuntimeFilter filter);
    // nullopt once every morsel is taken. Safe from any worker.
    std::optional<std::vector<int>> Take();
    // Whether every morsel is taken; takes none.
    bool Empty() const;
    // Drops the row groups of `morsel` that a ready filter rules out, counting
    // them in the lane's `states`, one per filter.
    void Prune(
        const ITable& table, std::vector<int>& morsel,
        std::vector<std::shared_ptr<TRuntimeFilterProbeState>>& states) const;

private:
    std::vector<std::vector<int>> Morsels_;
    std::vector<TScanRuntimeFilter> Filters_;
    std::atomic<size_t> Next_ = 0;
};

// A scan lane over a morsel queue: a source of Table per morsel it takes.
struct TMorselSourceState {
    std::shared_ptr<const ITable> Table;
    std::optional<std::unordered_set<std::string>> Columns;
    std::vector<TDictionaryColumn> DictionaryColumns;
    std::shared_ptr<TStringCodes> StringCodes;
    std::shared_ptr<TScanMorselQueue> Queue;
    std::unique_ptr<ISource> Source;
    std::vector<std::shared_ptr<TRuntimeFilterProbeState>> FilterStates;
    // The runtime filters the lane probes as it decodes their keys, if any.
    std::shared_ptr<IScanFilter> Filter;
};

// Source code that reads TMorselSourceState until its queue is empty.
std::shared_ptr<const TSourceCode> MakeMorselSourceCode();

} // namespace NQdb::NScheduler
