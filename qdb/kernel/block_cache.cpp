#include <qdb/kernel/block_cache.h>

#include <algorithm>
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

constexpr size_t MinShift = std::countr_zero(TBlockCache::MinBytes);

// Zero when unknown, which keeps no blocks.
size_t PhysicalMemory() noexcept {
    const long pages = sysconf(_SC_PHYS_PAGES);
    const long pageSize = sysconf(_SC_PAGESIZE);
    return pages > 0 && pageSize > 0
        ? static_cast<size_t>(pages) * static_cast<size_t>(pageSize)
        : 0;
}

} // namespace

static_assert(std::has_single_bit(TBlockCache::MinBytes));
static_assert(std::has_single_bit(TBlockCache::MaxBytes));

TBlockCache::TBlockCache(size_t limit) noexcept
    : Limit_(limit)
{}

TBlockCache::~TBlockCache() {
    while (ReturnOne() != 0) {
    }
}

size_t TBlockCache::WorkerLimit(size_t workers) noexcept {
    return PhysicalMemory() / 2 / std::max<size_t>(workers, 1);
}

size_t TBlockCache::ClassOf(size_t bytes) noexcept {
    // 2^k < bytes <= 2^(k+1); the class is the first quarter step of 2^k that fits.
    const size_t k = std::bit_width(bytes - 1) - 1;
    const size_t step = size_t{1} << (k - 2);
    const size_t quarter = (bytes - (size_t{1} << k) + step - 1) / step;
    return (k + 1 - MinShift) * ClassesPerDoubling + quarter - ClassesPerDoubling;
}

size_t TBlockCache::ClassBytes(size_t index) noexcept {
    const size_t k = MinShift + index / ClassesPerDoubling;
    return (ClassesPerDoubling + index % ClassesPerDoubling) << (k - 2);
}

size_t TBlockCache::Capacity(size_t bytes) noexcept {
    return ClassBytes(ClassOf(bytes));
}

TBlockCache::TFreeBlock* TBlockCache::Pop(size_t index) noexcept {
    auto* block = Heads_[index];
    if (block) {
        Heads_[index] = block->Next;
        Retained_ -= ClassBytes(index);
        ASAN_UNPOISON_MEMORY_REGION(block, ClassBytes(index));
    }
    return block;
}

size_t TBlockCache::ReturnOne() noexcept {
    if (Retained_ == 0) {
        return 0;
    }
    for (size_t index = ClassCount; index-- > 0;) {
        if (auto* block = Pop(index)) {
            std::free(block);
            return ClassBytes(index);
        }
    }
    return 0;
}

void* TBlockCache::Allocate(size_t bytes) noexcept {
    const size_t index = ClassOf(bytes);
    if (auto* block = Pop(index)) {
        return block;
    }
    // A miss first gives back blocks of other classes: what the worker keeps
    // turns into what it needs instead of adding to the footprint.
    const size_t classBytes = ClassBytes(index);
    for (size_t freed = 0; freed < classBytes;) {
        const size_t returned = ReturnOne();
        if (returned == 0) {
            break;
        }
        freed += returned;
    }
    return std::malloc(classBytes);
}

void TBlockCache::Release(void* memory, size_t bytes) noexcept {
    const size_t index = ClassOf(bytes);
    const size_t classBytes = ClassBytes(index);
    if (Retained_ + classBytes > Limit_) {
        std::free(memory);
        return;
    }
    auto* block = static_cast<TFreeBlock*>(memory);
    // The link stays addressable; the rest is a use after free until reused.
    ASAN_POISON_MEMORY_REGION(block + 1, classBytes - sizeof(TFreeBlock));
    block->Next = Heads_[index];
    Heads_[index] = block;
    Retained_ += classBytes;
}

} // namespace NQdb
