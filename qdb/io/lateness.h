#pragma once

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <type_traits>

namespace NQdb {

namespace NUtils {
class TConfig;
class TConfigSchema;
} // namespace NUtils

// What a late row of a stream does, at its scan and at a windowed aggregate over it (wiki
// Stream-correctness-plan, stages 1 and 3).
enum class ELateRows {
    Drop,
    Fail,
};

// The options `lateness` and `late` of a stream table: the disorder bound B of its time column, in
// the units of that column, and what a late row does.
struct TLateness {
    uint64_t Bound = 0;
    ELateRows Late = ELateRows::Fail;
};

// The late rows a query dropped by `late = drop`. Rows: rows of its stream tables, which their scans
// dropped (ISource::LateRows). WindowRows: copies of rows into closed windows, which its windowed
// aggregates dropped (TKernelTask::LateWindowRows); HOP copies a row into each of its windows, so a
// row of overlapping windows can give several, and one in a window still open is in the answer too.
struct TLateCounts {
    uint64_t Rows = 0;
    uint64_t WindowRows = 0;

    TLateCounts& operator+=(const TLateCounts& other)
    {
        Rows += other.Rows;
        WindowRows += other.WindowRows;
        return *this;
    }
};

// Adds `lateness` and `late` to the section that `schema` declares last.
NUtils::TConfigSchema& AddLatenessKeys(NUtils::TConfigSchema& schema);

// The lateness of a table whose `section` has the keys of AddLatenessKeys; `late` defaults to drop
// when lateness > 0, else to fail.
TLateness LatenessOf(const NUtils::TConfig& config, std::string_view section);

inline constexpr uint64_t TimeSignBit = uint64_t{1} << 63;

// The key of a time: keys order as the times do, so a signed time has its sign bit flipped, and key 0
// is below every time.
template <typename T>
uint64_t TimeKey(T time)
{
    // A signed time converts sign-extended.
    uint64_t key = static_cast<uint64_t>(time);
    if constexpr (std::is_signed_v<T>) {
        key ^= TimeSignBit;
    }
    return key;
}

// The signed time of a key.
inline int64_t SignedTime(uint64_t key)
{
    return static_cast<int64_t>(key ^ TimeSignBit);
}

// The event time of the scan lane of one partition, over the keys of its times. A row below the max
// time of the earlier batches less B is late, as W, that value clamped at 0, may have closed its
// windows; a row below the max of its own batch less B is not. With B = 0 and fail each row is checked
// against the one before it, the order rule of #1254.
class TPartitionWatermark {
public:
    // A late row that fails the query: the key of its time and the key it is below.
    struct TLateRow {
        size_t Row = 0;
        uint64_t TimeKey = 0;
        uint64_t BoundKey = 0;
    };

    // `isSigned`: the keys are of signed times.
    TPartitionWatermark(TLateness lateness, bool isSigned);

    // Checks the keys `time(row)` of a batch of `rows`, in order. Fail: throws `error(the first late
    // row)`. Drop: clears the byte of each late row in `selection`, made with every row selected at
    // the first one, and counts the row. Returns false when no row is kept: the source drops the
    // batch whole.
    template <class TTimeOf, class TErrorOf>
    bool Check(size_t rows, TTimeOf&& time, std::unique_ptr<uint8_t[]>& selection, TErrorOf&& error)
    {
        const bool strict = Lateness_.Bound == 0 && Lateness_.Late == ELateRows::Fail;
        const uint64_t floor = FloorKey();
        uint64_t dropped = 0;
        for (size_t row = 0; row < rows; ++row) {
            const uint64_t key = time(row);
            const uint64_t bound = strict ? Max_ : floor;
            if (key >= bound) {
                Max_ = std::max(Max_, key);
                continue;
            }
            if (Lateness_.Late == ELateRows::Fail) {
                throw error(TLateRow{.Row = row, .TimeKey = key, .BoundKey = bound});
            }
            if (!selection) {
                selection = std::make_unique_for_overwrite<uint8_t[]>(rows);
                std::fill_n(selection.get(), rows, uint8_t{1});
            }
            selection[row] = 0;
            ++dropped;
        }
        Dropped_.fetch_add(dropped, std::memory_order_relaxed);
        return dropped < rows;
    }

    // W on HOP's time order: max(0, the max time read - B), 0 before any row. A time below 0 is
    // before every window of HOP.
    uint64_t Watermark() const;
    // The late rows dropped; any thread may read it while the scan runs.
    uint64_t Dropped() const;
    // Why a late row fails the query, after "is before <its TLateRow::BoundKey>".
    std::string Rule() const;

private:
    // The max time read less B as a key, 0 before any row: a row of the next batch below it is late.
    uint64_t FloorKey() const;

    const TLateness Lateness_;
    const bool Signed_;
    uint64_t Max_ = 0;
    std::atomic<uint64_t> Dropped_ = 0;
};

} // namespace NQdb
