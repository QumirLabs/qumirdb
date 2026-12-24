#pragma once

#include "raw_codec.h"

#include <qdb/io/io.h>

#include <cstddef>
#include <deque>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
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

// The schema of `columns`, whose names it views.
TSchema KafkaSchema(NQumir::NAst::TTypeFactory& types, const std::vector<TKafkaColumn>& columns);

// The message values of a topic in arrival order: the Kafka actor pushes them, a scan pops them.
class TKafkaMessages {
public:
    void Push(std::string value);
    // The oldest value; none when the queue is empty.
    std::optional<std::string> Pop();

private:
    std::mutex Mutex_;
    std::deque<std::string> Values_;
};

// Decodes message values with `codec` into batches of `columns`.
class TKafkaSource final : public ISource {
public:
    TKafkaSource(
        std::string path,
        std::vector<TKafkaColumn> columns,
        std::shared_ptr<const TRawCodec> codec,
        std::shared_ptr<TKafkaMessages> messages);

    TSchema Schema(NQumir::NAst::TTypeFactory& types) const override;
    const TStatsPtr Stats() const override;
    // A batch holds the queued values, up to a row budget; the scan ends when the queue is empty.
    bool Next(TRowSet& rowSet) override;
    bool NextFiltered(TRowSet& rowSet, IScanFilter& filter) override;

private:
    bool Read(TRowSet& rowSet, IScanFilter* filter);

    const std::string Path_;
    const std::vector<TKafkaColumn> Columns_;
    const std::shared_ptr<const TRawCodec> Codec_;
    const std::shared_ptr<TKafkaMessages> Messages_;
};

} // namespace NKafka
} // namespace NQdb
