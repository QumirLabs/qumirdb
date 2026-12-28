#pragma once

#include <qdb/io/io.h>
#include <qdb/io/lateness.h>

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <unordered_set>
#include <vector>

namespace NQdb {

// A column of a synthetic table: the event time, the partition, or values drawn uniformly from
// [Min, Max].
struct TSyntheticColumn {
    enum class EKind {
        // The event time, a TIMESTAMP.
        Time,
        // The index of the row's partition, an i64.
        Partition,
        // An i64.
        Integer,
    };

    std::string Name;
    EKind Kind = EKind::Integer;
    int64_t Min = 0;
    int64_t Max = 0;
};

// The spec of a synthetic table: its rows follow from it alone.
struct TSyntheticSpec {
    uint64_t Seed = 0;
    int64_t Partitions = 1;
    // Rows of each partition.
    int64_t Rows = 0;
    // The event time of the first row of each partition, in microseconds.
    int64_t Start = 0;
    // Rows of each partition per virtual second.
    int64_t Rate = 1;
    // The most the time of a row goes back from the clock, in microseconds: row i has the time
    // Start + floor(i * 10^6 / Rate) - u_i, with u_i uniform in [0, Jitter].
    int64_t Jitter = 0;
    // What an event-time scan does with a late row.
    TLateness Lateness;
    // The repeated keys an event-time scan drops.
    std::optional<TDedup> Dedup;
    // The time column first.
    std::vector<TSyntheticColumn> Columns;
};

// The schema of the columns of `spec` at `positions`, whose names it views.
TSchema SyntheticSchema(
    NQumir::NAst::TTypeFactory& types, const TSyntheticSpec& spec, const std::vector<size_t>& positions);

// Generates the rows of its `partitions`, one after another, in batches of the `restrictedColumns`
// of `spec` (nullopt: all of them), in table order. A batch holds rows of one partition.
class TSyntheticSource final : public ISource {
public:
    TSyntheticSource(
        std::string path,
        std::shared_ptr<const TSyntheticSpec> spec,
        std::vector<int> partitions,
        const std::optional<std::unordered_set<std::string>>& restrictedColumns);

    TSchema Schema(NQumir::NAst::TTypeFactory& types) const override;
    const TStatsPtr Stats() const override;
    bool Next(TRowSet& rowSet) override;
    bool NextFiltered(TRowSet& rowSet, IScanFilter& filter) override;
    // Event time restarts in each partition, so only a lane of one partition tracks it, as the
    // lowering gives each partition a lane; and only the time column follows the clock.
    void TrackEventTime(const std::string& column, uint64_t maxDedupKeys) override;
    uint64_t Watermark() const override;
    TDroppedRows DroppedRows() const override;

private:
    const std::string Path_;
    const std::shared_ptr<const TSyntheticSpec> Spec_;
    const std::vector<int> Partitions_;
    // The columns it reads, by position in the spec.
    std::vector<size_t> Columns_;
    // The index in Partitions_ of the partition it reads, and the next row of that partition.
    size_t Partition_ = 0;
    int64_t Row_ = 0;
    // The index in Columns_ of the time column, and W of the partition once event time is tracked.
    size_t EventTimeColumn_ = 0;
    std::optional<TPartitionWatermark> EventTime_;
    // The position in the spec of the dedup key column, which the scan may not read.
    size_t DedupColumn_ = 0;
};

} // namespace NQdb
