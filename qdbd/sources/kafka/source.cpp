#include "source.h"

#include <qdb/plan/types/type_text.h>

#include <qumir/error.h>

#include <cstdint>
#include <stdexcept>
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
    const std::vector<TKafkaColumn>& columns,
    const std::optional<std::unordered_set<std::string>>& restrictedColumns,
    std::shared_ptr<const TRawCodec> codec,
    std::optional<std::vector<int32_t>> partitions,
    TKafkaAttach attach)
    : Path_(std::move(path))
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

bool TKafkaSource::Read(TRowSet& rowSet, IScanFilter* filter) {
    if (!Partitions_) {
        throw std::logic_error(Path_ + ": a Kafka scan reads the partitions of its lane");
    }
    Waiting_ = false;
    std::vector<std::string> values;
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
            auto value = Inbox_->Pop();
            if (!value) {
                break;
            }
            const auto valueRows = Codec_->Rows(*value);
            if (!valueRows) {
                throw NQumir::TError(Path_ + ": " + valueRows.error());
            }
            // A value without rows, such as a tombstone, adds nothing.
            if (*valueRows == 0) {
                continue;
            }
            rows += *valueRows;
            values.push_back(std::move(*value));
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

    auto* batch = new TBatch{
        .Values = std::vector<std::unique_ptr<uint8_t[]>>(Columns_.size()),
        .Columns = std::vector<TColumn>(Columns_.size()),
    };
    rowSet = TRowSet{
        .ColumnCount = static_cast<int64_t>(Columns_.size()),
        .RowCount = static_cast<int64_t>(rows),
        .Columns = batch->Columns.data(),
        .Selection = nullptr,
        .Hash = nullptr,
        .Destroy = DestroyBatch,
        .Private = batch,
        .RefCount = 1,
    };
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
