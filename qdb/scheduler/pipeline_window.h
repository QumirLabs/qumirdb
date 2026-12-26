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

// The rows of a pipeline window whose rows take `bytesPerRow` in the steps'
// buffers and the input slices, or of a hash shuffle's portion whose input rows
// take them: half the L2 of a core, the other half left to the sink's table or
// the shuffle's outputs, as a power of two in [1024, 8192]. Windows above 8K rows
// were measured no faster on the A76, below 1K the per-window calls show.
int64_t PipelineWindowRows(double bytesPerRow);

} // namespace NQdb::NScheduler
