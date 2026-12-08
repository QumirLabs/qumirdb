#pragma once

#include <array>
#include <cstddef>

namespace arrow {
class MemoryPool;
} // namespace arrow

namespace NQdb {

// Worker-local storage for free extents. Live allocations belong to the task heap.
class TKernelExtentCache {
public:
    static constexpr size_t MinBytes = size_t{64} << 10;

    TKernelExtentCache() = default;
    ~TKernelExtentCache();
    TKernelExtentCache(const TKernelExtentCache&) = delete;
    TKernelExtentCache& operator=(const TKernelExtentCache&) = delete;

    // Null below MinBytes and when the process arena cannot serve the request
    // (always off Linux); the caller then keeps to its own allocator.
    static void* Allocate(size_t bytes, TKernelExtentCache* cache) noexcept;
    // Takes what Allocate returned, with the same size.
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

// Arrow buffers of at least MinBytes from the process arena, smaller ones from
// Arrow's system pool; the system pool itself off Linux.
arrow::MemoryPool* ExtentMemoryPool();

} // namespace NQdb
