#pragma once

#include <array>
#include <atomic>
#include <bit>
#include <cstddef>
#include <mutex>

namespace NQdb {

// Size-classed free lists of large blocks. A freed block waits for reuse instead
// of going back to the OS: glibc unmaps it under mmap_lock held for writing,
// which stalls the page faults of every other worker (#839).
class TBlockPool {
public:
    // Smaller blocks stay with malloc, whose thread caches serve them without a lock.
    static constexpr size_t MinBytes = size_t{64} << 10;
    static constexpr size_t MaxBytes = size_t{1} << 40;

    // Keeps freed blocks while the blocks it hands out and keeps fit in `budget` bytes.
    explicit TBlockPool(size_t budget) noexcept;
    ~TBlockPool();
    TBlockPool(const TBlockPool&) = delete;
    TBlockPool& operator=(const TBlockPool&) = delete;

    // The pool of the kernel heaps, with half of physical memory as its budget.
    // It is never destroyed: a rowset may release its blocks on any thread, even
    // after its query.
    static TBlockPool& Process() noexcept;

    static bool Takes(size_t bytes) noexcept {
        return bytes >= MinBytes && bytes <= MaxBytes;
    }

    // `bytes` satisfies Takes. Release gets the `bytes` the block was allocated with.
    void* Allocate(size_t bytes) noexcept;
    void Release(void* memory, size_t bytes) noexcept;

    // A run that allocates from the pool. When the last run ends no task uses
    // the pool, so the retained blocks go back to the OS between queries.
    void BeginRun() noexcept;
    void EndRun() noexcept;
    void Trim() noexcept;

    // Bytes of the blocks handed out, and of the blocks kept for reuse.
    size_t LiveBytes() const noexcept {
        return Live_.load(std::memory_order_relaxed);
    }
    size_t RetainedBytes() const noexcept {
        return Retained_.load(std::memory_order_relaxed);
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

    // A list is locked for one push or pop per large block, which a worker then
    // fills: q78 SF100 contends on 2% of 228K locks.
    struct alignas(64) TClass {
        std::mutex Mutex;
        TFreeBlock* Head = nullptr;
    };

    static size_t ClassOf(size_t bytes) noexcept;
    static size_t ClassBytes(size_t index) noexcept;
    TFreeBlock* Pop(size_t index) noexcept;
    bool Fits(size_t bytes) const noexcept;
    // Frees a retained block, the largest first; false when none is left.
    bool ReturnOne() noexcept;

    const size_t Budget_;
    std::array<TClass, ClassCount> Classes_;
    std::atomic<size_t> Live_ = 0;
    std::atomic<size_t> Retained_ = 0;
    std::atomic<size_t> Runs_ = 0;
};

} // namespace NQdb
