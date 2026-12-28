#include <qdb/kernel/execution_context.h>

#include <qdb/kernel/extent_cache.h>

#include <arrow/memory_pool.h>

#include <sanitizer/asan_interface.h>
#include <unistd.h>

#include <cassert>
#include <cstdlib>
#include <limits>
#include <new>
#include <stdexcept>
#include <utility>

namespace NQdb {
namespace {

thread_local TExecutionContext* CurrentContext = nullptr;

TKernelHeap* CurrentHeap() noexcept {
    return CurrentContext
        ? CurrentContext->Heap
        : nullptr;
}

TKernelExtentCache* CurrentExtentCache() noexcept {
    return CurrentContext
        ? CurrentContext->ExtentCache
        : nullptr;
}

// Room to move the payload of a big block to the start of a page, where a scanned column starts
// too. Right behind the header, wide vector stores cross a cache line, and a store a few lines
// ahead of the loads of a loop in the low address bits can hold them up (4 KiB aliasing).
size_t PageSlack(size_t size) noexcept {
    constexpr size_t bigBlock = size_t{64} << 10;
    static const auto page = static_cast<size_t>(sysconf(_SC_PAGESIZE));
    return size < bigBlock ? 0 : page;
}

} // namespace

struct alignas(std::max_align_t) TKernelHeap::TBlock {
    TKernelHeap* Owner = nullptr;
    TBlock* Previous = nullptr;
    TBlock* Next = nullptr;
    TBlock* ReturnedNext = nullptr;
    size_t Size = 0;
    // Frees go back to the source from any thread, with or without a context.
    EMemoryAllocator Source = EMemoryAllocator::System;
    // Bytes between the source's memory and this header.
    uint32_t Offset = 0;
};

static_assert(std::atomic<void*>::is_always_lock_free);

TKernelHeap::~TKernelHeap() {
    Reset();
}

TKernelHeap::TBlock* TKernelHeap::NewBlock(size_t size) noexcept {
    // The source keeps the header at 48 bytes with the 16-byte alignment on every platform.
    static_assert(sizeof(TBlock) == 48);
    const size_t slack = PageSlack(size);
    if (size > std::numeric_limits<size_t>::max() - sizeof(TBlock) - slack) {
        return nullptr;
    }
    const size_t bytes = slack + sizeof(TBlock) + size;
    auto source = CurrentContext
        ? CurrentContext->Allocator
        : EMemoryAllocator::System;
    void* memory = nullptr;
    switch (source) {
    case EMemoryAllocator::System:
        memory = std::malloc(bytes);
        break;
    case EMemoryAllocator::Extent:
        // Small blocks and those the arena cannot serve stay on malloc.
        memory = TKernelExtentCache::Allocate(bytes, CurrentContext->ExtentCache);
        if (!memory) {
            source = EMemoryAllocator::System;
            memory = std::malloc(bytes);
        }
        break;
    case EMemoryAllocator::Arrow: {
        uint8_t* buffer = nullptr;
        if (arrow::default_memory_pool()->Allocate(static_cast<int64_t>(bytes), alignof(TBlock), &buffer).ok()) {
            memory = buffer;
        }
        break;
    }
    }
    if (!memory) {
        return nullptr;
    }
    auto* header = static_cast<char*>(memory);
    const size_t offset = slack
        ? -reinterpret_cast<uintptr_t>(header + sizeof(TBlock)) % slack
        : 0;
    // ASan reports a write behind the payload, not only behind the slack.
    ASAN_POISON_MEMORY_REGION(header + offset + sizeof(TBlock) + size, slack - offset);
    return new (header + offset) TBlock{
        .Size = size, .Source = source, .Offset = static_cast<uint32_t>(offset)};
}

void TKernelHeap::DeleteBlock(TBlock* block) noexcept {
    const size_t bytes = PageSlack(block->Size) + sizeof(TBlock) + block->Size;
    auto* memory = reinterpret_cast<uint8_t*>(block) - block->Offset;
    ASAN_UNPOISON_MEMORY_REGION(memory, bytes);
    switch (block->Source) {
    case EMemoryAllocator::System:
        std::free(memory);
        break;
    case EMemoryAllocator::Extent:
        TKernelExtentCache::Release(memory, bytes, CurrentExtentCache());
        break;
    case EMemoryAllocator::Arrow:
        arrow::default_memory_pool()->Free(memory, static_cast<int64_t>(bytes), alignof(TBlock));
        break;
    }
}

void* TKernelHeap::AllocateUnowned(size_t size) noexcept {
    auto* block = NewBlock(size);
    return block
        ? block + 1
        : nullptr;
}

void* TKernelHeap::Allocate(size_t size) noexcept {
    assert(CurrentHeap() == this);
    Collect();
    auto* block = NewBlock(size);
    if (!block) {
        return nullptr;
    }
    block->Owner = this;
    block->Next = Head_;
    if (Head_) {
        Head_->Previous = block;
    }
    Head_ = block;
    Bytes_ += size;
    return block + 1;
}

void TKernelHeap::Unlink(TBlock* block) noexcept {
    if (block->Previous) {
        block->Previous->Next = block->Next;
    } else {
        Head_ = block->Next;
    }
    if (block->Next) {
        block->Next->Previous = block->Previous;
    }
    Bytes_ -= block->Size;
}

void TKernelHeap::Free(void* ptr) noexcept {
    if (!ptr) {
        return;
    }
    auto* block = static_cast<TBlock*>(ptr) - 1;
    auto* owner = block->Owner;
    if (!owner) {
        DeleteBlock(block);
    } else if (owner == CurrentHeap()) {
        owner->Unlink(block);
        DeleteBlock(block);
    } else {
        auto* head = owner->Returned_.load(std::memory_order_relaxed);
        do {
            block->ReturnedNext = head;
        } while (!owner->Returned_.compare_exchange_weak(
            head, block, std::memory_order_release, std::memory_order_relaxed));
    }
}

void TKernelHeap::Detach(void* ptr) noexcept {
    if (!ptr) {
        return;
    }
    auto* block = static_cast<TBlock*>(ptr) - 1;
    if (block->Owner) {
        // Ownership must move before publishing a batch to another task.
        assert(block->Owner == CurrentHeap());
        block->Owner->Unlink(block);
        block->Owner = nullptr;
    }
}

void TKernelHeap::Collect() noexcept {
    if (!Returned_.load(std::memory_order_relaxed)) {
        return;
    }
    auto* block = Returned_.exchange(nullptr, std::memory_order_acquire);
    while (block) {
        auto* next = block->ReturnedNext;
        Unlink(block);
        DeleteBlock(block);
        block = next;
    }
}

void TKernelHeap::Reset() noexcept {
    Collect();
    while (Head_) {
        auto* block = Head_;
        Head_ = block->Next;
        DeleteBlock(block);
    }
    Bytes_ = 0;
}

TExecutionState::TExecutionState(size_t taskCount)
    : TaskCount_(taskCount)
    , Heaps_(std::make_unique<TKernelHeap[]>(taskCount))
{}

TKernelHeap& TExecutionState::Heap(size_t task) {
    if (task >= TaskCount_) {
        throw std::out_of_range("execution task slot is out of range");
    }
    return Heaps_[task];
}

TExecutionContext* TryExecutionContext() noexcept {
    return CurrentContext;
}

TExecutionContext& ExecutionContext() {
    if (!CurrentContext) {
        throw std::logic_error("kernel execution requires an execution guard");
    }
    return *CurrentContext;
}

bool DeferRowError() noexcept {
    if (!CurrentContext || !CurrentContext->DeferRowErrors) {
        return false;
    }
    CurrentContext->RowErrorDeferred = true;
    return true;
}

int64_t BeginRowErrorDeferral() noexcept {
    if (!CurrentContext) {
        return 0;
    }
    const int64_t saved = (CurrentContext->DeferRowErrors ? 1 : 0)
        | (CurrentContext->RowErrorDeferred ? 2 : 0);
    CurrentContext->DeferRowErrors = true;
    CurrentContext->RowErrorDeferred = false;
    return saved;
}

bool EndRowErrorDeferral(int64_t saved) noexcept {
    if (!CurrentContext) {
        return false;
    }
    const bool deferred = CurrentContext->RowErrorDeferred;
    CurrentContext->DeferRowErrors = (saved & 1) != 0;
    CurrentContext->RowErrorDeferred = (saved & 2) != 0;
    return deferred;
}

TTaskExecutionGuard::TTaskExecutionGuard(
    TExecutionContext& context, size_t task, TOperatorInstrumentation* instrumentation)
    : Context_(context)
    , Previous_(CurrentContext)
    , PreviousHeap_(context.Heap)
    , PreviousInstrumentation_(context.Instrumentation)
{
    if (!context.State) {
        throw std::logic_error("task execution requires a task table");
    }
    auto& heap = context.State->Heap(task);
    // A kernel that threw between Begin and End left its deferral on.
    Context_.DeferRowErrors = false;
    Context_.RowErrorDeferred = false;
    Context_.Heap = &heap;
    Context_.Instrumentation = instrumentation;
    CurrentContext = &Context_;
    heap.Collect();
}

TTaskExecutionGuard::~TTaskExecutionGuard() {
    Context_.Heap->Collect();
    Context_.Heap = PreviousHeap_;
    Context_.Instrumentation = PreviousInstrumentation_;
    CurrentContext = Previous_;
}

TKernelTaskScope::TKernelTaskScope(
    TKeptInputs& inputs, std::atomic<uint64_t>& lateWindowRows, TClosedWindows* closedWindows) noexcept
    : Previous_(CurrentContext)
{
    if (!CurrentContext) {
        CurrentContext = &Context_;
    }
    PreviousInputs_ = CurrentContext->KeptInputs;
    PreviousLateWindowRows_ = CurrentContext->LateWindowRows;
    PreviousClosedWindows_ = CurrentContext->ClosedWindows;
    CurrentContext->KeptInputs = &inputs;
    CurrentContext->LateWindowRows = &lateWindowRows;
    CurrentContext->ClosedWindows = closedWindows;
}

TKernelTaskScope::~TKernelTaskScope() {
    CurrentContext->KeptInputs = PreviousInputs_;
    CurrentContext->LateWindowRows = PreviousLateWindowRows_;
    CurrentContext->ClosedWindows = PreviousClosedWindows_;
    CurrentContext = Previous_;
}

void TClosedWindows::Add(uint64_t start) {
    const auto now = std::chrono::steady_clock::now();
    std::lock_guard lock(Mutex_);
    Windows_.push_back({.Start = start, .Time = now});
}

std::vector<TClosedWindows::TWindow> TClosedWindows::Take() {
    std::lock_guard lock(Mutex_);
    return std::exchange(Windows_, {});
}

TKernelHeapScope::TKernelHeapScope(TKernelHeap& heap) noexcept
    : Previous_(CurrentContext)
{
    if (!CurrentContext || (!CurrentContext->State && CurrentContext->Heap != &heap)) {
        Context_.Heap = &heap;
        CurrentContext = &Context_;
        heap.Collect();
    }
}

TKernelHeapScope::~TKernelHeapScope() {
    if (CurrentContext == &Context_) {
        Context_.Heap->Collect();
        CurrentContext = Previous_;
    }
}

} // namespace NQdb
