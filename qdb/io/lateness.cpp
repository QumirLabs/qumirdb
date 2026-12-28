#include "lateness.h"

#include <qdb/utils/config.h>

#include <cstring>
#include <format>
#include <string>

namespace NQdb {

NUtils::TConfigSchema& AddLatenessKeys(NUtils::TConfigSchema& schema)
{
    return schema
        .Int("lateness", 0,
            "the disorder bound of the time column, in its units (microseconds for a TIMESTAMP, days for a DATE)")
        .Enum("late", {"drop", "fail"}, "fail",
            "what a late row does, at the scan or at a windowed aggregate: drop drops and counts it, fail "
            "fails the query; unset, drop when lateness > 0");
}

TLateness LatenessOf(const NUtils::TConfig& config, std::string_view section)
{
    const auto bound = static_cast<uint64_t>(config.GetInt(section, "lateness"));
    const bool drop = config.IsSet(section, "late") ? config.GetString(section, "late") == "drop" : bound > 0;
    return {.Bound = bound, .Late = drop ? ELateRows::Drop : ELateRows::Fail};
}

NUtils::TConfigSchema& AddDedupKeys(NUtils::TConfigSchema& schema)
{
    return schema
        .String("dedup_key", "",
            "the column whose repeated values are dropped: a row is a duplicate when its partition kept a "
            "row of its key at a time at or above its own less dedup_ttl; only with dedup_ttl")
        .Int("dedup_ttl", 1,
            "how far in event time a repeat of a key is dropped, in the units of the time column, as "
            "lateness; only with dedup_key",
            1);
}

std::expected<std::optional<TDedup>, std::string> DedupOf(const NUtils::TConfig& config, std::string_view section)
{
    const bool key = config.IsSet(section, "dedup_key");
    const bool ttl = config.IsSet(section, "dedup_ttl");
    if (key != ttl) {
        return std::unexpected(std::format("'{}' without '{}' in [{}]: set both or neither",
            key ? "dedup_key" : "dedup_ttl", key ? "dedup_ttl" : "dedup_key", section));
    }
    if (!key) {
        return std::nullopt;
    }
    return TDedup{
        .Key = config.GetString(section, "dedup_key"),
        .Ttl = static_cast<uint64_t>(config.GetInt(section, "dedup_ttl")),
    };
}

TPartitionWatermark::TPartitionWatermark(TLateness lateness, bool isSigned, uint64_t dedupTtl,
    uint64_t maxDedupKeys)
    : Lateness_(lateness)
    , Signed_(isSigned)
    , DedupTtl_(dedupTtl)
    , MaxDedupKeys_(maxDedupKeys)
{}

uint64_t TPartitionWatermark::FloorKey() const
{
    return Max_ > Lateness_.Bound ? Max_ - Lateness_.Bound : 0;
}

uint64_t TPartitionWatermark::Watermark() const
{
    const auto key = FloorKey();
    if (!Signed_) {
        return key;
    }
    return key < TimeSignBit ? 0 : key ^ TimeSignBit;
}

TDroppedRows TPartitionWatermark::Dropped() const
{
    return {
        .Late = Late_.load(std::memory_order_relaxed),
        .Duplicate = Duplicates_.load(std::memory_order_relaxed),
    };
}

void TPartitionWatermark::EvictKeys(uint64_t floor)
{
    const uint64_t evicted = floor > DedupTtl_ ? floor - DedupTtl_ : 0;
    while (!Expiry_.empty() && Expiry_.top().first < evicted) {
        const auto [time, key] = Expiry_.top();
        Expiry_.pop();
        if (const auto found = Keys_.find(key); found != Keys_.end() && found->second == time) {
            Keys_.erase(found);
        }
    }
}

bool TPartitionWatermark::IsDuplicate(TDedupKeys keys, size_t row, uint64_t timeKey)
{
    // The bytes of a narrower key fill the low addresses of the word: one key, one word.
    uint64_t key = 0;
    std::memcpy(&key, keys.Data + row * keys.Width, keys.Width);
    const auto [found, inserted] = Keys_.try_emplace(key, timeKey);
    if (!inserted) {
        // A kept time above the row's is a duplicate too; the kept time only goes up.
        if (timeKey <= found->second || timeKey - found->second <= DedupTtl_) {
            return true;
        }
        found->second = timeKey;
    }
    Expiry_.emplace(timeKey, key);
    return false;
}

void TPartitionWatermark::Unselect(std::unique_ptr<uint8_t[]>& selection, size_t rows, size_t row)
{
    if (!selection) {
        selection = std::make_unique_for_overwrite<uint8_t[]>(rows);
        std::fill_n(selection.get(), rows, uint8_t{1});
    }
    selection[row] = 0;
}

std::string TPartitionWatermark::Rule() const
{
    if (Lateness_.Bound == 0) {
        return ", the time of the row before it; event time must not decrease within a partition";
    }
    return std::format(", the latest time of the earlier batches of the partition less the lateness {}; "
        "late = fail fails the query on a late row", Lateness_.Bound);
}

std::string TPartitionWatermark::KeysRule(const TTooManyKeys& keys, std::string_view watermark) const
{
    return std::format("{} dedup keys exceed stream:max_dedup_keys ({}) at W_p={}, dedup_ttl {}; event time "
        "stalls or the keys within dedup_ttl are too many", keys.Keys, MaxDedupKeys_, watermark, DedupTtl_);
}

} // namespace NQdb
