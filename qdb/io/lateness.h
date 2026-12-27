#pragma once

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <type_traits>

namespace NQdb {

namespace NUtils {
class TConfig;
class TConfigSchema;
} // namespace NUtils

// What the scan of a stream does with a late row (wiki Stream-correctness-plan, stage 1).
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

// W_p of the scan lane of one partition, over the keys of its times: max(0, max time read - B), which
// is monotone because the max is. A row below the W of the start of its batch is late, as that W may
// have closed its windows; a row of the batch above it is not. With B = 0 and fail each row is checked
// against the one before it, the order rule of #1254.
class TPartitionWatermark {
public:
    // A late row that fails the query, and the key it is below.
    struct TLateRow {
        size_t Row = 0;
        uint64_t Time = 0;
        uint64_t Bound = 0;
    };

    // `isSigned`: the keys are of signed times.
    TPartitionWatermark(TLateness lateness, bool isSigned);

    // Checks the keys `time(row)` of a batch of `rows`, in order. Fail: returns the first late row.
    // Drop: clears the byte of each late row in `selection`, made with every row selected at the
    // first one, and counts the row.
    template <class TTimeOf>
    std::optional<TLateRow> Check(size_t rows, TTimeOf&& time, std::unique_ptr<uint8_t[]>& selection)
    {
        const bool strict = Lateness_.Bound == 0 && Lateness_.Late == ELateRows::Fail;
        const uint64_t sent = BoundKey();
        uint64_t dropped = 0;
        for (size_t row = 0; row < rows; ++row) {
            const uint64_t key = time(row);
            const uint64_t bound = strict ? Max_ : sent;
            if (key >= bound) {
                Max_ = std::max(Max_, key);
                continue;
            }
            if (Lateness_.Late == ELateRows::Fail) {
                return TLateRow{.Row = row, .Time = key, .Bound = bound};
            }
            if (!selection) {
                selection = std::make_unique_for_overwrite<uint8_t[]>(rows);
                std::fill_n(selection.get(), rows, uint8_t{1});
            }
            selection[row] = 0;
            ++dropped;
        }
        Dropped_.fetch_add(dropped, std::memory_order_relaxed);
        return std::nullopt;
    }

    // W on HOP's time order: 0 before any row, and while max - B is below 0, which is before every
    // window of HOP.
    uint64_t Watermark() const;
    // The late rows dropped; any thread may read it while the scan runs.
    uint64_t Dropped() const;
    // Why a late row fails the query, after "is before <its TLateRow::Bound>".
    std::string Rule() const;

private:
    // W as a key; 0 before any row.
    uint64_t BoundKey() const;

    const TLateness Lateness_;
    const bool Signed_;
    uint64_t Max_ = 0;
    std::atomic<uint64_t> Dropped_ = 0;
};

} // namespace NQdb
