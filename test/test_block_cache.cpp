#include <qdb/kernel/block_cache.h>
#include <qdb/kernel/execution_context.h>
#include <qdb/modules/qumirdb_runtime.h>

#include <gtest/gtest.h>

#include <cstdint>
#include <cstring>
#include <thread>
#include <utility>
#include <vector>

using namespace NQdb;

namespace {

constexpr size_t KiB = 1024;
constexpr size_t MiB = 1024 * KiB;
// At least the block header of a kernel heap allocation (40 or 48 bytes).
constexpr size_t Header = 64;

} // namespace

TEST(BlockCache, ReusesAFreedBlockOfItsClass) {
    TBlockCache cache(64 * MiB);
    auto* block = cache.Allocate(MiB);
    ASSERT_NE(block, nullptr);
    std::memset(block, 0x5a, MiB);
    cache.Release(block, MiB);
    EXPECT_EQ(cache.RetainedBytes(), MiB);

    // Any size of the class (1 MiB - 256 KiB, 1 MiB] takes the same block.
    auto* again = cache.Allocate(MiB - 100 * KiB);
    EXPECT_EQ(again, block);
    EXPECT_EQ(cache.RetainedBytes(), 0);
    cache.Release(again, MiB - 100 * KiB);
}

TEST(BlockCache, ClassesSplitEachDoublingInFour) {
    const std::vector<std::pair<size_t, size_t>> sizes = {
        {TBlockCache::MinBytes, 64 * KiB},
        {TBlockCache::MinBytes + 1, 80 * KiB},
        {96 * KiB, 96 * KiB},
        {100 * KiB, 112 * KiB},
        {MiB, MiB},
        // A power of two plus a block header.
        {MiB + Header, MiB + 256 * KiB},
        {3 * MiB, 3 * MiB},
        {7 * MiB + 1, 8 * MiB},
        {TBlockCache::MaxBytes, TBlockCache::MaxBytes},
    };
    for (auto [bytes, capacity] : sizes) {
        EXPECT_EQ(TBlockCache::Capacity(bytes), capacity) << bytes;
    }

    // A block of another class is not reused: the miss returns it to the system.
    TBlockCache cache(64 * MiB);
    auto* small = cache.Allocate(64 * KiB);
    cache.Release(small, 64 * KiB);
    auto* larger = cache.Allocate(80 * KiB);
    ASSERT_NE(larger, nullptr);
    EXPECT_EQ(cache.RetainedBytes(), 0);
    cache.Release(larger, 80 * KiB);
    EXPECT_EQ(cache.RetainedBytes(), 80 * KiB);
}

TEST(BlockCache, LimitReturnsTheExcessToTheSystem) {
    TBlockCache cache(2 * MiB);
    void* blocks[3];
    for (auto& block : blocks) {
        block = cache.Allocate(MiB);
        ASSERT_NE(block, nullptr);
    }
    for (auto* block : blocks) {
        cache.Release(block, MiB);
    }
    EXPECT_EQ(cache.RetainedBytes(), 2 * MiB);
}

TEST(BlockCache, MissReturnsTheLargestOtherBlocksFirst) {
    TBlockCache cache(64 * MiB);
    auto* large = cache.Allocate(3 * MiB);
    auto* small = cache.Allocate(MiB);
    cache.Release(large, 3 * MiB);
    cache.Release(small, MiB);
    EXPECT_EQ(cache.RetainedBytes(), 4 * MiB);

    // The 3 MiB block makes room for 64 KiB; the 1 MiB one stays.
    auto* miss = cache.Allocate(64 * KiB);
    ASSERT_NE(miss, nullptr);
    EXPECT_EQ(cache.RetainedBytes(), MiB);
    EXPECT_EQ(cache.Allocate(MiB), small);

    // A miss larger than everything retained returns all of it.
    cache.Release(small, MiB);
    auto* huge = cache.Allocate(8 * MiB);
    ASSERT_NE(huge, nullptr);
    EXPECT_EQ(cache.RetainedBytes(), 0);
    cache.Release(huge, 8 * MiB);
    cache.Release(miss, 64 * KiB);
}

namespace {

// A scheduler worker: its context pins the task heaps of `state` and owns a cache.
struct TWorker {
    explicit TWorker(TExecutionState& state)
        : Context{.State = &state, .Blocks = &Blocks}
    {}

    TBlockCache Blocks{64 * MiB};
    TExecutionContext Context;
};

} // namespace

TEST(BlockCache, TasksOfAWorkerShareItsBlocks) {
    TExecutionState state(2);
    TWorker worker(state);
    void* block;
    {
        TTaskExecutionGuard pin(worker.Context, 0);
        block = qdb_alloc(MiB);
        ASSERT_NE(block, nullptr);
        qdb_free(block);
    }
    EXPECT_EQ(worker.Blocks.RetainedBytes(), TBlockCache::Capacity(MiB + Header));
    {
        TTaskExecutionGuard pin(worker.Context, 1);
        EXPECT_EQ(qdb_alloc(MiB), block);
        EXPECT_EQ(worker.Context.Heap->Bytes(), MiB);
        // Small blocks stay with malloc, under the same tracking.
        auto* small = qdb_alloc(1024);
        EXPECT_EQ(worker.Context.Heap->Bytes(), MiB + 1024);
        EXPECT_EQ(worker.Blocks.RetainedBytes(), 0);
        qdb_free(small);
        EXPECT_EQ(worker.Blocks.RetainedBytes(), 0);
    }
}

TEST(BlockCache, ForeignFreeReturnsThroughTheOwnerTask) {
    TExecutionState state(2);
    TWorker first(state);
    TWorker second(state);
    void* block;
    {
        TTaskExecutionGuard pin(first.Context, 0);
        block = qdb_alloc(MiB);
    }
    // Another task frees it on another worker: the block goes back to its task.
    std::thread([&] {
        TTaskExecutionGuard pin(second.Context, 1);
        qdb_free(block);
    }).join();
    EXPECT_EQ(second.Blocks.RetainedBytes(), 0);
    // The task collects it on the worker it runs on next, which keeps it.
    std::thread([&] {
        TTaskExecutionGuard pin(second.Context, 0);
        EXPECT_EQ(second.Context.Heap->Bytes(), 0);
        EXPECT_EQ(second.Blocks.RetainedBytes(), TBlockCache::Capacity(MiB + Header));
        EXPECT_EQ(qdb_alloc(MiB), block);
    }).join();
    EXPECT_EQ(first.Blocks.RetainedBytes(), 0);
}

TEST(BlockCache, DetachedBlockGoesToTheWorkerThatFreesIt) {
    TExecutionState state(2);
    TWorker producer(state);
    TWorker consumer(state);
    void* kept;
    void* returned;
    {
        TTaskExecutionGuard pin(producer.Context, 0);
        kept = qdb_alloc(200 * KiB);
        returned = qdb_alloc(200 * KiB);
        TKernelHeap::Detach(kept);
        TKernelHeap::Detach(returned);
    }
    std::thread([&] {
        TTaskExecutionGuard pin(consumer.Context, 1);
        qdb_free(kept);
    }).join();
    EXPECT_EQ(consumer.Blocks.RetainedBytes(), TBlockCache::Capacity(200 * KiB + Header));
    // Outside a task nobody keeps it.
    std::thread([&] { qdb_free(returned); }).join();
    EXPECT_EQ(producer.Blocks.RetainedBytes(), 0);
    EXPECT_EQ(consumer.Blocks.RetainedBytes(), TBlockCache::Capacity(200 * KiB + Header));
}

TEST(BlockCache, BlockAllocatedWithoutACacheFillsItsClass) {
    TKernelHeap standalone;
    void* block;
    {
        TKernelHeapScope scope(standalone);
        block = qdb_alloc(100 * KiB);
        TKernelHeap::Detach(block);
    }
    TExecutionState state(1);
    TWorker worker(state);
    TTaskExecutionGuard pin(worker.Context, 0);
    qdb_free(block);
    const size_t capacity = TBlockCache::Capacity(100 * KiB + Header);
    ASSERT_EQ(worker.Blocks.RetainedBytes(), capacity);
    // The largest request of the class gets the block and may write all of it.
    auto* again = static_cast<uint8_t*>(qdb_alloc(static_cast<int64_t>(capacity - Header)));
    EXPECT_EQ(again, block);
    std::memset(again, 0x5a, capacity - Header);
    qdb_free(again);
}

int main(int argc, char** argv) {
    ::testing::InitGoogleTest(&argc, argv);
    return RUN_ALL_TESTS();
}
