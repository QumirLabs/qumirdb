#include <qdb/kernel/extent_cache.h>

#include <arrow/memory_pool.h>

#include <algorithm>
#include <atomic>
#include <cassert>
#include <cstdint>
#include <cstring>
#include <iterator>
#include <limits>
#include <map>
#include <mutex>
#include <new>
#include <set>
#include <string>
#include <utility>

// The extent arena runs only on Linux; other platforms keep the system allocator.
#if defined(__linux__)

#include <sanitizer/asan_interface.h>
#include <sys/mman.h>
#include <unistd.h>

namespace NQdb {
namespace {

class TKernelExtentArena {
public:
    TKernelExtentArena() noexcept {
        const long pageSize = sysconf(_SC_PAGESIZE);
        const long physicalPages = sysconf(_SC_PHYS_PAGES);
        if (pageSize <= 0 || physicalPages <= 0) {
            return;
        }
        PageSize_ = static_cast<size_t>(pageSize);
        constexpr size_t reservationFactor = 10;
        constexpr size_t maxBytes = std::numeric_limits<ptrdiff_t>::max();
        const auto pages = static_cast<size_t>(physicalPages);
        if (pages > maxBytes / PageSize_ / reservationFactor) {
            return;
        }
        const size_t bytes = pages * PageSize_ * reservationFactor;
        auto* memory = mmap(nullptr, bytes, PROT_READ | PROT_WRITE,
            MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
        if (memory != MAP_FAILED) {
            Base_ = static_cast<std::byte*>(memory);
            Capacity_ = bytes;
        }
    }

    bool Owns(void* memory) const noexcept {
        return Offset(memory) < Capacity_;
    }

    // A zero result leaves the caller on the system allocator.
    size_t Round(size_t bytes) const noexcept {
        assert(bytes != 0);
        if (bytes > Capacity_) {
            return 0;
        }
        return ((bytes - 1) / PageSize_ + 1) * PageSize_;
    }

    void* Allocate(size_t bytes) noexcept {
        std::lock_guard lock(Mutex_);
        auto best = FreeBySize_.lower_bound({bytes, 0});
        if (best == FreeBySize_.end()) {
            // Keep untouched addresses out of the free index.
            if (bytes > Capacity_ - Frontier_ || NewExtent(Frontier_, bytes) == ByAddress_.end()) {
                return nullptr;
            }
            auto* memory = Base_ + Frontier_;
            Frontier_ += bytes;
            return memory;
        }

        const auto [available, offset] = *best;
        auto extent = ByAddress_.find(offset);
        if (available > bytes) {
            auto remainder = NewExtent(offset + bytes, available - bytes);
            if (remainder == ByAddress_.end()) {
                return nullptr;
            }
            PublishFree(remainder);
            extent->second.Bytes = bytes;
        }
        extent->second.FreeNode = FreeBySize_.extract(best);
        return Base_ + offset;
    }

    void Release(void* memory) noexcept {
        std::lock_guard lock(Mutex_);
        auto extent = ByAddress_.find(Offset(memory));
        assert(extent != ByAddress_.end() && extent->second.FreeNode);

        // The address index partitions the used prefix, so neighboring records abut.
        if (auto next = std::next(extent); next != ByAddress_.end() && !next->second.FreeNode) {
            extent->second.Bytes += next->second.Bytes;
            FreeBySize_.erase({next->second.Bytes, next->first});
            ByAddress_.erase(next);
        }
        if (extent != ByAddress_.begin()) {
            auto prev = std::prev(extent);
            if (!prev->second.FreeNode) {
                FreeBySize_.erase({prev->second.Bytes, prev->first});
                prev->second.Bytes += extent->second.Bytes;
                prev->second.FreeNode = std::move(extent->second.FreeNode);
                ByAddress_.erase(extent);
                extent = prev;
            }
        }
        PublishFree(extent);
    }

private:
    using TFreeBySize = std::set<std::pair<size_t, size_t>>;

    struct TExtent {
        size_t Bytes;
        // Reserve the size-index node when lending an extent out. Returning it
        // must always succeed, including during cancellation or memory pressure.
        TFreeBySize::node_type FreeNode;
    };

    using TByAddress = std::map<size_t, TExtent>;

    size_t Offset(void* memory) const noexcept {
        return reinterpret_cast<uintptr_t>(memory) - reinterpret_cast<uintptr_t>(Base_);
    }

    TByAddress::iterator NewExtent(size_t offset, size_t bytes) noexcept {
        auto extent = ByAddress_.end();
        try {
            extent = ByAddress_.try_emplace(offset, TExtent{.Bytes = bytes}).first;
            extent->second.FreeNode = FreeBySize_.extract(FreeBySize_.emplace(bytes, offset).first);
            return extent;
        } catch (const std::bad_alloc&) {
            if (extent != ByAddress_.end()) {
                ByAddress_.erase(extent);
            }
            return ByAddress_.end();
        }
    }

    void PublishFree(TByAddress::iterator extent) noexcept {
        auto& entry = extent->second;
        entry.FreeNode.value() = {entry.Bytes, extent->first};
        FreeBySize_.insert(std::move(entry.FreeNode));
    }

    std::byte* Base_ = nullptr;
    size_t PageSize_ = 0;
    size_t Capacity_ = 0;
    size_t Frontier_ = 0;
    std::mutex Mutex_;
    TByAddress ByAddress_;
    TFreeBySize FreeBySize_;
};

TKernelExtentArena* ProcessArena() noexcept {
    // Detached buffers can still be released during static destruction.
    static auto* const arena = new (std::nothrow) TKernelExtentArena;
    return arena;
}

bool InArena(void* memory) noexcept {
    auto* arena = ProcessArena();
    return arena && arena->Owns(memory);
}

// Arrow frees buffers on any thread, so they bypass the worker caches.
class TExtentMemoryPool final : public arrow::MemoryPool {
public:
    arrow::Status Allocate(int64_t size, int64_t alignment, uint8_t** out) override {
        // Extents are page-aligned, which covers Arrow's default alignment.
        void* memory = size >= 0 && alignment <= arrow::kDefaultBufferAlignment
            ? TKernelExtentCache::Allocate(static_cast<size_t>(size), nullptr)
            : nullptr;
        if (memory) {
            *out = static_cast<uint8_t*>(memory);
        } else {
            ARROW_RETURN_NOT_OK(System_->Allocate(size, alignment, out));
        }
        DidAllocate(size);
        return arrow::Status::OK();
    }

    arrow::Status Reallocate(int64_t oldSize, int64_t newSize, int64_t alignment, uint8_t** ptr) override {
        // A buffer moves between the system pool and the arena by a copy.
        if (!InArena(*ptr) && newSize < static_cast<int64_t>(TKernelExtentCache::MinBytes)) {
            ARROW_RETURN_NOT_OK(System_->Reallocate(oldSize, newSize, alignment, ptr));
            DidFree(oldSize);
            DidAllocate(newSize);
            return arrow::Status::OK();
        }
        uint8_t* memory = nullptr;
        ARROW_RETURN_NOT_OK(Allocate(newSize, alignment, &memory));
        std::memcpy(memory, *ptr, static_cast<size_t>(std::min(oldSize, newSize)));
        Free(*ptr, oldSize, alignment);
        *ptr = memory;
        return arrow::Status::OK();
    }

    void Free(uint8_t* buffer, int64_t size, int64_t alignment) override {
        if (InArena(buffer)) {
            TKernelExtentCache::Release(buffer, static_cast<size_t>(size), nullptr);
        } else {
            System_->Free(buffer, size, alignment);
        }
        DidFree(size);
    }

    int64_t bytes_allocated() const override {
        return Bytes_.load(std::memory_order_relaxed);
    }

    int64_t max_memory() const override {
        return MaxBytes_.load(std::memory_order_relaxed);
    }

    int64_t total_bytes_allocated() const override {
        return TotalBytes_.load(std::memory_order_relaxed);
    }

    int64_t num_allocations() const override {
        return Allocations_.load(std::memory_order_relaxed);
    }

    std::string backend_name() const override {
        return "extent";
    }

private:
    void DidAllocate(int64_t size) noexcept {
        const int64_t bytes = Bytes_.fetch_add(size, std::memory_order_relaxed) + size;
        TotalBytes_.fetch_add(size, std::memory_order_relaxed);
        Allocations_.fetch_add(1, std::memory_order_relaxed);
        int64_t peak = MaxBytes_.load(std::memory_order_relaxed);
        while (peak < bytes && !MaxBytes_.compare_exchange_weak(peak, bytes, std::memory_order_relaxed)) {
        }
    }

    void DidFree(int64_t size) noexcept {
        Bytes_.fetch_sub(size, std::memory_order_relaxed);
    }

    arrow::MemoryPool* const System_ = arrow::system_memory_pool();
    std::atomic<int64_t> Bytes_ = 0;
    std::atomic<int64_t> MaxBytes_ = 0;
    std::atomic<int64_t> TotalBytes_ = 0;
    std::atomic<int64_t> Allocations_ = 0;
};

} // namespace

TKernelExtentCache::~TKernelExtentCache() {
    if (Count_ != 0) {
        auto& arena = *ProcessArena();
        for (size_t i = 0; i < Count_; ++i) {
            arena.Release(Extents_[i].Memory);
        }
    }
}

void* TKernelExtentCache::Take(size_t bytes) noexcept {
    if (bytes <= MaxBytes) {
        for (size_t i = Count_; i > 0; --i) {
            auto& extent = Extents_[i - 1];
            if (extent.Bytes == bytes) {
                auto* memory = extent.Memory;
                extent = Extents_[--Count_];
                Bytes_ -= bytes;
                return memory;
            }
        }
    }
    return nullptr;
}

bool TKernelExtentCache::Keep(void* memory, size_t bytes) noexcept {
    if (Count_ == SlotCount || bytes > MaxBytes - Bytes_) {
        return false;
    }
    Extents_[Count_++] = {memory, bytes};
    Bytes_ += bytes;
    return true;
}

void* TKernelExtentCache::Allocate(size_t bytes, TKernelExtentCache* cache) noexcept {
    if (bytes < MinBytes) {
        return nullptr;
    }
    if (auto* arena = ProcessArena()) {
        if (const size_t capacity = arena->Round(bytes)) {
            auto* memory = cache ? cache->Take(capacity) : nullptr;
            if (!memory) {
                memory = arena->Allocate(capacity);
            }
            if (memory) {
                ASAN_UNPOISON_MEMORY_REGION(memory, bytes);
                ASAN_POISON_MEMORY_REGION(static_cast<std::byte*>(memory) + bytes, capacity - bytes);
                return memory;
            }
        }
    }
    return nullptr;
}

void TKernelExtentCache::Release(void* memory, size_t bytes, TKernelExtentCache* cache) noexcept {
    auto& arena = *ProcessArena();
    assert(arena.Owns(memory));
    const size_t capacity = arena.Round(bytes);
    ASAN_POISON_MEMORY_REGION(memory, capacity);
    if (!cache || !cache->Keep(memory, capacity)) {
        arena.Release(memory);
    }
}

arrow::MemoryPool* ExtentMemoryPool() {
    // Arrow buffers can still be freed during static destruction.
    static auto* const pool = new TExtentMemoryPool;
    return pool;
}

} // namespace NQdb

#else

namespace NQdb {

TKernelExtentCache::~TKernelExtentCache() = default;

void* TKernelExtentCache::Allocate(size_t, TKernelExtentCache*) noexcept {
    return nullptr;
}

void TKernelExtentCache::Release(void*, size_t, TKernelExtentCache*) noexcept {
    // Allocate lends nothing without the arena.
    assert(false);
}

arrow::MemoryPool* ExtentMemoryPool() {
    return arrow::system_memory_pool();
}

} // namespace NQdb

#endif
