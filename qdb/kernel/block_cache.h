#pragma once

#include <array>
#include <bit>
#include <cstddef>

namespace NQdb {

// Size-classed free lists of the large kernel blocks one worker frees. A freed
// block waits for the worker's next allocation of its class instead of going
// back to glibc, which unmaps it under mmap_lock held for writing and stalls
// the page faults of every other worker (#839). Only its worker uses it.
class TBlockCache {
public:
    // Smaller blocks stay with malloc, whose thread caches serve them without a lock.
    static constexpr size_t MinBytes = size_t{64} << 10;
    static constexpr size_t MaxBytes = size_t{1} << 40;

    // Keeps at most `limit` bytes of freed blocks.
    explicit TBlockCache(size_t limit) noexcept;
    // A run's caches end with the run, so its blocks go back to the OS between queries.
    ~TBlockCache();
    TBlockCache(const TBlockCache&) = delete;
    TBlockCache& operator=(const TBlockCache&) = delete;

    // The limit of each worker of a run: together they keep at most half of
    // physical memory.
    static size_t WorkerLimit(size_t workers) noexcept;

    static bool Takes(size_t bytes) noexcept {
        return bytes >= MinBytes && bytes <= MaxBytes;
    }
    // The size of the block a cache allocates for `bytes`: its size class, so
    // that any cache can take the block back.
    static size_t Capacity(size_t bytes) noexcept;

    // `bytes` satisfies Takes. Release gets the `bytes` the block was allocated with.
    void* Allocate(size_t bytes) noexcept;
    void Release(void* memory, size_t bytes) noexcept;

    size_t RetainedBytes() const noexcept {
        return Retained_;
    }

private:
    // Four classes per power of two bound the unused tail of a block to a fifth.
    static constexpr size_t ClassesPerDoubling = 4;
    // MinBytes and MaxBytes are the first and the last class.
    static constexpr size_t ClassCount =
        (std::countr_zero(MaxBytes) - std::countr_zero(MinBytes)) * ClassesPerDoubling + 1;

    struct TFreeBlock {
        TFreeBlock* Next;
    };

    static size_t ClassOf(size_t bytes) noexcept;
    static size_t ClassBytes(size_t index) noexcept;
    TFreeBlock* Pop(size_t index) noexcept;
    // Frees the largest retained block; returns its bytes, zero when none is left.
    size_t ReturnOne() noexcept;

    const size_t Limit_;
    std::array<TFreeBlock*, ClassCount> Heads_ = {};
    size_t Retained_ = 0;
};

} // namespace NQdb
