#include "lateness.h"

#include <qdb/utils/config.h>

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

TPartitionWatermark::TPartitionWatermark(TLateness lateness, bool isSigned)
    : Lateness_(lateness)
    , Signed_(isSigned)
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

uint64_t TPartitionWatermark::Dropped() const
{
    return Dropped_.load(std::memory_order_relaxed);
}

std::string TPartitionWatermark::Rule() const
{
    if (Lateness_.Bound == 0) {
        return ", the time of the row before it; event time must not decrease within a partition";
    }
    return std::format(", the latest time of the earlier batches of the partition less the lateness {}; "
        "late = fail fails the query on a late row", Lateness_.Bound);
}

} // namespace NQdb
