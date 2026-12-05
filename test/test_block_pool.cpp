#include <qdb/kernel/block_pool.h>
#include <qdb/kernel/execution_context.h>
#include <qdb/modules/qumirdb_runtime.h>

#include <gtest/gtest.h>

#include <cstdint>
#include <cstring>
#include <iterator>
#include <thread>
#include <utility>
#include <vector>

using namespace NQdb;

namespace {

constexpr size_t KiB = 1024;
constexpr size_t MiB = 1024 * KiB;

} // namespace

TEST(BlockPool, ReusesAFreedBlockOfItsClass) {
    TBlockPool pool(64 * MiB);
    auto* block = pool.Allocate(MiB);
    ASSERT_NE(block, nullptr);
    std::memset(block, 0x5a, MiB);
    pool.Release(block, MiB);
    EXPECT_EQ(pool.LiveBytes(), 0);
    EXPECT_EQ(pool.RetainedBytes(), MiB);

    // Any size of the class (1 MiB - 256 KiB, 1 MiB] takes the same block.
    auto* again = pool.Allocate(MiB - 100 * KiB);
    EXPECT_EQ(again, block);
    EXPECT_EQ(pool.LiveBytes(), MiB);
    EXPECT_EQ(pool.RetainedBytes(), 0);
    pool.Release(again, MiB - 100 * KiB);
}

TEST(BlockPool, ClassesSplitEachDoublingInFour) {
    TBlockPool pool(64 * MiB);
    const std::vector<std::pair<size_t, size_t>> sizes = {
        {TBlockPool::MinBytes, 64 * KiB},
        {TBlockPool::MinBytes + 1, 80 * KiB},
        {96 * KiB, 96 * KiB},
        {100 * KiB, 112 * KiB},
        {MiB, MiB},
        // A power of two plus a block header.
        {MiB + 48, MiB + 256 * KiB},
        {3 * MiB, 3 * MiB},
        {7 * MiB + 1, 8 * MiB},
    };
    for (auto [bytes, classBytes] : sizes) {
        auto* block = pool.Allocate(bytes);
        ASSERT_NE(block, nullptr);
        EXPECT_EQ(pool.LiveBytes(), classBytes) << bytes;
        pool.Release(block, bytes);
        EXPECT_EQ(pool.RetainedBytes(), classBytes) << bytes;
        pool.Trim();
    }

    // A block of another class is not reused.
    auto* small = pool.Allocate(64 * KiB);
    pool.Release(small, 64 * KiB);
    auto* larger = pool.Allocate(64 * KiB + 1);
    EXPECT_NE(larger, small);
    EXPECT_EQ(pool.RetainedBytes(), 64 * KiB);
    pool.Release(larger, 64 * KiB + 1);
}

TEST(BlockPool, ReleasesFromOtherThreads) {
    TBlockPool pool(size_t{1} << 30);
    constexpr size_t threadCount = 4;
    constexpr size_t rounds = 200;
    const size_t sizes[] = {64 * KiB, 200 * KiB, MiB};
    std::vector<std::thread> threads;
    for (size_t t = 0; t < threadCount; ++t) {
        threads.emplace_back([&, t] {
            std::vector<std::pair<void*, size_t>> held;
            for (size_t i = 0; i < rounds; ++i) {
                const size_t bytes = sizes[(i + t) % std::size(sizes)];
                auto* block = static_cast<uint8_t*>(pool.Allocate(bytes));
                ASSERT_NE(block, nullptr);
                std::memset(block, static_cast<int>(t), bytes);
                held.emplace_back(block, bytes);
                if (held.size() == 8) {
                    for (auto [heldBlock, heldBytes] : held) {
                        // Nobody else wrote to a block while it was handed out.
                        const auto* bytesOf = static_cast<const uint8_t*>(heldBlock);
                        ASSERT_EQ(bytesOf[0], t);
                        ASSERT_EQ(bytesOf[heldBytes - 1], t);
                    }
                    // Another thread releases half of them.
                    std::thread([&pool, half = std::vector(held.begin(), held.begin() + 4)] {
                        for (auto [heldBlock, heldBytes] : half) {
                            pool.Release(heldBlock, heldBytes);
                        }
                    }).join();
                    for (size_t j = 4; j < held.size(); ++j) {
                        pool.Release(held[j].first, held[j].second);
                    }
                    held.clear();
                }
            }
            for (auto [heldBlock, heldBytes] : held) {
                pool.Release(heldBlock, heldBytes);
            }
        });
    }
    for (auto& thread : threads) {
        thread.join();
    }
    EXPECT_EQ(pool.LiveBytes(), 0);
    EXPECT_GT(pool.RetainedBytes(), 0);
    pool.Trim();
    EXPECT_EQ(pool.RetainedBytes(), 0);
}

TEST(BlockPool, BudgetBoundsLiveAndRetainedBytes) {
    TBlockPool pool(2 * MiB);
    void* blocks[3];
    for (auto& block : blocks) {
        block = pool.Allocate(MiB);
        ASSERT_NE(block, nullptr);
    }
    // Three live blocks leave no room: the first goes back to the system.
    for (auto* block : blocks) {
        pool.Release(block, MiB);
        EXPECT_LE(pool.LiveBytes() + pool.RetainedBytes(), 2 * MiB);
    }
    EXPECT_EQ(pool.LiveBytes(), 0);
    EXPECT_EQ(pool.RetainedBytes(), 2 * MiB);

    // A new block of another class takes the room of the retained ones.
    auto* larger = pool.Allocate(2 * MiB);
    ASSERT_NE(larger, nullptr);
    EXPECT_EQ(pool.LiveBytes(), 2 * MiB);
    EXPECT_EQ(pool.RetainedBytes(), 0);
    pool.Release(larger, 2 * MiB);
    EXPECT_EQ(pool.RetainedBytes(), 2 * MiB);
}

TEST(BlockPool, LastRunReturnsTheRetainedBlocks) {
    TBlockPool pool(64 * MiB);
    pool.BeginRun();
    pool.BeginRun();
    pool.Release(pool.Allocate(MiB), MiB);
    pool.EndRun();
    EXPECT_EQ(pool.RetainedBytes(), MiB);
    // A block released after its run, like a rowset that outlives its query.
    auto* late = pool.Allocate(MiB);
    pool.EndRun();
    EXPECT_EQ(pool.RetainedBytes(), 0);
    pool.Release(late, MiB);
    EXPECT_EQ(pool.RetainedBytes(), MiB);
}

TEST(BlockPool, KernelHeapsShareLargeBlocksAcrossTasks) {
    auto& pool = TBlockPool::Process();
    {
        TExecutionState state(2);
        TExecutionContext worker{.State = &state};
        void* block;
        {
            TTaskExecutionGuard pin(worker, 0);
            block = qdb_alloc(MiB);
            ASSERT_NE(block, nullptr);
            qdb_free(block);
        }
        {
            TTaskExecutionGuard pin(worker, 1);
            EXPECT_EQ(qdb_alloc(MiB), block);
            EXPECT_EQ(worker.Heap->Bytes(), MiB);
            // Small blocks stay with malloc, under the same tracking.
            const size_t live = pool.LiveBytes();
            EXPECT_GT(live, MiB);
            auto* small = qdb_alloc(1024);
            EXPECT_EQ(pool.LiveBytes(), live);
            EXPECT_EQ(worker.Heap->Bytes(), MiB + 1024);
            qdb_free(small);
        }
    }
    // The run's end takes the task's block back and returns it to the system.
    EXPECT_EQ(pool.LiveBytes(), 0);
    EXPECT_EQ(pool.RetainedBytes(), 0);
}

int main(int argc, char** argv) {
    ::testing::InitGoogleTest(&argc, argv);
    return RUN_ALL_TESTS();
}
