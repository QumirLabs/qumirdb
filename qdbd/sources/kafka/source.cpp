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
};

void DestroyBatch(TRowSet* rowSet) {
    delete static_cast<TBatch*>(rowSet->Private);
}

// Keys order as the times do: a signed time has its sign bit flipped.
constexpr uint64_t SignBit = uint64_t{1} << 63;

// A row whose event time is below the one before it.
struct TDecrease {
    size_t Row = 0;
    uint64_t Key = 0;
};

// From `last`, the key of the time before them, the first of `rows` times that is below the one
// before it; `last` ends as the key of the last time that is not.
template <typename T>
std::optional<TDecrease> FindDecrease(const uint8_t* times, size_t rows, uint64_t& last) {
    for (size_t row = 0; row < rows; ++row) {
        T time;
        std::memcpy(&time, times + row * sizeof(T), sizeof(T));
        // A signed time converts sign-extended.
        uint64_t key = static_cast<uint64_t>(time);
        if constexpr (std::is_signed_v<T>) {
            key ^= SignBit;
        }
        if (key < last) {
            return TDecrease{.Row = row, .Key = key};
        }
        last = key;
    }
    return std::nullopt;
}

std::optional<TDecrease> FindDecrease(const TValueType& type, const uint8_t* times, size_t rows, uint64_t& last) {
    const bool isUnsigned = type.Kind == EValueKind::Unsigned;
    switch (type.Width) {
        case 1:
            return isUnsigned ? FindDecrease<uint8_t>(times, rows, last) : FindDecrease<int8_t>(times, rows, last);
        case 2:
            return isUnsigned ? FindDecrease<uint16_t>(times, rows, last) : FindDecrease<int16_t>(times, rows, last);
        case 4:
            return isUnsigned ? FindDecrease<uint32_t>(times, rows, last) : FindDecrease<int32_t>(times, rows, last);
        case 8:
            return isUnsigned ? FindDecrease<uint64_t>(times, rows, last) : FindDecrease<int64_t>(times, rows, last);
        default:
            throw std::logic_error(std::format("Kafka scan: an event time of {} bytes", type.Width));
    }
}

std::string TimeText(const TValueType& type, uint64_t key) {
    if (type.Kind == EValueKind::Unsigned) {
        return std::to_string(key);
    }
    const auto time = static_cast<int64_t>(key ^ SignBit);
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
    TKafkaAttach attach)
    : Path_(std::move(path))
    , Topic_(std::move(topic))
    , Codec_(std::move(codec))
    , Partitions_(std::move(partitions))
    , Attach_(std::move(attach))
{
    for (const auto& column : columns) {
        if (!restrictedColumns || restrictedColumns->contains(column.Name)) {
            Columns_.push_back(column);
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

void TKafkaSource::TrackEventTime(const std::string& column) {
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
    EventTime_ = TEventTime{.Column = static_cast<size_t>(found - Columns_.begin()), .Type = *type};
}

uint64_t TKafkaSource::Watermark() const {
    if (!EventTime_) {
        return 0;
    }
    const auto key = EventTime_->Last;
    if (EventTime_->Type.Kind == EValueKind::Unsigned) {
        return key;
    }
    // A time below zero is before every window of HOP, so W stays 0.
    return key < SignBit ? 0 : key ^ SignBit;
}

void TKafkaSource::CheckEventTime(const std::vector<std::string>& values, const std::vector<int64_t>& offsets,
    const uint8_t* times, size_t rows)
{
    auto& eventTime = *EventTime_;
    const auto decrease = FindDecrease(eventTime.Type, times, rows, eventTime.Last);
    if (!decrease) {
        return;
    }
    // The value that holds the row names its offset.
    size_t value = 0;
    size_t end = *Codec_->Rows(values[0]);
    while (end <= decrease->Row) {
        end += *Codec_->Rows(values[++value]);
    }
    throw NQumir::TError(std::format(
        "{}: Kafka topic '{}' partition {} offset {}: event time {} in column {} is before {}, the time of the row "
        "before it; event time must not decrease within a partition",
        Path_, Topic_, (*Partitions_)[0], offsets[value], TimeText(eventTime.Type, decrease->Key),
        Columns_[eventTime.Column].Name, TimeText(eventTime.Type, eventTime.Last)));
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
    // Before the filter: the rows it drops are checked too, and their times move W.
    if (EventTime_) {
        decode(EventTime_->Column);
        CheckEventTime(values, offsets, batch->Values[EventTime_->Column].get(), rows);
    }
    rowSet = TRowSet{
        .ColumnCount = static_cast<int64_t>(Columns_.size()),
        .RowCount = static_cast<int64_t>(rows),
        .Columns = batch->Columns.data(),
        .Selection = nullptr,
        .Hash = nullptr,
        .Destroy = DestroyBatch,
        .Private = owner.release(),
        .RefCount = 1,
    };
    // The filter's columns are decoded first: a batch it drops whole decodes no other.
    const bool filtered = filter && filter->Begin(rows);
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
