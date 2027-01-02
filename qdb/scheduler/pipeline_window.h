#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>

namespace NQdb::NScheduler {

// The rows of a pipeline window where the L2 size is unknown, as in the browser.
inline constexpr int64_t FallbackPipelineWindowRows = 2048;

// The L2 cache of one core where its size is unknown.
inline constexpr size_t FallbackL2CacheBytes = 512 << 10;

// The L2 cache of one core: its own, or its share of one that cores share;
// nullopt when the OS does not tell.
std::optional<size_t> L2CacheBytesPerCore();

// The cache that a table of one of `workers` busy threads can fill: the L2 of its core or, if
// larger, half its share of the L3; batches and other tables have the other half, as of a window.
size_t CacheBytesPerWorker(size_t workers);

// The rows of `bytesPerRow` that fit in half the L2 of a core; what they are written
// to has the other half. A power of two in [1024, 8192]: with fewer rows the fixed
// cost of a window shows, with more there is little of it left to save.
int64_t PipelineWindowRows(double bytesPerRow);

// The bytes of a string in a row whose lengths are not known: an 8-byte offset and 16 of data.
inline constexpr double UnknownStringBytes = 24;

} // namespace NQdb::NScheduler
