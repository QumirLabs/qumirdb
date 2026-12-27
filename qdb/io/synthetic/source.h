#pragma once

#include <qdb/io/io.h>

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
        // The event time, as a TIMESTAMP or as an i64 of microseconds.
        Timestamp,
        Micros,
        // The index of the row's partition, an i64.
        Partition,
        // An i64, or an f64 that is a multiple of 1/1024: exact in binary, so its sums do not
        // depend on the order of the rows.
        Integer,
        Float,
    };

    // A Float column holds multiples of 1/FloatSteps.
    static constexpr int64_t FloatSteps = 1024;

    std::string Name;
    EKind Kind = EKind::Integer;
    int64_t Min = 0;
    int64_t Max = 0;
};

// A synthetic table file: its rows follow from it alone.
struct TSyntheticSpec {
    uint64_t Seed = 0;
    int64_t Partitions = 1;
    // Rows of each partition.
    int64_t Rows = 0;
    // The event time of the first row of each partition, in microseconds.
    int64_t Start = 0;
    // Rows of each partition per virtual second.
    int64_t Rate = 1;
    // The time column first.
    std::vector<TSyntheticColumn> Columns;

    // The event time of row `row` of a partition: exact integer arithmetic.
    int64_t Time(int64_t row) const {
        return Start + row * 1'000'000 / Rate;
    }
};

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
    // lowering gives each partition a lane; and only the time column is in order.
    void TrackEventTime(const std::string& column) override;
    uint64_t Watermark() const override;

private:
    const std::string Path_;
    const std::shared_ptr<const TSyntheticSpec> Spec_;
    const std::vector<int> Partitions_;
    // The columns it reads, by position in the spec.
    std::vector<size_t> Columns_;
    // The index in Partitions_ of the partition it reads, and the next row of that partition.
    size_t Partition_ = 0;
    int64_t Row_ = 0;
    bool TracksEventTime_ = false;
    uint64_t Watermark_ = 0;
};

} // namespace NQdb
