#include "table.h"

#include <qdb/io/row_layouts.h>
#include <qdb/plan/types/type_text.h>
#include <qdb/utils/config.h>

#include <qumir/parser/type.h>
#include <qumir/parser/type_factory.h>

#include <algorithm>
#include <chrono>
#include <format>
#include <stdexcept>
#include <utility>

namespace NQdb {
namespace NKafka {

namespace {

using NQumir::NAst::TMaybeType;
using NQumir::NAst::TTypePtr;
using TSchemaField = std::pair<std::string, TTypePtr>;

const NUtils::TConfigSchema& FileSchema() {
    static const NUtils::TConfigSchema schema = [] {
        NUtils::TConfigSchema result;
        result.Section("kafka")
            .String("brokers", "", "the bootstrap brokers: host:port[,host:port...]")
            .String("topic", "", "the topic")
            .Enum("codec", {"raw"}, "raw", "the encoding of the rows in a message value")
            .String("schema", "", "the row type: a struct of the columns")
            .Enum("start", {"earliest", "latest"}, "earliest",
                "where a read starts: the earliest offset, or the end offset when it starts")
            .Enum("end", {"none", "latest"}, "none",
                "none: a read takes new messages until the query is cancelled; latest: it stops at the end "
                "offset when it starts")
            .String("time", "",
                "the event-time column, an integer, a DATE or a TIMESTAMP: the column of HOP of a windowed "
                "aggregate, and the units of lateness and dedup_ttl; required with either");
        AddDedupKeys(AddLatenessKeys(result))
            .Int("idle_timeout", 0,
                "milliseconds without a message after which a partition read up to its end is idle and holds "
                "the windows of the others no longer; 0: never; only with 'end = none'; with lateness 0 set "
                "late = drop, or a row of a window closed while its partition was idle fails the query");
        return result;
    }();
    return schema;
}

} // namespace

std::expected<std::shared_ptr<const TKafkaTable>, NQumir::TError> TKafkaTable::Load(
    const std::string& path, std::shared_ptr<TKafkaReader> reader)
{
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
    const TKafkaReadMode mode{
        .FromLatest = config.GetString("kafka", "start") == "latest",
        .Bounded = config.GetString("kafka", "end") == "latest",
        .IdleTimeout = std::chrono::milliseconds(config.GetInt("kafka", "idle_timeout")),
    };
    if (mode.FromLatest && mode.Bounded) {
        return fail("'start = latest' with 'end = latest' in [kafka]: a read would always be empty");
    }
    if (mode.Bounded && mode.IdleTimeout > std::chrono::milliseconds::zero()) {
        return fail("'idle_timeout' with 'end = latest' in [kafka]: a read that ends at its end offset is never idle");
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
    for (auto field = fields.begin(); field != fields.end(); ++field) {
        if (std::ranges::contains(fields.begin(), field, field->first, &TSchemaField::first)) {
            return fail(std::format("column '{}' appears twice in the schema", field->first));
        }
    }
    auto codec = TRawCodec::Make(fields);
    if (!codec) {
        return fail(codec.error());
    }
    auto dedup = DedupOf(config, "kafka");
    if (!dedup) {
        return fail(dedup.error());
    }
    // A float is no key: equal ones can differ in their bits (0 and -0), and NaN equals nothing. The
    // codec took the other types, all integers.
    const auto checkColumn = [&](std::string_view key, const std::string& name) -> std::optional<std::string> {
        const auto field = std::ranges::find(fields, name, &TSchemaField::first);
        if (field == fields.end()) {
            return std::format("'{} = {}' in [kafka]: the schema has no such column", key, name);
        }
        if (ValueTypeOf(field->second)->Kind == EValueKind::Float) {
            return std::format("'{} = {}' in [kafka]: the column is {}, not an integer, a DATE or a TIMESTAMP",
                key, name, PrintTypeText(field->second));
        }
        return std::nullopt;
    };
    if (*dedup) {
        if (auto error = checkColumn("dedup_key", (*dedup)->Key)) {
            return fail(*error);
        }
    }
    std::optional<std::string> time;
    if (config.IsSet("kafka", "time")) {
        time = config.GetString("kafka", "time");
        if (auto error = checkColumn("time", *time)) {
            return fail(*error);
        }
    } else if (config.IsSet("kafka", "lateness") || *dedup) {
        return fail("no value for 'time' in [kafka]: 'lateness' and 'dedup_ttl' are in the units of its column");
    }
    return std::shared_ptr<const TKafkaTable>(new TKafkaTable(
        path,
        config.GetString("kafka", "brokers"),
        config.GetString("kafka", "topic"),
        KafkaColumns(fields),
        std::move(*codec),
        mode,
        std::move(time),
        LatenessOf(config, "kafka"),
        std::move(*dedup),
        std::move(reader)));
}

TKafkaTable::TKafkaTable(
    std::string path,
    std::string brokers,
    std::string topic,
    std::vector<TKafkaColumn> columns,
    TRawCodec codec,
    TKafkaReadMode mode,
    std::optional<std::string> time,
    TLateness lateness,
    std::optional<TDedup> dedup,
    std::shared_ptr<TKafkaReader> reader)
    : Path_(std::move(path))
    , Brokers_(std::move(brokers))
    , Topic_(std::move(topic))
    , Columns_(std::move(columns))
    , Codec_(std::make_shared<const TRawCodec>(std::move(codec)))
    , Mode_(mode)
    , Time_(std::move(time))
    , Lateness_(lateness)
    , Dedup_(std::move(dedup))
    , Reader_(std::move(reader))
{}

const std::string& TKafkaTable::Brokers() const {
    return Brokers_;
}

const std::string& TKafkaTable::Topic() const {
    return Topic_;
}

std::unique_ptr<ISource> TKafkaTable::MakeSource(
    std::optional<std::vector<int>> rowGroups,
    std::optional<std::unordered_set<std::string>> restrictedColumns,
    std::vector<TDictionaryColumn>,
    std::shared_ptr<TStringCodes>) const
{
    std::optional<std::vector<int32_t>> partitions;
    if (rowGroups) {
        partitions.emplace(rowGroups->begin(), rowGroups->end());
    }
    return std::make_unique<TKafkaSource>(Path_, Topic_, Columns_, restrictedColumns, Codec_, std::move(partitions),
        [reader = Reader_, brokers = Brokers_, topic = Topic_, mode = Mode_](int32_t partition, TSourceWake wake) {
            return reader->Read(brokers, topic, partition, mode, std::move(wake));
        }, Lateness_, Dedup_);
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

bool TKafkaTable::IsStream() const {
    return true;
}

std::optional<std::string> TKafkaTable::TimeColumn() const {
    return Time_;
}

TLateness TKafkaTable::Lateness() const {
    return Lateness_;
}

std::optional<TDedup> TKafkaTable::Dedup() const {
    return Dedup_;
}

void TKafkaTable::Prepare(std::function<void(std::expected<void, NQumir::TError>)> done) const {
    Reader_->Partitions(Brokers_, Topic_, [table = shared_from_this(), done = std::move(done)](
        std::expected<int32_t, std::string> partitions)
    {
        if (!partitions) {
            done(std::unexpected(NQumir::TError(partitions.error())));
            return;
        }
        table->Partitions_ = *partitions;
        done({});
    });
}

std::vector<NScheduler::TScanRowGroup> TKafkaTable::PruneRowGroups(
    NQumir::NAst::TTypeFactory&,
    const NQumir::NAst::TExprPtr&,
    std::string_view,
    const NKernel::TAnnotationContext&,
    std::ostream*,
    const std::unordered_set<std::string>*) const
{
    if (Partitions_ == 0) {
        throw std::logic_error(Path_ + ": a Kafka table is prepared before it is lowered");
    }
    std::vector<NScheduler::TScanRowGroup> partitions(static_cast<size_t>(Partitions_));
    for (size_t partition = 0; partition < partitions.size(); ++partition) {
        partitions[partition].RowGroup = partition;
    }
    return partitions;
}

} // namespace NKafka
} // namespace NQdb
