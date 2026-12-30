#include "source.h"

#include <qdb/plan/types/date.h>

#include <qumir/error.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <format>
#include <limits>
#include <stdexcept>
#include <type_traits>
#include <utility>

namespace NQdb {

namespace {

// Rows per batch, as a Parquet scan reads them.
constexpr int64_t BatchRows = 1 << 18;

// The wall clock of a paced scan moves in ticks, and so it reads at most once a tick: read whenever
// its task runs, a fast stream would be read a row or two at a time, as fast as the task can run.
constexpr auto PaceTick = std::chrono::milliseconds(1);
// In the unit of the virtual clock.
constexpr double PaceTickMicros = std::chrono::duration<double, std::micro>(PaceTick).count();

struct TBatch {
    // Every column is 8 bytes wide: an i64 or a TIMESTAMP.
    std::vector<std::unique_ptr<uint64_t[]>> Values;
    std::vector<TColumn> Columns;
    // Unselects the late rows an event-time scan drops; null without them.
    std::unique_ptr<uint8_t[]> Selection;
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
// partition a seed, a partition's generator each column one, and a column's generator each row a draw:
// the time column's, at position 0, draws the jitter.
void Generate(const TSyntheticSpec& spec, size_t position, uint64_t partition, int64_t first, int64_t rows,
    uint64_t* values)
{
    const auto& column = spec.Columns[position];
    const uint64_t seed = SplitMix64(SplitMix64(spec.Seed, partition), position);
    switch (column.Kind) {
        case TSyntheticColumn::EKind::Time:
            for (int64_t row = first; row < first + rows; ++row) {
                const int64_t jitter = spec.Jitter == 0 ? 0 : Uniform(SplitMix64(seed, row), 0, spec.Jitter);
                values[row - first] = static_cast<uint64_t>(spec.Start + row * 1'000'000 / spec.Rate - jitter);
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
    }
    throw std::logic_error("a synthetic column of an unknown kind");
}

// The rows of a partition due at tick `tick` of a paced scan: row i once the virtual clock, which runs
// at the spec's speed from the first read, reaches floor(i * 10^6 / Rate).
int64_t DueRows(const TSyntheticSpec& spec, int64_t tick)
{
    const double clock = static_cast<double>(tick) * PaceTickMicros * *spec.Speed;
    const int64_t last = (spec.Rows - 1) * 1'000'000 / spec.Rate;
    if (clock >= static_cast<double>(last)) {
        return spec.Rows;
    }
    // floor(i * 10^6 / Rate) <= c for i * 10^6 < (c + 1) * Rate; c < last keeps it in range.
    const auto c = static_cast<int64_t>(clock);
    return ((c + 1) * spec.Rate + 999'999) / 1'000'000;
}

// The first tick of a paced scan at which row `row` of a partition is due.
int64_t DueTick(const TSyntheticSpec& spec, int64_t row)
{
    const auto clock = static_cast<double>(row * 1'000'000 / spec.Rate);
    return static_cast<int64_t>(std::ceil(clock / *spec.Speed / PaceTickMicros));
}

NQumir::NAst::TTypePtr ColumnType(NQumir::NAst::TTypeFactory& types, TSyntheticColumn::EKind kind) {
    switch (kind) {
        case TSyntheticColumn::EKind::Time:
            return MakeTimestampType(types);
        case TSyntheticColumn::EKind::Partition:
        case TSyntheticColumn::EKind::Integer:
            return types.MakeInteger(NQumir::NAst::TIntegerType::I64);
    }
    throw std::logic_error("a synthetic column of an unknown kind");
}

} // namespace

TSchema SyntheticSchema(
    NQumir::NAst::TTypeFactory& types, const TSyntheticSpec& spec, const std::vector<size_t>& positions)
{
    TSchema schema;
    schema.Columns.reserve(positions.size());
    for (const auto position : positions) {
        const auto& column = spec.Columns[position];
        schema.Columns.push_back({.Name = column.Name, .Type = ColumnType(types, column.Kind)});
    }
    return schema;
}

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
    return SyntheticSchema(types, *Spec_, Columns_);
}

const TStatsPtr TSyntheticSource::Stats() const {
    return nullptr;
}

bool TSyntheticSource::Next(TRowSet& rowSet) {
    Waiting_ = false;
    while (Partition_ < Partitions_.size() && Row_ == Spec_->Rows) {
        ++Partition_;
        Row_ = 0;
    }
    if (Partition_ == Partitions_.size()) {
        return false;
    }
    const int64_t first = Row_;
    int64_t due = Spec_->Rows;
    // One clock read per batch: the unpaced scan reads none.
    if (Spec_->Speed) {
        if (!Wake_) {
            throw std::logic_error(Path_ + ": a paced synthetic scan runs only where its task can wait");
        }
        const auto now = std::chrono::steady_clock::now();
        if (!Started_) {
            Started_ = now;
        }
        const int64_t tick = (now - *Started_) / PaceTick;
        due = DueRows(*Spec_, tick);
        if (due == first) {
            const auto time = *Started_ + std::max(tick + 1, DueTick(*Spec_, first)) * PaceTick;
            Waiting_ = true;
            if (WakeTime_ != time) {
                WakeTime_ = time;
                Wake_(time);
            }
            return false;
        }
    }
    const int64_t rows = std::min(BatchRows, due - first);
    Row_ += rows;
    auto owner = std::make_unique<TBatch>(TBatch{
        .Values = std::vector<std::unique_ptr<uint64_t[]>>(Columns_.size()),
        .Columns = std::vector<TColumn>(Columns_.size()),
    });
    auto* batch = owner.get();
    const auto partition = static_cast<uint64_t>(Partitions_[Partition_]);
    for (size_t column = 0; column < Columns_.size(); ++column) {
        auto& values = batch->Values[column];
        values = std::make_unique_for_overwrite<uint64_t[]>(static_cast<size_t>(rows));
        Generate(*Spec_, Columns_[column], partition, first, rows, values.get());
        batch->Columns[column].Data = reinterpret_cast<char*>(values.get());
    }
    if (EventTime_) {
        const auto* times = batch->Values[EventTimeColumn_].get();
        const auto timeKey = [times](size_t row) {
            return TimeKey(static_cast<int64_t>(times[row]));
        };
        // The key column, generated apart when the scan does not read it.
        std::unique_ptr<uint64_t[]> unread;
        TDedupKeys keys;
        if (Spec_->Dedup) {
            const auto read = std::ranges::find(Columns_, DedupColumn_);
            const uint64_t* values = nullptr;
            if (read != Columns_.end()) {
                values = batch->Values[static_cast<size_t>(read - Columns_.begin())].get();
            } else {
                unread = std::make_unique_for_overwrite<uint64_t[]>(static_cast<size_t>(rows));
                Generate(*Spec_, DedupColumn_, partition, first, rows, unread.get());
                values = unread.get();
            }
            keys = {.Data = reinterpret_cast<const uint8_t*>(values), .Width = sizeof(uint64_t)};
        }
        const auto error = [&]<class TWhy>(const TWhy& why) {
            if constexpr (std::is_same_v<TWhy, TPartitionWatermark::TTooManyKeys>) {
                return NQumir::TError(std::format("{}: partition {}: {}", Path_, partition,
                    EventTime_->KeysRule(why, FormatTimestamp(SignedTime(why.WatermarkKey)))));
            } else {
                return NQumir::TError(std::format("{}: partition {} row {}: event time {} in column {} is before {}{}",
                    Path_, partition, first + static_cast<int64_t>(why.Row), FormatTimestamp(SignedTime(why.TimeKey)),
                    Spec_->Columns.front().Name, FormatTimestamp(SignedTime(why.BoundKey)), EventTime_->Rule()));
            }
        };
        if (!EventTime_->Check(static_cast<size_t>(rows), timeKey, keys, batch->Selection, error)) {
            rowSet = TRowSet{};
            return true;
        }
    }
    rowSet = TRowSet{
        .ColumnCount = static_cast<int64_t>(Columns_.size()),
        .RowCount = rows,
        .Columns = batch->Columns.data(),
        .Selection = batch->Selection.get(),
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

bool TSyntheticSource::Waiting() const {
    return Waiting_;
}

void TSyntheticSource::BindWake(TSourceWake wake) {
    Wake_ = std::move(wake);
}

void TSyntheticSource::TrackEventTime(const std::string& column, uint64_t maxDedupKeys) {
    if (Partitions_.size() != 1) {
        throw std::logic_error(Path_ + ": a synthetic scan tracks event time only on a lane of one partition");
    }
    if (column != Spec_->Columns.front().Name) {
        throw std::logic_error(std::format("{}: the event time is in the time column, not in {}", Path_, column));
    }
    const auto found = std::ranges::find(Columns_, size_t{0});
    if (found == Columns_.end()) {
        throw std::logic_error(std::format("{}: the scan reads no column {}", Path_, column));
    }
    EventTimeColumn_ = static_cast<size_t>(found - Columns_.begin());
    EventTime_.emplace(Spec_->Lateness, true, Spec_->Dedup ? Spec_->Dedup->Ttl : 0, maxDedupKeys);
    if (Spec_->Dedup) {
        DedupColumn_ = static_cast<size_t>(
            std::ranges::find(Spec_->Columns, Spec_->Dedup->Key, &TSyntheticColumn::Name) - Spec_->Columns.begin());
    }
}

uint64_t TSyntheticSource::Watermark() const {
    return EventTime_ ? EventTime_->Watermark() : 0;
}

TDroppedRows TSyntheticSource::DroppedRows() const {
    return EventTime_ ? EventTime_->Dropped() : TDroppedRows{};
}

} // namespace NQdb
