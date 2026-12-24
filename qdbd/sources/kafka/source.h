#pragma once

#include "raw_codec.h"

#include <qdb/io/io.h>

#include <cstddef>
#include <deque>
#include <memory>
#include <mutex>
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

// The message values of one scan in arrival order: the Kafka actor pushes them, the scan pops them.
class TKafkaMessages {
public:
    void Push(std::string value);
    // The oldest value; none when the queue is empty.
    std::optional<std::string> Pop();

private:
    std::mutex Mutex_;
    std::deque<std::string> Values_;
};

// Decodes the values of its own `input` with `codec` into batches of the `restrictedColumns`
// of `columns` (nullopt: all of them), in table order.
class TKafkaSource final : public ISource {
public:
    TKafkaSource(
        std::string path,
        const std::vector<TKafkaColumn>& columns,
        const std::optional<std::unordered_set<std::string>>& restrictedColumns,
        std::shared_ptr<const TRawCodec> codec,
        std::shared_ptr<TKafkaMessages> input);

    TSchema Schema(NQumir::NAst::TTypeFactory& types) const override;
    const TStatsPtr Stats() const override;
    // A batch takes the queued values until it reaches about 2^18 rows: a value is never split.
    // The scan ends when the queue is empty.
    bool Next(TRowSet& rowSet) override;
    bool NextFiltered(TRowSet& rowSet, IScanFilter& filter) override;

private:
    bool Read(TRowSet& rowSet, IScanFilter* filter);

    const std::string Path_;
    std::vector<TKafkaColumn> Columns_;
    const std::shared_ptr<const TRawCodec> Codec_;
    const std::shared_ptr<TKafkaMessages> Input_;
};

} // namespace NKafka
} // namespace NQdb
