#include <qdb/kernel/block_pool.h>

#include <bit>
#include <cstdlib>

#include <unistd.h>

#if __has_include(<sanitizer/asan_interface.h>)
#include <sanitizer/asan_interface.h>
#endif
#ifndef ASAN_POISON_MEMORY_REGION
#define ASAN_POISON_MEMORY_REGION(addr, size) ((void)(addr), (void)(size))
#define ASAN_UNPOISON_MEMORY_REGION(addr, size) ((void)(addr), (void)(size))
#endif

namespace NQdb {
namespace {

constexpr size_t MinShift = std::countr_zero(TBlockPool::MinBytes);

// Zero when unknown, which keeps no blocks.
size_t PhysicalMemory() noexcept {
    const long pages = sysconf(_SC_PHYS_PAGES);
    const long pageSize = sysconf(_SC_PAGESIZE);
    return pages > 0 && pageSize > 0
        ? static_cast<size_t>(pages) * static_cast<size_t>(pageSize)
        : 0;
}

} // namespace

static_assert(std::has_single_bit(TBlockPool::MinBytes));
static_assert(std::has_single_bit(TBlockPool::MaxBytes));

TBlockPool::TBlockPool(size_t budget) noexcept
    : Budget_(budget)
{}

TBlockPool::~TBlockPool() {
    Trim();
}

TBlockPool& TBlockPool::Process() noexcept {
    static auto* pool = new TBlockPool(PhysicalMemory() / 2);
    return *pool;
}

size_t TBlockPool::ClassOf(size_t bytes) noexcept {
    // 2^k < bytes <= 2^(k+1); the class is the first quarter step of 2^k that fits.
    const size_t k = std::bit_width(bytes - 1) - 1;
    const size_t step = size_t{1} << (k - 2);
    const size_t quarter = (bytes - (size_t{1} << k) + step - 1) / step;
    return (k + 1 - MinShift) * ClassesPerDoubling + quarter - ClassesPerDoubling;
}

size_t TBlockPool::ClassBytes(size_t index) noexcept {
    const size_t k = MinShift + index / ClassesPerDoubling;
    return (ClassesPerDoubling + index % ClassesPerDoubling) << (k - 2);
}

TBlockPool::TFreeBlock* TBlockPool::Pop(size_t index) noexcept {
    auto& freeList = Classes_[index];
    TFreeBlock* block = nullptr;
    {
        std::lock_guard lock(freeList.Mutex);
        block = freeList.Head;
        if (block) {
            freeList.Head = block->Next;
        }
    }
    if (block) {
        Retained_.fetch_sub(ClassBytes(index), std::memory_order_relaxed);
        ASAN_UNPOISON_MEMORY_REGION(block, ClassBytes(index));
    }
    return block;
}

bool TBlockPool::Fits(size_t bytes) const noexcept {
    return LiveBytes() + RetainedBytes() + bytes <= Budget_;
}

void* TBlockPool::Allocate(size_t bytes) noexcept {
    const size_t index = ClassOf(bytes);
    const size_t classBytes = ClassBytes(index);
    void* block = Pop(index);
    if (!block) {
        // A query that needs the memory itself gets the retained blocks back.
        while (!Fits(classBytes) && ReturnOne()) {
        }
        block = std::malloc(classBytes);
        if (!block) {
            return nullptr;
        }
    }
    Live_.fetch_add(classBytes, std::memory_order_relaxed);
    return block;
}

void TBlockPool::Release(void* memory, size_t bytes) noexcept {
    const size_t index = ClassOf(bytes);
    const size_t classBytes = ClassBytes(index);
    Live_.fetch_sub(classBytes, std::memory_order_relaxed);
    if (!Fits(classBytes)) {
        std::free(memory);
        return;
    }
    Retained_.fetch_add(classBytes, std::memory_order_relaxed);
    auto* block = static_cast<TFreeBlock*>(memory);
    // The link stays addressable; the rest is a use after free until reused.
    ASAN_POISON_MEMORY_REGION(block + 1, classBytes - sizeof(TFreeBlock));
    auto& freeList = Classes_[index];
    std::lock_guard lock(freeList.Mutex);
    block->Next = freeList.Head;
    freeList.Head = block;
}

void TBlockPool::BeginRun() noexcept {
    Runs_.fetch_add(1, std::memory_order_relaxed);
}

void TBlockPool::EndRun() noexcept {
    if (Runs_.fetch_sub(1, std::memory_order_acq_rel) == 1) {
        Trim();
    }
}

bool TBlockPool::ReturnOne() noexcept {
    if (RetainedBytes() == 0) {
        return false;
    }
    for (size_t index = ClassCount; index-- > 0;) {
        if (auto* block = Pop(index)) {
            std::free(block);
            return true;
        }
    }
    return false;
}

void TBlockPool::Trim() noexcept {
    for (size_t index = 0; index < ClassCount; ++index) {
        while (auto* block = Pop(index)) {
            std::free(block);
        }
    }
}

} // namespace NQdb
