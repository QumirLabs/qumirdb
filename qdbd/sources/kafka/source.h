#pragma once

#include "raw_codec.h"

#include <qdbd/actors/kafka/inbox.h>

#include <qdb/io/io.h>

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

// Decodes the values of its `partitions`, one after another, with `codec` into batches of the
// `restrictedColumns` of `columns` (nullopt: all of them), in table order. It attaches each
// partition when it gets to it; a batch holds the values of one partition.
class TKafkaSource final : public ISource {
public:
    TKafkaSource(
        std::string path,
        const std::vector<TKafkaColumn>& columns,
        const std::optional<std::unordered_set<std::string>>& restrictedColumns,
        std::shared_ptr<const TRawCodec> codec,
        std::optional<std::vector<int32_t>> partitions,
        TKafkaAttach attach);

    TSchema Schema(NQumir::NAst::TTypeFactory& types) const override;
    const TStatsPtr Stats() const override;
    // A batch takes the values of its partition's inbox until it reaches about 2^18 rows: a
    // value is never split.
    bool Next(TRowSet& rowSet) override;
    bool NextFiltered(TRowSet& rowSet, IScanFilter& filter) override;
    bool Waiting() const override;
    void BindWake(TSourceWake wake) override;

private:
    bool Read(TRowSet& rowSet, IScanFilter* filter);

    const std::string Path_;
    std::vector<TKafkaColumn> Columns_;
    const std::shared_ptr<const TRawCodec> Codec_;
    const std::optional<std::vector<int32_t>> Partitions_;
    const TKafkaAttach Attach_;
    // The next partition to attach and the inbox of the one it reads.
    size_t NextPartition_ = 0;
    std::shared_ptr<TKafkaInbox> Inbox_;
    TSourceWake Wake_;
    bool Waiting_ = false;
};

} // namespace NKafka
} // namespace NQdb
