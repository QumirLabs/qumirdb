#include "source.h"

#include <qdb/io/row_layouts.h>
#include <qdb/plan/types/date.h>
#include <qdb/plan/types/type_text.h>

#include <qumir/error.h>

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <format>
#include <stdexcept>
#include <type_traits>
#include <utility>

namespace NQdb {
namespace NKafka {

namespace {

// Rows per batch, as a Parquet scan reads them.
constexpr size_t BatchRows = 1 << 18;

struct TBatch {
    std::vector<std::unique_ptr<uint8_t[]>> Values;
    std::vector<TColumn> Columns;
    // Unselects the late rows an event-time scan drops; null without them.
    std::unique_ptr<uint8_t[]> Selection;
};

void DestroyBatch(TRowSet* rowSet) {
    delete static_cast<TBatch*>(rowSet->Private);
}

using TTooManyKeys = TPartitionWatermark::TTooManyKeys;

template <typename T, typename TErrorOf>
bool CheckTimes(TPartitionWatermark& watermark, const uint8_t* times, TDedupKeys keys, size_t rows,
    std::unique_ptr<uint8_t[]>& selection, const TErrorOf& error)
{
    return watermark.Check(rows, [times](size_t row) {
        T time;
        std::memcpy(&time, times + row * sizeof(T), sizeof(T));
        return TimeKey(time);
    }, keys, selection, error);
}

template <typename TErrorOf>
bool CheckTimes(const TValueType& type, TPartitionWatermark& watermark, const uint8_t* times, TDedupKeys keys,
    size_t rows, std::unique_ptr<uint8_t[]>& selection, const TErrorOf& error)
{
    const bool isUnsigned = type.Kind == EValueKind::Unsigned;
    switch (type.Width) {
        case 1:
            return isUnsigned ? CheckTimes<uint8_t>(watermark, times, keys, rows, selection, error)
                : CheckTimes<int8_t>(watermark, times, keys, rows, selection, error);
        case 2:
            return isUnsigned ? CheckTimes<uint16_t>(watermark, times, keys, rows, selection, error)
                : CheckTimes<int16_t>(watermark, times, keys, rows, selection, error);
        case 4:
            return isUnsigned ? CheckTimes<uint32_t>(watermark, times, keys, rows, selection, error)
                : CheckTimes<int32_t>(watermark, times, keys, rows, selection, error);
        case 8:
            return isUnsigned ? CheckTimes<uint64_t>(watermark, times, keys, rows, selection, error)
                : CheckTimes<int64_t>(watermark, times, keys, rows, selection, error);
        default:
            throw std::logic_error(std::format("Kafka scan: an event time of {} bytes", type.Width));
    }
}

std::string TimeText(const TValueType& type, uint64_t key) {
    if (type.Kind == EValueKind::Unsigned) {
        return std::to_string(key);
    }
    const auto time = SignedTime(key);
    if (type.Kind == EValueKind::Timestamp) {
        return FormatTimestamp(time);
    }
    return type.Kind == EValueKind::Date ? FormatDate(time) : std::to_string(time);
}

} // namespace

std::vector<TKafkaColumn> KafkaColumns(const std::vector<std::pair<std::string, NQumir::NAst::TTypePtr>>& fields) {
    std::vector<TKafkaColumn> columns;
    columns.reserve(fields.size());
    for (size_t field = 0; field < fields.size(); ++field) {
        columns.push_back({.Name = fields[field].first, .Type = PrintTypeText(fields[field].second), .Field = field});
    }
    return columns;
}

TSchema KafkaSchema(NQumir::NAst::TTypeFactory& types, const std::vector<TKafkaColumn>& columns) {
    TSchema schema;
    schema.Columns.reserve(columns.size());
    for (const auto& column : columns) {
        schema.Columns.push_back({.Name = column.Name, .Type = ParseTypeText(types, column.Type)});
    }
    return schema;
}

TKafkaSource::TKafkaSource(
    std::string path,
    std::string topic,
    const std::vector<TKafkaColumn>& columns,
    const std::optional<std::unordered_set<std::string>>& restrictedColumns,
    std::shared_ptr<const TRawCodec> codec,
    std::optional<std::vector<int32_t>> partitions,
    TKafkaAttach attach,
    TLateness lateness,
    const std::optional<TDedup>& dedup)
    : Path_(std::move(path))
    , Topic_(std::move(topic))
    , Codec_(std::move(codec))
    , Partitions_(std::move(partitions))
    , Attach_(std::move(attach))
    , Lateness_(lateness)
    , DedupTtl_(dedup ? dedup->Ttl : 0)
{
    for (const auto& column : columns) {
        if (!restrictedColumns || restrictedColumns->contains(column.Name)) {
            Columns_.push_back(column);
        }
        if (dedup && column.Name == dedup->Key) {
            DedupColumn_ = column;
        }
    }
}

TSchema TKafkaSource::Schema(NQumir::NAst::TTypeFactory& types) const {
    return KafkaSchema(types, Columns_);
}

const TStatsPtr TKafkaSource::Stats() const {
    return nullptr;
}

bool TKafkaSource::Next(TRowSet& rowSet) {
    return Read(rowSet, nullptr);
}

bool TKafkaSource::NextFiltered(TRowSet& rowSet, IScanFilter& filter) {
    return Read(rowSet, &filter);
}

bool TKafkaSource::Waiting() const {
    return Waiting_;
}

void TKafkaSource::BindWake(TSourceWake wake) {
    Wake_ = std::move(wake);
    // Unbound once its graph stops: the read ends now, while the actors that feed it run.
    if (!Wake_ && Inbox_) {
        Inbox_->Close();
        Inbox_.reset();
    }
}

void TKafkaSource::TrackEventTime(const std::string& column, uint64_t maxDedupKeys) {
    if (!Partitions_ || Partitions_->size() != 1) {
        throw std::logic_error(Path_ + ": a Kafka scan checks event time only on a lane of one partition");
    }
    const auto found = std::ranges::find(Columns_, column, &TKafkaColumn::Name);
    if (found == Columns_.end()) {
        throw std::logic_error(std::format("{}: the scan reads no column {}", Path_, column));
    }
    NQumir::NAst::TTypeFactory types;
    const auto type = ValueTypeOf(ParseTypeText(types, found->Type));
    if (!type || (type->Kind != EValueKind::Signed && type->Kind != EValueKind::Unsigned
            && type->Kind != EValueKind::Date && type->Kind != EValueKind::Timestamp))
    {
        throw std::logic_error(std::format("{}: event time column {} is {}, not an integer, a DATE or a TIMESTAMP",
            Path_, column, found->Type));
    }
    EventTime_.emplace(static_cast<size_t>(found - Columns_.begin()), *type, Lateness_, DedupTtl_, maxDedupKeys);
}

TKafkaSource::TEventTime::TEventTime(size_t column, TValueType type, TLateness lateness, uint64_t dedupTtl,
    uint64_t maxDedupKeys)
    : Column(column)
    , Type(type)
    , Watermark(lateness, type.Kind != EValueKind::Unsigned, dedupTtl, maxDedupKeys)
{}

uint64_t TKafkaSource::Watermark() const {
    return EventTime_ ? EventTime_->Watermark.Watermark() : 0;
}

bool TKafkaSource::Idle() const {
    return Inbox_ && Inbox_->Idle();
}

TDroppedRows TKafkaSource::DroppedRows() const {
    return EventTime_ ? EventTime_->Watermark.Dropped() : TDroppedRows{};
}

bool TKafkaSource::CheckEventTime(const std::vector<std::string>& values, const std::vector<int64_t>& offsets,
    const uint8_t* times, TDedupKeys keys, size_t rows, std::unique_ptr<uint8_t[]>& selection)
{
    auto& eventTime = *EventTime_;
    const auto error = [&]<class TWhy>(const TWhy& why) {
        if constexpr (std::is_same_v<TWhy, TTooManyKeys>) {
            return NQumir::TError(std::format("{}: Kafka topic '{}' partition {}: {}", Path_, Topic_,
                (*Partitions_)[0], eventTime.Watermark.KeysRule(why, TimeText(eventTime.Type, why.WatermarkKey))));
        } else {
            // The value that holds the row names its offset.
            size_t value = 0;
            size_t end = *Codec_->Rows(values[0]);
            while (end <= why.Row) {
                end += *Codec_->Rows(values[++value]);
            }
            return NQumir::TError(std::format(
                "{}: Kafka topic '{}' partition {} offset {}: event time {} in column {} is before {}{}",
                Path_, Topic_, (*Partitions_)[0], offsets[value], TimeText(eventTime.Type, why.TimeKey),
                Columns_[eventTime.Column].Name, TimeText(eventTime.Type, why.BoundKey), eventTime.Watermark.Rule()));
        }
    };
    return CheckTimes(eventTime.Type, eventTime.Watermark, times, keys, rows, selection, error);
}

bool TKafkaSource::Read(TRowSet& rowSet, IScanFilter* filter) {
    if (!Partitions_) {
        throw std::logic_error(Path_ + ": a Kafka scan reads the partitions of its lane");
    }
    Waiting_ = false;
    std::vector<std::string> values;
    // The offset of each value, for an event-time error; empty without event time.
    std::vector<int64_t> offsets;
    size_t rows = 0;
    if (!Wake_) {
        throw std::logic_error(Path_ + ": a Kafka scan runs only where its task can wait");
    }
    while (values.empty()) {
        if (!Inbox_) {
            if (NextPartition_ == Partitions_->size()) {
                return false;
            }
            Inbox_ = Attach_((*Partitions_)[NextPartition_++], Wake_);
        }
        while (rows < BatchRows) {
            auto message = Inbox_->Pop();
            if (!message) {
                break;
            }
            const auto valueRows = Codec_->Rows(message->Value);
            if (!valueRows) {
                throw NQumir::TError(Path_ + ": " + valueRows.error());
            }
            // A value without rows, such as a tombstone, adds nothing.
            if (*valueRows == 0) {
                continue;
            }
            rows += *valueRows;
            values.push_back(std::move(message->Value));
            if (EventTime_) {
                offsets.push_back(message->Offset);
            }
        }
        if (!values.empty()) {
            break;
        }
        switch (Inbox_->Wait()) {
            case TKafkaInbox::EWait::Ready:
                break;
            case TKafkaInbox::EWait::Ended:
                Inbox_.reset();
                break;
            case TKafkaInbox::EWait::Waiting:
                Waiting_ = true;
                return false;
        }
    }

    auto owner = std::make_unique<TBatch>(TBatch{
        .Values = std::vector<std::unique_ptr<uint8_t[]>>(Columns_.size()),
        .Columns = std::vector<TColumn>(Columns_.size()),
    });
    auto* batch = owner.get();
    auto decode = [&](size_t column) {
        auto& data = batch->Values[column];
        if (data) {
            return;
        }
        const auto field = Columns_[column].Field;
        data = std::make_unique_for_overwrite<uint8_t[]>(rows * Codec_->Width(field));
        Codec_->Decode(field, values, data.get());
        batch->Columns[column].Data = reinterpret_cast<char*>(data.get());
    };
    // Before the filter: the rows it drops are checked too, their times move W and their keys repeat.
    if (EventTime_) {
        decode(EventTime_->Column);
        // The key column, decoded apart when the scan does not read it.
        std::unique_ptr<uint8_t[]> unread;
        TDedupKeys keys;
        if (DedupColumn_) {
            const auto field = DedupColumn_->Field;
            const auto read = std::ranges::find(Columns_, field, &TKafkaColumn::Field);
            if (read != Columns_.end()) {
                const auto column = static_cast<size_t>(read - Columns_.begin());
                decode(column);
                keys.Data = batch->Values[column].get();
            } else {
                unread = std::make_unique_for_overwrite<uint8_t[]>(rows * Codec_->Width(field));
                Codec_->Decode(field, values, unread.get());
                keys.Data = unread.get();
            }
            keys.Width = Codec_->Width(field);
        }
        const auto* times = batch->Values[EventTime_->Column].get();
        if (!CheckEventTime(values, offsets, times, keys, rows, batch->Selection)) {
            rowSet = TRowSet{};
            return true;
        }
    }
    rowSet = TRowSet{
        .ColumnCount = static_cast<int64_t>(Columns_.size()),
        .RowCount = static_cast<int64_t>(rows),
        .Columns = batch->Columns.data(),
        .Selection = batch->Selection.get(),
        .Hash = nullptr,
        .Destroy = DestroyBatch,
        .Private = owner.release(),
        .RefCount = 1,
    };
    // The filter's columns are decoded first: a batch it drops whole decodes no other.
    const bool filtered = filter && filter->Begin(rows, rowSet.Selection);
    if (filtered) {
        for (const auto column : filter->Columns()) {
            decode(static_cast<size_t>(column));
        }
        if (filter->Filter(rowSet) == 0) {
            Release(&rowSet);
            rowSet = TRowSet{};
            return true;
        }
    }
    for (size_t column = 0; column < Columns_.size(); ++column) {
        decode(column);
    }
    if (filtered) {
        filter->Attach(rowSet);
    }
    return true;
}

} // namespace NKafka
} // namespace NQdb
