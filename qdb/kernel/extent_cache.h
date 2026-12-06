#pragma once

#include <array>
#include <cstddef>

namespace NQdb {

// Worker-local storage for free extents. Live allocations belong to the task heap.
class TKernelExtentCache {
public:
    static constexpr size_t MinBytes = size_t{64} << 10;

    TKernelExtentCache() = default;
    ~TKernelExtentCache();
    TKernelExtentCache(const TKernelExtentCache&) = delete;
    TKernelExtentCache& operator=(const TKernelExtentCache&) = delete;

    // Both calls take the original size, including the heap header.
    static void* Allocate(size_t bytes, TKernelExtentCache* cache) noexcept;
    static void Release(void* memory, size_t bytes, TKernelExtentCache* cache) noexcept;

private:
    static constexpr size_t SlotCount = 16;
    static constexpr size_t MaxBytes = size_t{16} << 20;

    struct TExtent {
        void* Memory;
        size_t Bytes;
    };

    void* Take(size_t bytes) noexcept;
    bool Keep(void* memory, size_t bytes) noexcept;

    std::array<TExtent, SlotCount> Extents_;
    size_t Count_ = 0;
    size_t Bytes_ = 0;
};

} // namespace NQdb
