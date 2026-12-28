#pragma once

#include <qdb/kernel/allocator.h>

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <vector>

namespace NQumir {
namespace NIR {
struct TFunction;
} // namespace NIR
} // namespace NQumir

namespace NQdb {

class TKernelExtentCache;
class TKeptInputs;
struct TOperatorInstrumentation;
struct TVmProgram;
class TVmExecutionState;

// One serialized task owns the allocation list; other tasks return blocks
// through Returned_. The heap must outlive those returns.
class alignas(64) TKernelHeap {
public:
    TKernelHeap() = default;
    ~TKernelHeap();
    TKernelHeap(const TKernelHeap&) = delete;
    TKernelHeap& operator=(const TKernelHeap&) = delete;

    void* Allocate(size_t size) noexcept;
    void Collect() noexcept;
    void Reset() noexcept;
    // Payload bytes, excluding headers. Read by the pinned owner, or after
    // all users have stopped.
    size_t Bytes() const noexcept {
        return Bytes_;
    }
    static void* AllocateUnowned(size_t size) noexcept;
    static void Free(void* ptr) noexcept;
    static void Detach(void* ptr) noexcept;

private:
    struct TBlock;
    static TBlock* NewBlock(size_t size) noexcept;
    static void DeleteBlock(TBlock* block) noexcept;
    void Unlink(TBlock* block) noexcept;

    TBlock* Head_ = nullptr;
    std::atomic<TBlock*> Returned_ = nullptr;
    size_t Bytes_ = 0;
};

// The windows a windowed aggregate closed on watermarks (qdb_kernel_window_closed), each with the
// steady-clock time of its close: its kernel task adds them, a reader on another thread takes them
// (wiki Stream-correctness-plan, stage 6).
class TClosedWindows {
public:
    struct TWindow {
        uint64_t Start = 0;
        std::chrono::steady_clock::time_point Time;
    };

    void Add(uint64_t start);
    std::vector<TWindow> Take();

private:
    std::mutex Mutex_;
    std::vector<TWindow> Windows_;
};

// Sized once before scheduling. A task keeps its slot when it changes workers.
class TExecutionState {
public:
    explicit TExecutionState(size_t taskCount);
    TKernelHeap& Heap(size_t task);

private:
    size_t TaskCount_;
    std::unique_ptr<TKernelHeap[]> Heaps_;
};

// Mutable worker state. TLS only borrows this object during a task invocation.
struct TExecutionContext {
    TExecutionState* State = nullptr;
    TKernelHeap* Heap = nullptr;
    // Where new kernel blocks come from; each block records its own source for the free.
    EMemoryAllocator Allocator = EMemoryAllocator::System;
    // The worker's free extents with Extent; null returns them straight to the arena.
    TKernelExtentCache* ExtentCache = nullptr;
    // Lazy interpreter state belongs to the worker, independently of the
    // task's heap. Migrating tasks reuse prepared code on their next worker.
    std::shared_ptr<TVmExecutionState> Vm;
    // Set by BeginRowErrorDeferral for the kernel calls until EndRowErrorDeferral.
    bool DeferRowErrors = false;
    bool RowErrorDeferred = false;
    // The running task's counters when the query is instrumented, set by
    // TTaskExecutionGuard: the kernel's qdb_observe_* calls report to them.
    TOperatorInstrumentation* Instrumentation = nullptr;
    // Set by TKernelTaskScope for a driver's kernel calls: qdb_kernel_keep
    // registers there, qdb_kernel_late_window_rows counts there, and
    // qdb_kernel_window_closed adds there unless it is null.
    TKeptInputs* KeptInputs = nullptr;
    std::atomic<uint64_t>* LateWindowRows = nullptr;
    TClosedWindows* ClosedWindows = nullptr;

    int64_t Invoke(
        const std::shared_ptr<TVmProgram>& program,
        NQumir::NIR::TFunction& function,
        std::vector<int64_t> args);
};

TExecutionContext* TryExecutionContext() noexcept;
TExecutionContext& ExecutionContext();

// Called by a runtime function that fails on a row. True when the running kernel
// call defers row errors: the failure is recorded and the function returns any value.
bool DeferRowError() noexcept;

// Defers the row errors of the kernel calls until the matching End, for an operator that
// evaluates rows it may not output. The state it returns holds the flags to restore.
// Without an execution context errors stay eager.
int64_t BeginRowErrorDeferral() noexcept;
// Restores the flags of Begin; true when a row failed in between.
bool EndRowErrorDeferral(int64_t saved) noexcept;

class TTaskExecutionGuard {
public:
    TTaskExecutionGuard(
        TExecutionContext& context, size_t task, TOperatorInstrumentation* instrumentation = nullptr);
    ~TTaskExecutionGuard();
    TTaskExecutionGuard(const TTaskExecutionGuard&) = delete;
    TTaskExecutionGuard& operator=(const TTaskExecutionGuard&) = delete;

private:
    TExecutionContext& Context_;
    TExecutionContext* Previous_;
    TKernelHeap* PreviousHeap_;
    TOperatorInstrumentation* PreviousInstrumentation_;
};

// Pins a driver's kept inputs, its count of late window rows and its closed windows (null when
// it records none) for the kernel calls in its scope, on a context of its own outside a scheduler.
class TKernelTaskScope {
public:
    TKernelTaskScope(
        TKeptInputs& inputs, std::atomic<uint64_t>& lateWindowRows, TClosedWindows* closedWindows) noexcept;
    ~TKernelTaskScope();
    TKernelTaskScope(const TKernelTaskScope&) = delete;
    TKernelTaskScope& operator=(const TKernelTaskScope&) = delete;

private:
    TExecutionContext Context_;
    TExecutionContext* Previous_;
    TKeptInputs* PreviousInputs_;
    std::atomic<uint64_t>* PreviousLateWindowRows_;
    TClosedWindows* PreviousClosedWindows_;
};

// Standalone processor calls have no scheduler. They use their own heap,
// while scheduled calls retain the task's allocation domain.
class TKernelHeapScope {
public:
    explicit TKernelHeapScope(TKernelHeap& heap) noexcept;
    ~TKernelHeapScope();
    TKernelHeapScope(const TKernelHeapScope&) = delete;
    TKernelHeapScope& operator=(const TKernelHeapScope&) = delete;

private:
    TExecutionContext Context_;
    TExecutionContext* Previous_;
};

} // namespace NQdb
