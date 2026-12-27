#include "source.h"

#include <qdb/plan/types/date.h>

#include <qumir/error.h>

#include <algorithm>
#include <bit>
#include <format>
#include <limits>
#include <stdexcept>
#include <utility>

namespace NQdb {

namespace {

// Rows per batch, as a Parquet scan reads them.
constexpr int64_t BatchRows = 1 << 18;

struct TBatch {
    // Every column is 8 bytes wide: an i64, a TIMESTAMP or the bits of an f64.
    std::vector<std::unique_ptr<uint64_t[]>> Values;
    std::vector<TColumn> Columns;
};

void DestroyBatch(TRowSet* rowSet) {
    delete static_cast<TBatch*>(rowSet->Private);
}

// Output `n`, from 0, of splitmix64 seeded with `seed` (Steele, Lea and Flood, "Fast Splittable
// Pseudorandom Number Generators", OOPSLA 2014, doi:10.1145/2660193.2660195). Its fixed integer
// arithmetic gives the same values on every platform; std::*_distribution do not.
uint64_t SplitMix64(uint64_t seed, uint64_t n) {
    uint64_t z = seed + (n + 1) * 0x9e3779b97f4a7c15;
    z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9;
    z = (z ^ (z >> 27)) * 0x94d049bb133111eb;
    return z ^ (z >> 31);
}

// `draw` mapped onto [min, max] by its remainder.
int64_t Uniform(uint64_t draw, int64_t min, int64_t max) {
    const uint64_t span = static_cast<uint64_t>(max) - static_cast<uint64_t>(min);
    const uint64_t offset = span == std::numeric_limits<uint64_t>::max()
        ? draw
        : draw % (span + 1);
    return static_cast<int64_t>(static_cast<uint64_t>(min) + offset);
}

// Rows [first, first + rows) of column `position` of `partition`. The seed's generator gives each
// partition a seed, a partition's generator each column one, and a column's generator each row a draw.
void Generate(const TSyntheticSpec& spec, size_t position, uint64_t partition, int64_t first, int64_t rows,
    uint64_t* values)
{
    const auto& column = spec.Columns[position];
    const uint64_t seed = SplitMix64(SplitMix64(spec.Seed, partition), position);
    switch (column.Kind) {
        case TSyntheticColumn::EKind::Timestamp:
        case TSyntheticColumn::EKind::Micros:
            for (int64_t row = 0; row < rows; ++row) {
                values[row] = static_cast<uint64_t>(spec.Time(first + row));
            }
            return;
        case TSyntheticColumn::EKind::Partition:
            std::fill_n(values, rows, partition);
            return;
        case TSyntheticColumn::EKind::Integer:
            for (int64_t row = 0; row < rows; ++row) {
                values[row] = static_cast<uint64_t>(Uniform(SplitMix64(seed, first + row), column.Min, column.Max));
            }
            return;
        case TSyntheticColumn::EKind::Float:
            for (int64_t row = 0; row < rows; ++row) {
                // Load keeps the steps within 2^53, so the conversion and the division are exact.
                const int64_t steps = Uniform(SplitMix64(seed, first + row),
                    column.Min * TSyntheticColumn::FloatSteps, column.Max * TSyntheticColumn::FloatSteps);
                values[row] = std::bit_cast<uint64_t>(static_cast<double>(steps) / TSyntheticColumn::FloatSteps);
            }
            return;
    }
    throw std::logic_error("a synthetic column of an unknown kind");
}

NQumir::NAst::TTypePtr ColumnType(NQumir::NAst::TTypeFactory& types, TSyntheticColumn::EKind kind) {
    switch (kind) {
        case TSyntheticColumn::EKind::Timestamp:
            return MakeTimestampType(types);
        case TSyntheticColumn::EKind::Micros:
        case TSyntheticColumn::EKind::Partition:
        case TSyntheticColumn::EKind::Integer:
            return types.MakeInteger(NQumir::NAst::TIntegerType::I64);
        case TSyntheticColumn::EKind::Float:
            return types.MakeFloat();
    }
    throw std::logic_error("a synthetic column of an unknown kind");
}

} // namespace

TSyntheticSource::TSyntheticSource(
    std::string path,
    std::shared_ptr<const TSyntheticSpec> spec,
    std::vector<int> partitions,
    const std::optional<std::unordered_set<std::string>>& restrictedColumns)
    : Path_(std::move(path))
    , Spec_(std::move(spec))
    , Partitions_(std::move(partitions))
{
    for (size_t column = 0; column < Spec_->Columns.size(); ++column) {
        if (!restrictedColumns || restrictedColumns->contains(Spec_->Columns[column].Name)) {
            Columns_.push_back(column);
        }
    }
}

TSchema TSyntheticSource::Schema(NQumir::NAst::TTypeFactory& types) const {
    TSchema schema;
    schema.Columns.reserve(Columns_.size());
    for (const auto position : Columns_) {
        const auto& column = Spec_->Columns[position];
        schema.Columns.push_back({.Name = column.Name, .Type = ColumnType(types, column.Kind)});
    }
    return schema;
}

const TStatsPtr TSyntheticSource::Stats() const {
    return nullptr;
}

bool TSyntheticSource::Next(TRowSet& rowSet) {
    while (Partition_ < Partitions_.size() && Row_ == Spec_->Rows) {
        ++Partition_;
        Row_ = 0;
    }
    if (Partition_ == Partitions_.size()) {
        return false;
    }
    const int64_t first = Row_;
    const int64_t rows = std::min(BatchRows, Spec_->Rows - first);
    Row_ += rows;
    auto owner = std::make_unique<TBatch>(TBatch{
        .Values = std::vector<std::unique_ptr<uint64_t[]>>(Columns_.size()),
        .Columns = std::vector<TColumn>(Columns_.size()),
    });
    auto* batch = owner.get();
    for (size_t column = 0; column < Columns_.size(); ++column) {
        auto& values = batch->Values[column];
        values = std::make_unique_for_overwrite<uint64_t[]>(static_cast<size_t>(rows));
        Generate(*Spec_, Columns_[column], static_cast<uint64_t>(Partitions_[Partition_]), first, rows, values.get());
        batch->Columns[column].Data = reinterpret_cast<char*>(values.get());
    }
    if (TracksEventTime_) {
        // A time below 0 is before every window of HOP, so W stays 0.
        Watermark_ = static_cast<uint64_t>(std::max<int64_t>(0, Spec_->Time(Row_ - 1)));
    }
    rowSet = TRowSet{
        .ColumnCount = static_cast<int64_t>(Columns_.size()),
        .RowCount = rows,
        .Columns = batch->Columns.data(),
        .Selection = nullptr,
        .Hash = nullptr,
        .Destroy = DestroyBatch,
        .Private = owner.release(),
        .RefCount = 1,
    };
    return true;
}

bool TSyntheticSource::NextFiltered(TRowSet& rowSet, IScanFilter& filter) {
    if (!Next(rowSet)) {
        return false;
    }
    FilterBatch(rowSet, filter);
    return true;
}

void TSyntheticSource::TrackEventTime(const std::string& column) {
    if (Partitions_.size() != 1) {
        throw std::logic_error(Path_ + ": a synthetic scan tracks event time only on a lane of one partition");
    }
    const auto& time = Spec_->Columns.front().Name;
    if (column != time) {
        throw NQumir::TError(std::format(
            "{}: the event time of a synthetic table is its time column {}, not {}", Path_, time, column));
    }
    TracksEventTime_ = true;
}

uint64_t TSyntheticSource::Watermark() const {
    return Watermark_;
}

} // namespace NQdb
