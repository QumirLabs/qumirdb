#include "expected_result.h"
#include "test_worker_pool.h"

#include <qdb/exec/kernel_rowset.h>
#include <qdb/kernel/execution_context.h>
#include <qdb/kernel/extent_cache.h>
#include <qdb/modules/qumirdb_runtime.h>
#include <qdb/scheduler/connections/local.h>
#include <qdb/scheduler/graph.h>
#include <qdb/scheduler/impl/single_threaded_scheduler.h>
#include <qdb/scheduler/impl/threaded_scheduler.h>
#include <qdb/scheduler/pipeline_window.h>
#include <qdb/scheduler/port.h>

#include <arrow/memory_pool.h>
#include <gtest/gtest.h>

#include <unistd.h>

#include <atomic>
#include <cstdint>
#include <cstring>
#include <limits>
#include <memory>
#include <stdexcept>
#include <thread>
#include <vector>

using namespace NQdb;
using namespace NQdb::NScheduler;

TEST(ExecutionContext, NestedPinsRestoreOnException) {
    TExecutionState state(2);
    TExecutionContext context{.State = &state};
    EXPECT_THROW(ExecutionContext(), std::logic_error);
    {
        TTaskExecutionGuard outer(context, 0);
        EXPECT_EQ(&ExecutionContext(), &context);
        EXPECT_EQ(context.Heap, &state.Heap(0));
        try {
            TTaskExecutionGuard inner(context, 1);
            EXPECT_EQ(context.Heap, &state.Heap(1));
            throw std::runtime_error("task failed");
        } catch (const std::runtime_error&) {
        }
        EXPECT_EQ(context.Heap, &state.Heap(0));
    }
    EXPECT_EQ(TryExecutionContext(), nullptr);
    EXPECT_EQ(context.Heap, nullptr);
}

TEST(ExecutionContext, InvalidPinDoesNotChangeCurrentContext) {
    TExecutionState state(1);
    TExecutionContext context{.State = &state};
    TTaskExecutionGuard pin(context, 0);
    EXPECT_THROW(TTaskExecutionGuard(context, 1), std::out_of_range);
    EXPECT_EQ(context.Heap, &state.Heap(0));
}

TEST(ExecutionContext, TaskMigratesAndAcceptsConcurrentReturns) {
    TExecutionState state(2);
    std::vector<void*> allocations;
    std::thread([&] {
        TExecutionContext worker{.State = &state};
        TTaskExecutionGuard pin(worker, 0);
        for (int i = 0; i < 4096; ++i) {
            auto* block = qdb_alloc(32);
            ASSERT_NE(block, nullptr);
            allocations.push_back(block);
        }
    }).join();
    EXPECT_EQ(state.Heap(0).Bytes(), 4096 * 32);
    std::vector<std::thread> releasers;
    for (size_t t = 0; t < 4; ++t) {
        releasers.emplace_back([&, t] {
            for (size_t i = t; i < allocations.size(); i += 4) {
                qdb_free(allocations[i]);
            }
        });
    }
    // The owner migrates to this thread while remote frees are arriving.
    {
        TExecutionContext worker{.State = &state};
        TTaskExecutionGuard pin(worker, 0);
        for (int i = 0; i < 4096; ++i) {
            qdb_free(qdb_alloc(48));
        }
    }
    for (auto& thread : releasers) {
        thread.join();
    }
    {
        TExecutionContext worker{.State = &state};
        TTaskExecutionGuard pin(worker, 0);
        EXPECT_EQ(worker.Heap->Bytes(), 0);
    }
}

TEST(ExecutionContext, ReturnedBlockBelongsToOriginalTask) {
    TExecutionState state(2);
    TExecutionContext worker{.State = &state};
    void* block;
    {
        TTaskExecutionGuard pin(worker, 0);
        block = qdb_alloc(128);
    }
    {
        TTaskExecutionGuard pin(worker, 1);
        qdb_free(block);
        EXPECT_EQ(worker.Heap->Bytes(), 0);
    }
    {
        TTaskExecutionGuard pin(worker, 0);
        EXPECT_EQ(worker.Heap->Bytes(), 0);
    }
}

TEST(ExecutionContext, TransferredAllocationOutlivesQueryAndWorker) {
    void* block;
    {
        TExecutionState state(1);
        std::thread([&] {
            TKernelExtentCache cache;
            TExecutionContext worker{.State = &state, .Allocator = EMemoryAllocator::Extent, .ExtentCache = &cache};
            TTaskExecutionGuard pin(worker, 0);
            block = qdb_alloc(1 << 20);
            *static_cast<uint64_t*>(block) = 123;
            TKernelHeap::Detach(block);
            EXPECT_EQ(worker.Heap->Bytes(), 0);
        }).join();
    }
    EXPECT_EQ(*static_cast<uint64_t*>(block), 123);
    std::thread([&] { qdb_free(block); }).join();
}

TEST(ExecutionContext, MaterializedBatchOutlivesItsTaskTable) {
    TRowSet batch{};
    {
        TExecutionState state(1);
        std::thread([&] {
            TExecutionContext worker{.State = &state};
            TTaskExecutionGuard pin(worker, 0);
            auto* value = static_cast<int64_t*>(qdb_alloc(sizeof(int64_t)));
            *value = 456;
            auto* columns = static_cast<TColumn*>(qdb_alloc(sizeof(TColumn)));
            *columns = {.Data = reinterpret_cast<char*>(value)};
            auto* owners = static_cast<int64_t*>(qdb_alloc(4 * sizeof(int64_t)));
            owners[0] = 2;
            owners[1] = reinterpret_cast<int64_t>(value);
            owners[2] = reinterpret_cast<int64_t>(columns);
            owners[3] = 0;
            batch.RefCount = 1;
            batch.RowCount = 1;
            batch.Columns = columns;
            batch.Private = owners;
            AdoptKernelOwnedRowSet(batch);
            EXPECT_EQ(worker.Heap->Bytes(), 0);
        }).join();
    }
    std::thread([&] {
        EXPECT_EQ(*reinterpret_cast<int64_t*>(batch.Columns[0].Data), 456);
        Release(&batch);
    }).join();
}

TEST(ExecutionContext, StandaloneScopesRestoreTheirAllocationOwner) {
    TKernelHeap outerHeap;
    TKernelHeap innerHeap;
    TKernelHeapScope outer(outerHeap);
    auto* a = qdb_alloc(11);
    {
        TKernelHeapScope inner(innerHeap);
        auto* b = qdb_alloc(13);
        EXPECT_EQ(ExecutionContext().Heap, &innerHeap);
        EXPECT_EQ(outerHeap.Bytes(), 11);
        EXPECT_EQ(innerHeap.Bytes(), 13);
        qdb_free(b);
    }
    EXPECT_EQ(ExecutionContext().Heap, &outerHeap);
    qdb_free(a);
    EXPECT_EQ(outerHeap.Bytes(), 0);
}

TEST(ExecutionContext, NestedQueriesRestoreWorkerContext) {
    TExecutionState a(1);
    TExecutionState b(1);
    TExecutionContext first{.State = &a};
    TExecutionContext second{.State = &b};
    TTaskExecutionGuard outer(first, 0);
    {
        TTaskExecutionGuard inner(second, 0);
        EXPECT_EQ(&ExecutionContext(), &second);
    }
    EXPECT_EQ(&ExecutionContext(), &first);
    EXPECT_EQ(second.Heap, nullptr);
}

TEST(ExecutionContext, RowErrorDeferralRecordsFailuresBetweenBeginAndEnd) {
    TKernelHeap heap;
    TKernelHeapScope scope(heap);
    EXPECT_THROW(qdb_row_error("bad row"), NQumir::TError);
    {
        const auto saved = BeginRowErrorDeferral();
        EXPECT_EQ(qdb_row_error("bad row"), 0);
        EXPECT_TRUE(EndRowErrorDeferral(saved));
    }
    EXPECT_THROW(qdb_row_error("bad row"), NQumir::TError);
}

TEST(ExecutionContext, AllocationAlignmentAndFailure) {
    TKernelHeap heap;
    TKernelHeapScope scope(heap);
    for (int64_t size : {0, 1, 16, 67, 1024}) {
        auto* block = qdb_alloc(size);
        ASSERT_NE(block, nullptr);
        EXPECT_EQ(reinterpret_cast<uintptr_t>(block) % alignof(std::max_align_t), 0);
        qdb_free(block);
    }
    // A big block starts at a page, from whichever source.
    for (auto allocator : {EMemoryAllocator::System, EMemoryAllocator::Extent, EMemoryAllocator::Arrow}) {
        ExecutionContext().Allocator = allocator;
        for (int64_t size : {64 << 10, 100'000, 2 << 20}) {
            auto* block = qdb_alloc(size);
            ASSERT_NE(block, nullptr);
            EXPECT_EQ(reinterpret_cast<uintptr_t>(block) % sysconf(_SC_PAGESIZE), 0) << size;
            std::memset(block, 1, size);
            qdb_free(block);
        }
    }
    EXPECT_EQ(qdb_alloc(-1), nullptr);
    EXPECT_EQ(TKernelHeap::AllocateUnowned(SIZE_MAX), nullptr);
    qdb_free(nullptr);
    EXPECT_EQ(heap.Bytes(), 0);
}

TEST(ExecutionContext, ArrowAllocatorTakesEveryBlockFromArrow) {
    auto* pool = arrow::default_memory_pool();
    const int64_t before = pool->bytes_allocated();
    TExecutionState state(1);
    TExecutionContext worker{.State = &state, .Allocator = EMemoryAllocator::Arrow};
    TTaskExecutionGuard pin(worker, 0);
    auto* small = qdb_alloc(64);
    auto* large = qdb_alloc(1 << 20);
    ASSERT_NE(small, nullptr);
    ASSERT_NE(large, nullptr);
    EXPECT_GE(pool->bytes_allocated() - before, 64 + (1 << 20));
    // An owned block returns to its heap; a detached one is freed without a context.
    std::thread([&] { qdb_free(small); }).join();
    TKernelHeap::Detach(large);
    std::thread([&] { qdb_free(large); }).join();
    worker.Heap->Collect();
    EXPECT_EQ(worker.Heap->Bytes(), 0);
    EXPECT_EQ(pool->bytes_allocated(), before);
}

#if defined(__linux__)

TEST(ExecutionContext, GlobalExtentsSplitBestFitAndCoalesce) {
    // Earlier tests leave free extents in the process arena. Every size here is far
    // above anything they allocate, so the only free extent that can serve a request
    // is the one this test carves itself (or the untouched tail of the arena).
    constexpr size_t unit = size_t{64} << 20;
    constexpr size_t guardBytes = unit / 4;
    // The leading block keeps a small free extent of an earlier test from coalescing
    // with the first hole.
    auto* lead = static_cast<std::byte*>(TKernelExtentCache::Allocate(guardBytes, nullptr));
    auto* small = static_cast<std::byte*>(TKernelExtentCache::Allocate(unit, nullptr));
    auto* middle = static_cast<std::byte*>(TKernelExtentCache::Allocate(guardBytes, nullptr));
    auto* large = static_cast<std::byte*>(TKernelExtentCache::Allocate(2 * unit, nullptr));
    auto* guard = static_cast<std::byte*>(TKernelExtentCache::Allocate(guardBytes, nullptr));
    ASSERT_NE(lead, nullptr);
    ASSERT_NE(small, nullptr);
    ASSERT_NE(middle, nullptr);
    ASSERT_NE(large, nullptr);
    ASSERT_NE(guard, nullptr);
    EXPECT_EQ(small, lead + guardBytes);
    EXPECT_EQ(middle, small + unit);
    EXPECT_EQ(large, middle + guardBytes);
    EXPECT_EQ(guard, large + 2 * unit);
    TKernelExtentCache::Release(small, unit, nullptr);
    TKernelExtentCache::Release(large, 2 * unit, nullptr);

    // Best fit: the 1-unit hole serves both requests and is split.
    auto* first = TKernelExtentCache::Allocate(3 * unit / 4, nullptr);
    auto* rest = TKernelExtentCache::Allocate(unit / 4, nullptr);
    EXPECT_EQ(first, small);
    EXPECT_EQ(rest, small + 3 * unit / 4);
    TKernelExtentCache::Release(first, 3 * unit / 4, nullptr);
    TKernelExtentCache::Release(rest, unit / 4, nullptr);
    TKernelExtentCache::Release(middle, guardBytes, nullptr);

    // Both holes and the guard between them coalesce into one extent.
    auto* merged = TKernelExtentCache::Allocate(3 * unit + guardBytes, nullptr);
    EXPECT_EQ(merged, small);
    TKernelExtentCache::Release(merged, 3 * unit + guardBytes, nullptr);
    TKernelExtentCache::Release(guard, guardBytes, nullptr);
    TKernelExtentCache::Release(lead, guardBytes, nullptr);
}

TEST(ExecutionContext, WorkerCachesLargeReturnsForTheNextTask) {
    constexpr int64_t bytes = 256 << 10;
    TExecutionState state(2);
    TKernelExtentCache cache;
    TExecutionContext worker{.State = &state, .Allocator = EMemoryAllocator::Extent, .ExtentCache = &cache};
    void* original;
    {
        TTaskExecutionGuard pin(worker, 0);
        original = qdb_alloc(bytes);
        ASSERT_NE(original, nullptr);
        std::thread([&] { qdb_free(original); }).join();
        EXPECT_EQ(worker.Heap->Bytes(), bytes);
    }
    EXPECT_EQ(state.Heap(0).Bytes(), 0);
    auto* shared = qdb_alloc(bytes);
    EXPECT_NE(shared, original);
    {
        TTaskExecutionGuard pin(worker, 1);
        auto* reused = qdb_alloc(bytes);
        EXPECT_EQ(reused, original);
        qdb_free(reused);
    }
    qdb_free(shared);
}

TEST(ExecutionContext, ExtentArrowPoolSplitsBuffersBySize) {
    constexpr int64_t small = 4096;
    constexpr int64_t large = TKernelExtentCache::MinBytes;
    auto* pool = ExtentMemoryPool();
    auto* system = arrow::system_memory_pool();
    EXPECT_EQ(pool->backend_name(), "extent");
    const int64_t before = pool->bytes_allocated();
    const int64_t total = pool->total_bytes_allocated();
    const int64_t allocations = pool->num_allocations();
    const int64_t systemBefore = system->bytes_allocated();

    uint8_t* buffer = nullptr;
    uint8_t* extent = nullptr;
    ASSERT_TRUE(pool->Allocate(small, &buffer).ok());
    ASSERT_TRUE(pool->Allocate(large, &extent).ok());
    EXPECT_EQ(system->bytes_allocated(), systemBefore + small);
    EXPECT_EQ(reinterpret_cast<uintptr_t>(extent) % arrow::kDefaultBufferAlignment, 0);
    EXPECT_EQ(pool->bytes_allocated(), before + small + large);

    // Crossing the threshold moves the bytes between the system pool and the arena.
    buffer[small - 1] = 7;
    ASSERT_TRUE(pool->Reallocate(small, 2 * large, &buffer).ok());
    EXPECT_EQ(buffer[small - 1], 7);
    EXPECT_EQ(system->bytes_allocated(), systemBefore);
    ASSERT_TRUE(pool->Reallocate(2 * large, small, &buffer).ok());
    EXPECT_EQ(buffer[small - 1], 7);
    EXPECT_EQ(system->bytes_allocated(), systemBefore + small);

    pool->Free(buffer, small);
    pool->Free(extent, large);
    EXPECT_EQ(system->bytes_allocated(), systemBefore);
    EXPECT_EQ(pool->bytes_allocated(), before);
    EXPECT_GE(pool->max_memory(), before + small + 2 * large);
    EXPECT_EQ(pool->num_allocations(), allocations + 4);
    EXPECT_EQ(pool->total_bytes_allocated(), total + 2 * small + 3 * large);

    // Zero size is a valid empty allocation.
    uint8_t* empty = nullptr;
    ASSERT_TRUE(pool->Allocate(0, &empty).ok());
    pool->Free(empty, 0);
    // An alignment above 64 is served by the system pool, not the arena.
    uint8_t* aligned = nullptr;
    ASSERT_TRUE(pool->Allocate(2 * large, 128, &aligned).ok());
    EXPECT_EQ(reinterpret_cast<uintptr_t>(aligned) % 128, 0);
    EXPECT_EQ(system->bytes_allocated(), systemBefore + 2 * large);
    pool->Free(aligned, 2 * large, 128);
    EXPECT_EQ(system->bytes_allocated(), systemBefore);
    // Growing inside the arena keeps the contents.
    uint8_t* grown = nullptr;
    ASSERT_TRUE(pool->Allocate(large, &grown).ok());
    grown[large - 1] = 9;
    ASSERT_TRUE(pool->Reallocate(large, 4 * large, &grown).ok());
    EXPECT_EQ(grown[large - 1], 9);
    EXPECT_EQ(system->bytes_allocated(), systemBefore);
    pool->Free(grown, 4 * large);
    EXPECT_EQ(pool->bytes_allocated(), before);
}

#endif

namespace {

class TAllocatingTask final : public ITask {
public:
    ETaskResult Execute() override {
        EXPECT_NE(TryExecutionContext(), nullptr);
        EXPECT_NE(ExecutionContext().Heap, nullptr);
        EXPECT_EQ(ExecutionContext().Heap, &ExecutionContext().State->Heap(Slot));
        qdb_alloc(96);
        Bytes = ExecutionContext().Heap->Bytes();
        Workers = ExecutionContext().Workers;
        return ETaskResult::FINISHED;
    }

    size_t Slot = 0;
    size_t Bytes = 0;
    size_t Workers = 0;
};

class TMaterializingTask final : public ITask {
public:
    explicit TMaterializingTask(TRowSet& output)
        : Output_(output)
    {}

    ETaskResult Execute() override {
        auto* value = static_cast<int64_t*>(qdb_alloc(sizeof(int64_t)));
        *value = 456;
        auto* columns = static_cast<TColumn*>(qdb_alloc(sizeof(TColumn)));
        *columns = {.Data = reinterpret_cast<char*>(value)};
        auto* owners = static_cast<int64_t*>(qdb_alloc(4 * sizeof(int64_t)));
        owners[0] = 2;
        owners[1] = reinterpret_cast<int64_t>(value);
        owners[2] = reinterpret_cast<int64_t>(columns);
        owners[3] = 0;
        Output_.RefCount = 1;
        Output_.RowCount = 1;
        Output_.Columns = columns;
        Output_.Private = owners;
        AdoptKernelOwnedRowSet(Output_);
        return ETaskResult::FINISHED;
    }

private:
    TRowSet& Output_;
};

class TAbandonedHeapTask final : public ITask {
public:
    ETaskResult Execute() override {
        if (!Block) {
            Block = qdb_alloc(64);
            Allocated.store(true, std::memory_order_release);
            // The rowset wakes the consumer, which never reads it: the lane stays full.
            Output.Push(TRowSet{.RowCount = 0, .RefCount = 1});
        }
        return ETaskResult::BLOCKED_OUTPUT;
    }

    TOutputPort Output;
    // The block belongs to the task heap, which reclaims it at teardown.
    void* Block = nullptr;
    std::atomic<bool> Allocated = false;
};

class TEarlyFinishTask final : public ITask {
public:
    explicit TEarlyFinishTask(TAbandonedHeapTask& producer)
        : Producer_(producer)
    {}

    ETaskResult Execute() override {
        if (!Producer_.Allocated.load(std::memory_order_acquire)) {
            return ETaskResult::NEED_DATA;
        }
        HeapBytes = ExecutionContext().State->Heap(0).Bytes();
        return ETaskResult::FINISHED;
    }

    size_t HeapBytes = 0;

private:
    TAbandonedHeapTask& Producer_;
};

} // namespace

TEST(ExecutionContext, SchedulerPinsAllocationDomain) {
    TTaskGraph graph;
    TAllocatingTask task;
    graph.AddNode(task);
    const auto sealed = Unwrap(graph.Seal());
    TThreadedScheduler scheduler(sealed, TestWorkerPool(), 2);
    ASSERT_TRUE(Succeeded(scheduler.Run()));
    EXPECT_EQ(task.Bytes, 96u);
    EXPECT_EQ(TryExecutionContext(), nullptr);
}

TEST(ExecutionContext, SchedulersCreateExecutionStateFromTaskCount) {
    for (bool threaded : {false, true}) {
        SCOPED_TRACE(threaded);
        TAllocatingTask source;
        TAllocatingTask task;
        task.Slot = 1;
        TTaskGraph graph;
        auto& sourceNode = graph.AddNode(source);
        auto& root = graph.AddNode(task);
        graph.AddOwnedEdge(sourceNode, root, std::make_unique<TOneToOneConnection>());
        const auto sealed = Unwrap(graph.Seal());
        ASSERT_EQ(sealed.TaskCount(), 2u);

        const auto run = threaded
            ? TThreadedScheduler(sealed, TestWorkerPool(), 2).Run()
            : TSingleThreadedScheduler(sealed).Run();
        ASSERT_TRUE(Succeeded(run));
        EXPECT_EQ(root.State.load(), ETaskState::Finished);
        EXPECT_EQ(task.Bytes, 96u);
        EXPECT_EQ(task.Workers, threaded ? 2u : 1u);
        EXPECT_EQ(TryExecutionContext(), nullptr);
    }
}

TEST(ExecutionContext, PublishedBatchOutlivesSchedulerAndGraph) {
    for (bool threaded : {false, true}) {
        SCOPED_TRACE(threaded);
        TRowSet batch{};
        {
            TTaskGraph graph;
            graph.AddOwnedNode(std::make_unique<TMaterializingTask>(batch));
            const auto sealed = Unwrap(graph.Seal());
            const auto run = threaded
                ? TThreadedScheduler(sealed, TestWorkerPool(), 2).Run()
                : TSingleThreadedScheduler(sealed).Run();
            ASSERT_TRUE(Succeeded(run));
        }
        EXPECT_EQ(*reinterpret_cast<int64_t*>(batch.Columns[0].Data), 456);
        Release(&batch);
    }
}

TEST(ExecutionContext, AbandonedTaskHeapIsReclaimedBeforeGraphTeardown) {
    for (bool threaded : {false, true}) {
        SCOPED_TRACE(threaded);
        TTaskGraph graph;
        auto producerTask = std::make_unique<TAbandonedHeapTask>();
        auto* producer = producerTask.get();
        auto consumerTask = std::make_unique<TEarlyFinishTask>(*producer);
        auto* consumer = consumerTask.get();
        auto& source = graph.AddOwnedNode(std::move(producerTask));
        auto& sink = graph.AddOwnedNode(std::move(consumerTask));
        auto& edge = graph.AddOwnedEdge(source, sink, std::make_unique<TOneToOneConnection>());
        producer->Output = {.Connection = edge.Connection};
        const auto sealed = Unwrap(graph.Seal());

        const auto run = threaded
            ? TThreadedScheduler(sealed, TestWorkerPool(), 2).Run()
            : TSingleThreadedScheduler(sealed).Run();
        ASSERT_TRUE(Succeeded(run));
        EXPECT_EQ(source.State.load(), ETaskState::Idle);
        EXPECT_EQ(consumer->HeapBytes, 64u);
        EXPECT_NE(producer->Block, nullptr);
    }
}

TEST(CacheBytesPerWorker, MoreWorkersGetLessButNeverLessThanTheL2) {
    EXPECT_GE(CacheBytesPerWorker(1), CacheBytesPerWorker(4));
    EXPECT_GE(CacheBytesPerWorker(4), CacheBytesPerWorker(1024));
    EXPECT_GE(CacheBytesPerWorker(1024), L2CacheBytesPerCore().value_or(FallbackL2CacheBytes));
}

int main(int argc, char** argv) {
    ::testing::InitGoogleTest(&argc, argv);
    return RUN_ALL_TESTS();
}
