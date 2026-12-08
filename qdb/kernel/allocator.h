#pragma once

#include <cstdint>
#include <optional>
#include <string_view>

namespace NQdb {

// Where the kernel heap and Arrow buffers take memory. One choice per process,
// since Arrow's pool is chosen once.
enum class EMemoryAllocator : uint8_t {
    System = 0,
    // Large blocks from the process extent arena (Linux); System elsewhere.
    Extent = 1,
    // Arrow's default pool.
    Arrow = 2,
};

// The names the config accepts.
inline constexpr std::string_view MemoryAllocatorNames = "system, extent, arrow";

inline std::optional<EMemoryAllocator> ParseMemoryAllocator(std::string_view name) {
    if (name == "system") {
        return EMemoryAllocator::System;
    }
    if (name == "extent") {
        return EMemoryAllocator::Extent;
    }
    if (name == "arrow") {
        return EMemoryAllocator::Arrow;
    }
    return std::nullopt;
}

} // namespace NQdb
