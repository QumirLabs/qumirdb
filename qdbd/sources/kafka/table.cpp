#include "table.h"

#include <qdb/plan/types/type_text.h>
#include <qdb/utils/config.h>

#include <qumir/parser/type.h>
#include <qumir/parser/type_factory.h>

#include <format>
#include <utility>

namespace NQdb {
namespace NKafka {

namespace {

using NQumir::NAst::TMaybeType;
using NQumir::NAst::TTypePtr;

const NUtils::TConfigSchema& FileSchema() {
    static const NUtils::TConfigSchema schema = [] {
        NUtils::TConfigSchema result;
        result.Section("kafka")
            .String("brokers", "", "the bootstrap brokers: host:port[,host:port...]")
            .String("topic", "", "the topic")
            .Enum("codec", {"raw"}, "raw", "the encoding of the rows in a message value")
            .String("schema", "", "the row type: a struct of the columns");
        return result;
    }();
    return schema;
}

} // namespace

std::expected<std::shared_ptr<const TKafkaTable>, NQumir::TError> TKafkaTable::Load(const std::string& path) {
    auto fail = [&](const std::string& message) {
        return std::unexpected(NQumir::TError(path + ": " + message));
    };
    NUtils::TConfig config(FileSchema());
    // The errors of the reader name the file and the line.
    if (auto loaded = config.LoadFile(path); !loaded) {
        return std::unexpected(NQumir::TError(loaded.error()));
    }
    for (const auto* key : {"brokers", "topic", "codec", "schema"}) {
        if (!config.IsSet("kafka", key) || config.GetString("kafka", key).empty()) {
            return fail(std::format("no value for '{}' in [kafka]", key));
        }
    }

    NQumir::NAst::TTypeFactory types;
    TTypePtr type = nullptr;
    try {
        type = ParseTypeText(types, config.GetString("kafka", "schema"));
    } catch (const NQumir::TError& error) {
        return fail(error.what());
    }
    auto maybeRecord = TMaybeType<NQumir::NAst::TStructType>(type);
    if (!maybeRecord) {
        return fail("the schema " + PrintTypeText(type) + " is not a struct");
    }
    const auto& fields = maybeRecord.Cast()->Fields;
    if (fields.empty()) {
        return fail("the schema has no columns");
    }
    auto codec = TRawCodec::Make(fields);
    if (!codec) {
        return fail(codec.error());
    }
    std::vector<TKafkaColumn> columns;
    for (size_t field = 0; field < fields.size(); ++field) {
        columns.push_back({.Name = fields[field].first, .Type = PrintTypeText(fields[field].second), .Field = field});
    }
    return std::shared_ptr<const TKafkaTable>(new TKafkaTable(
        path,
        config.GetString("kafka", "brokers"),
        config.GetString("kafka", "topic"),
        std::move(columns),
        std::move(*codec)));
}

TKafkaTable::TKafkaTable(
    std::string path,
    std::string brokers,
    std::string topic,
    std::vector<TKafkaColumn> columns,
    TRawCodec codec)
    : Path_(std::move(path))
    , Brokers_(std::move(brokers))
    , Topic_(std::move(topic))
    , Columns_(std::move(columns))
    , Codec_(std::make_shared<const TRawCodec>(std::move(codec)))
    , Messages_(std::make_shared<TKafkaMessages>())
{}

const std::string& TKafkaTable::Brokers() const {
    return Brokers_;
}

const std::string& TKafkaTable::Topic() const {
    return Topic_;
}

const std::shared_ptr<TKafkaMessages>& TKafkaTable::Messages() const {
    return Messages_;
}

// The topic is one unit and no column is a string: row groups and dictionary columns select nothing.
std::unique_ptr<ISource> TKafkaTable::MakeSource(
    std::optional<std::vector<int>>,
    std::optional<std::unordered_set<std::string>> restrictedColumns,
    std::vector<TDictionaryColumn>,
    std::shared_ptr<TStringCodes>) const
{
    std::vector<TKafkaColumn> columns;
    for (const auto& column : Columns_) {
        if (!restrictedColumns || restrictedColumns->contains(column.Name)) {
            columns.push_back(column);
        }
    }
    return std::make_unique<TKafkaSource>(Path_, std::move(columns), Codec_, Messages_);
}

TSchema TKafkaTable::Schema(NQumir::NAst::TTypeFactory& types) const {
    return KafkaSchema(types, Columns_);
}

const TStatsPtr TKafkaTable::Stats() const {
    return nullptr;
}

const std::string& TKafkaTable::Path() const {
    return Path_;
}

std::unique_ptr<IRowLookupSource> TKafkaTable::MakeLookupSource() const {
    return nullptr;
}

// One unit of unknown rows: the count of the topic's partitions comes from the brokers.
std::vector<NScheduler::TScanRowGroup> TKafkaTable::PruneRowGroups(
    NQumir::NAst::TTypeFactory&,
    const NQumir::NAst::TExprPtr&,
    std::string_view,
    const NKernel::TAnnotationContext&,
    std::ostream*,
    const std::unordered_set<std::string>*) const
{
    return {{.RowGroup = 0}};
}

} // namespace NKafka
} // namespace NQdb
