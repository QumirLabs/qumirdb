#pragma once

#include "source.h"

#include <qdb/io/table.h>

#include <qumir/error.h>

#include <expected>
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
// codec of the message values and the schema in [kafka]. Each scan has an input of its own.
class TKafkaTable final : public ITable {
public:
    // Reads the table file at `path`; an error names the file and the key or column at fault.
    static std::expected<std::shared_ptr<const TKafkaTable>, NQumir::TError> Load(const std::string& path);

    const std::string& Brokers() const;
    const std::string& Topic() const;

    // Fails, naming the table: nothing reads the topic yet.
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
        TRawCodec codec);

    const std::string Path_;
    const std::string Brokers_;
    const std::string Topic_;
    const std::vector<TKafkaColumn> Columns_;
    const std::shared_ptr<const TRawCodec> Codec_;
};

} // namespace NKafka
} // namespace NQdb
