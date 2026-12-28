#pragma once

#include "raw_codec.h"

#include <qdbd/actors/kafka/inbox.h>

#include <qdb/io/io.h>
#include <qdb/io/lateness.h>
#include <qdb/io/value_type.h>

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <unordered_set>
#include <utility>
#include <vector>

namespace NQdb {
namespace NKafka {

// A column of a Kafka table.
struct TKafkaColumn {
    std::string Name;
    // Type text, as tables hold no types: each query builds it in its own factory.
    std::string Type;
    // The position of the column in the table's rows.
    size_t Field = 0;
};

// The columns of a row of `fields`, in order.
std::vector<TKafkaColumn> KafkaColumns(const std::vector<std::pair<std::string, NQumir::NAst::TTypePtr>>& fields);

// The schema of `columns`, whose names it views.
TSchema KafkaSchema(NQumir::NAst::TTypeFactory& types, const std::vector<TKafkaColumn>& columns);

// Opens the inbox of a partition for a scan, which `wake` wakes.
using TKafkaAttach = std::function<std::shared_ptr<TKafkaInbox>(int32_t partition, TSourceWake wake)>;

// Decodes the values of its `partitions` of `topic`, one after another, with `codec` into batches of
// the `restrictedColumns` of `columns` (nullopt: all of them), in table order. It attaches each
// partition when it gets to it; a batch holds the values of one partition. An event-time scan treats
// late rows by `lateness` and drops the repeated keys of `dedup`.
class TKafkaSource final : public ISource {
public:
    TKafkaSource(
        std::string path,
        std::string topic,
        const std::vector<TKafkaColumn>& columns,
        const std::optional<std::unordered_set<std::string>>& restrictedColumns,
        std::shared_ptr<const TRawCodec> codec,
        std::optional<std::vector<int32_t>> partitions,
        TKafkaAttach attach,
        TLateness lateness = {},
        const std::optional<TDedup>& dedup = std::nullopt);

    TSchema Schema(NQumir::NAst::TTypeFactory& types) const override;
    const TStatsPtr Stats() const override;
    // A batch takes the values of its partition's inbox until it reaches about 2^18 rows: a
    // value is never split.
    bool Next(TRowSet& rowSet) override;
    bool NextFiltered(TRowSet& rowSet, IScanFilter& filter) override;
    bool Waiting() const override;
    void BindWake(TSourceWake wake) override;
    // Event time is bounded within a partition, so only a lane of one partition can check it; the
    // lowering gives each partition a lane, so any other lane is a bug. `column` is an integer, a DATE
    // or a TIMESTAMP, as HOP's time; the raw codec has no NULLs.
    void TrackEventTime(const std::string& column, uint64_t maxDedupKeys) override;
    uint64_t Watermark() const override;
    // The partition's read is idle (TKafkaReadMode::IdleTimeout) and the scan has taken all it read.
    bool Idle() const override;
    TDroppedRows DroppedRows() const override;

private:
    struct TEventTime {
        TEventTime(size_t column, TValueType type, TLateness lateness, uint64_t dedupTtl, uint64_t maxDedupKeys);

        size_t Column = 0;
        TValueType Type;
        TPartitionWatermark Watermark;
    };

    bool Read(TRowSet& rowSet, IScanFilter* filter);
    // Checks `times`, the event-time column of `values`: fails the query at the first late row, or
    // unselects the late rows in `selection`, and the rows of repeated `keys`; fails it past the keys
    // the lane may keep. False when no row is kept.
    bool CheckEventTime(const std::vector<std::string>& values, const std::vector<int64_t>& offsets,
        const uint8_t* times, TDedupKeys keys, size_t rows, std::unique_ptr<uint8_t[]>& selection);

    const std::string Path_;
    const std::string Topic_;
    std::vector<TKafkaColumn> Columns_;
    const std::shared_ptr<const TRawCodec> Codec_;
    const std::optional<std::vector<int32_t>> Partitions_;
    const TKafkaAttach Attach_;
    const TLateness Lateness_;
    // The dedup key column, which the scan may not read, and its TTL; 0 without dedup.
    std::optional<TKafkaColumn> DedupColumn_;
    const uint64_t DedupTtl_;
    // The next partition to attach and the inbox of the one it reads.
    size_t NextPartition_ = 0;
    std::shared_ptr<TKafkaInbox> Inbox_;
    TSourceWake Wake_;
    bool Waiting_ = false;
    std::optional<TEventTime> EventTime_;
};

} // namespace NKafka
} // namespace NQdb
