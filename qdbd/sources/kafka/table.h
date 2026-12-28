#pragma once

#include "source.h"

#include <qdbd/actors/kafka/reader.h>

#include <qdb/io/table.h>

#include <qumir/error.h>

#include <cstdint>
#include <expected>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_set>
#include <vector>

namespace NQdb {
namespace NKafka {

// The extension of a Kafka table file in a data directory.
inline constexpr std::string_view KafkaTableExtension = ".kafka";

// A topic as a table: the metadata of its ini file, which names the brokers, the topic, the
// codec of the message values and the schema in [kafka], where reads start and end and when they
// are idle, and the lateness and dedup of its event time. Its row groups are the partitions of the topic,
// which the node's `reader` reads for the scans.
class TKafkaTable final : public ITable, public std::enable_shared_from_this<TKafkaTable> {
public:
    // Reads the table file at `path`; an error names the file and the key or column at fault.
    static std::expected<std::shared_ptr<const TKafkaTable>, NQumir::TError> Load(
        const std::string& path, std::shared_ptr<TKafkaReader> reader);

    const std::string& Brokers() const;
    const std::string& Topic() const;

    // Connects to nothing: each partition of `rowGroups` is attached when the scan gets to it.
    std::unique_ptr<ISource> MakeSource(
        std::optional<std::vector<int>> rowGroups,
        std::optional<std::unordered_set<std::string>> restrictedColumns,
        std::vector<TDictionaryColumn> dictionaryColumns,
        std::shared_ptr<TStringCodes> stringCodes) const override;
    TSchema Schema(NQumir::NAst::TTypeFactory& types) const override;
    const TStatsPtr Stats() const override;
    // The table file: every node has the data directory, so the path is all a node needs to
    // open the table.
    const std::string& Path() const override;
    std::unique_ptr<IRowLookupSource> MakeLookupSource() const override;
    bool IsStream() const override;
    std::optional<std::string> TimeColumn() const override;
    TLateness Lateness() const override;
    std::optional<TDedup> Dedup() const override;
    // Asks the brokers for the partition count through the reader.
    void Prepare(std::function<void(std::expected<void, NQumir::TError>)> done) const override;
    // One per partition, with unknown rows; the count is the one Prepare got.
    std::vector<NScheduler::TScanRowGroup> PruneRowGroups(
        NQumir::NAst::TTypeFactory& types,
        const NQumir::NAst::TExprPtr& predicate,
        std::string_view sourceAlias,
        const NKernel::TAnnotationContext& annotation,
        std::ostream* diagnostics = nullptr,
        const std::unordered_set<std::string>* columnNames = nullptr) const override;

private:
    TKafkaTable(
        std::string path,
        std::string brokers,
        std::string topic,
        std::vector<TKafkaColumn> columns,
        TRawCodec codec,
        TKafkaReadMode mode,
        std::optional<std::string> time,
        TLateness lateness,
        std::optional<TDedup> dedup,
        std::shared_ptr<TKafkaReader> reader);

    const std::string Path_;
    const std::string Brokers_;
    const std::string Topic_;
    const std::vector<TKafkaColumn> Columns_;
    const std::shared_ptr<const TRawCodec> Codec_;
    const TKafkaReadMode Mode_;
    const std::optional<std::string> Time_;
    const TLateness Lateness_;
    const std::optional<TDedup> Dedup_;
    const std::shared_ptr<TKafkaReader> Reader_;
    // Set by Prepare before its `done` runs. No two queries share it: the resolver loads a table
    // for each reference.
    mutable int32_t Partitions_ = 0;
};

} // namespace NKafka
} // namespace NQdb
