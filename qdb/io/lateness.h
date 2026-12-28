#pragma once

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <functional>
#include <memory>
#include <optional>
#include <queue>
#include <string>
#include <string_view>
#include <type_traits>
#include <unordered_map>
#include <utility>
#include <vector>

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

// The options `dedup_key` and `dedup_ttl` of a stream table: the column whose repeated values its
// scan lanes drop, and how far in event time a repeat is dropped, in the units of the time column, as B.
struct TDedup {
    std::string Key;
    uint64_t Ttl = 0;
};

// The rows a query dropped. Late: rows of its stream tables below the watermark of their partition,
// which their scans dropped by `late = drop` (ISource::DroppedRows). LateWindow: copies of rows into
// closed windows, which its windowed aggregates dropped (TKernelTask::LateWindowRows); HOP copies a
// row into each of its windows, so a row of overlapping windows can give several, and one in a window
// still open is in the answer too. Duplicate: rows whose dedup key their scan lane kept.
struct TDroppedRows {
    uint64_t Late = 0;
    uint64_t LateWindow = 0;
    uint64_t Duplicate = 0;

    TDroppedRows& operator+=(const TDroppedRows& other)
    {
        Late += other.Late;
        LateWindow += other.LateWindow;
        Duplicate += other.Duplicate;
        return *this;
    }
};

// Adds `lateness` and `late` to the section that `schema` declares last.
NUtils::TConfigSchema& AddLatenessKeys(NUtils::TConfigSchema& schema);

// The lateness of a table whose `section` has the keys of AddLatenessKeys; `late` defaults to drop
// when lateness > 0, else to fail.
TLateness LatenessOf(const NUtils::TConfig& config, std::string_view section);

// Adds `dedup_key` and `dedup_ttl` to the section that `schema` declares last.
NUtils::TConfigSchema& AddDedupKeys(NUtils::TConfigSchema& schema);

// The dedup of a table whose `section` has the keys of AddDedupKeys, nullopt without them; an error
// when only one is set. The table checks that the key is a column of its own.
std::expected<std::optional<TDedup>, std::string> DedupOf(const NUtils::TConfig& config, std::string_view section);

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

// The dedup key column of a batch: `Width` bytes a row. Rows of one key have equal bytes.
struct TDedupKeys {
    const uint8_t* Data = nullptr;
    size_t Width = 0;
};

// The event time of the scan lane of one partition, over the keys of its times. A row below the max
// time of the earlier batches less B is late, as W, that value clamped at 0, may have closed its
// windows; a row below the max of its own batch less B is not. With B = 0 and fail each row is checked
// against the one before it, the order rule of #1254. With a dedup TTL a row that is not late is a
// duplicate when the lane kept a row of its key at a time at or above its own less the TTL; a later
// kept row counts too, as rows within B come out of order. The keys kept are capped
// (stream:max_dedup_keys): when event time stalls, none is evicted.
class TPartitionWatermark {
public:
    // A late row that fails the query: the key of its time and the key it is below.
    struct TLateRow {
        size_t Row = 0;
        uint64_t TimeKey = 0;
        uint64_t BoundKey = 0;
    };

    // More dedup keys than the lane may keep, after a batch: their count and W of the lane as a key.
    struct TTooManyKeys {
        size_t Keys = 0;
        uint64_t WatermarkKey = 0;
    };

    // `isSigned`: the keys are of signed times. `dedupTtl`: above 0, the TTL of the dedup keys, of
    // which the lane keeps at most `maxDedupKeys`.
    TPartitionWatermark(TLateness lateness, bool isSigned, uint64_t dedupTtl, uint64_t maxDedupKeys);

    // Checks the keys `time(row)` of a batch of `rows`, in order. Fail: throws `error(the first late
    // row)`. Drop: clears the byte of each late row in `selection`, made with every row selected at
    // the first one, and counts the row. With a dedup TTL a duplicate by its key in `keys` is dropped
    // and counted too; a late row is no duplicate and keeps no key. More keys kept than the lane may
    // keep throw `error(TTooManyKeys)`. Returns false when no row is kept: the source drops the batch
    // whole.
    template <class TTimeOf, class TErrorOf>
    bool Check(size_t rows, TTimeOf&& time, TDedupKeys keys, std::unique_ptr<uint8_t[]>& selection,
        TErrorOf&& error)
    {
        const bool strict = Lateness_.Bound == 0 && Lateness_.Late == ELateRows::Fail;
        const uint64_t floor = FloorKey();
        uint64_t late = 0;
        uint64_t duplicates = 0;
        for (size_t row = 0; row < rows; ++row) {
            const uint64_t timeKey = time(row);
            const uint64_t bound = strict ? Max_ : floor;
            if (timeKey >= bound) {
                Max_ = std::max(Max_, timeKey);
                if (DedupTtl_ > 0 && IsDuplicate(keys, row, timeKey)) {
                    Unselect(selection, rows, row);
                    ++duplicates;
                }
                continue;
            }
            if (Lateness_.Late == ELateRows::Fail) {
                throw error(TLateRow{.Row = row, .TimeKey = timeKey, .BoundKey = bound});
            }
            Unselect(selection, rows, row);
            ++late;
        }
        Late_.fetch_add(late, std::memory_order_relaxed);
        Duplicates_.fetch_add(duplicates, std::memory_order_relaxed);
        if (DedupTtl_ > 0) {
            // A row of a later batch that is not late has a time at or above the floor, so a key kept
            // below it less the TTL is no duplicate of it: the cap counts only the keys that can be.
            const uint64_t next = FloorKey();
            EvictKeys(next);
            // Once a batch, not per row: the lane holds at most one batch of keys past the cap.
            if (Keys_.size() > MaxDedupKeys_) {
                throw error(TTooManyKeys{.Keys = Keys_.size(), .WatermarkKey = next});
            }
        }
        return late + duplicates < rows;
    }

    // W on HOP's time order: max(0, the max time read - B), 0 before any row. A time below 0 is
    // before every window of HOP.
    uint64_t Watermark() const;
    // The late and the duplicate rows dropped; any thread may read them while the scan runs.
    TDroppedRows Dropped() const;
    // Why a late row fails the query, after "is before <its TLateRow::BoundKey>".
    std::string Rule() const;
    // Why too many dedup keys fail the query, after the lane; `watermark` is its W as text.
    std::string KeysRule(const TTooManyKeys& keys, std::string_view watermark) const;

private:
    // The max time read less B as a key, 0 before any row: a row of the next batch below it is late.
    uint64_t FloorKey() const;
    // Forgets the keys whose latest kept time is below `floor` less the TTL.
    void EvictKeys(uint64_t floor);
    // Whether `row` at the time key `timeKey` is a duplicate; if not, its key is kept at that time.
    bool IsDuplicate(TDedupKeys keys, size_t row, uint64_t timeKey);
    // Clears the byte of `row` in `selection`, made with all `rows` selected at the first one.
    static void Unselect(std::unique_ptr<uint8_t[]>& selection, size_t rows, size_t row);

    const TLateness Lateness_;
    const bool Signed_;
    const uint64_t DedupTtl_;
    const uint64_t MaxDedupKeys_;
    uint64_t Max_ = 0;
    std::atomic<uint64_t> Late_ = 0;
    std::atomic<uint64_t> Duplicates_ = 0;
    // The latest time key each key was kept at, and the (time, key) of every keep in time order; an
    // entry whose time is not the key's latest is stale.
    std::unordered_map<uint64_t, uint64_t> Keys_;
    std::priority_queue<std::pair<uint64_t, uint64_t>, std::vector<std::pair<uint64_t, uint64_t>>, std::greater<>>
        Expiry_;
};

} // namespace NQdb
