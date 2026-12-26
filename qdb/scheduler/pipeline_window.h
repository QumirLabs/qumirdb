#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>

namespace NQdb::NScheduler {

// The rows of a pipeline window where the L2 size is unknown, as in the browser.
inline constexpr int64_t FallbackPipelineWindowRows = 2048;

// The L2 cache of one core: its own, or its share of one that cores share;
// nullopt when the OS does not tell.
std::optional<size_t> L2CacheBytesPerCore();

// A power of two in [1024, 8192]: the rows that fit in half the L2 of a core at
// `bytesPerRow`; what they are written to has the other half. More than 8K rows
// were no faster on the A76, below 1K the calls per window show.
int64_t PipelineWindowRows(double bytesPerRow);

} // namespace NQdb::NScheduler
