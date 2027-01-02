#include <gtest/gtest.h>

#include <qdb/scheduler/utils/mpmc.h>
#include <qdb/scheduler/utils/mpsc.h>
#include <qdb/scheduler/utils/spsc.h>
#include <qdb/scheduler/utils/work_permits.h>
#include <qdb/scheduler/utils/worker_queue.h>

#include <array>
#include <atomic>
#include <chrono>
#include <latch>
#include <memory>
#include <thread>
#include <variant>
#include <vector>

#if defined(__linux__)
#include <sched.h>
#include <sys/resource.h>
#endif

using namespace NQdb::NScheduler;

namespace {

TEST(SPSC, PreservesOrder) {
    TSPSC<int> queue(3);
    EXPECT_TRUE(queue.Empty());
    EXPECT_TRUE(queue.CanPush());

    int one = 1;
    int two = 2;
    int three = 3;
    ASSERT_TRUE(queue.TryPush(std::move(one)));
    ASSERT_TRUE(queue.TryPush(std::move(two)));
    ASSERT_TRUE(queue.TryPush(std::move(three)));
    EXPECT_FALSE(queue.CanPush());

    int value = 0;
    ASSERT_TRUE(queue.TryPop(value));
    EXPECT_EQ(value, 1);
    ASSERT_TRUE(queue.TryPop(value));
    EXPECT_EQ(value, 2);
    ASSERT_TRUE(queue.TryPop(value));
    EXPECT_EQ(value, 3);
    EXPECT_TRUE(queue.Empty());
    EXPECT_FALSE(queue.TryPop(value));
}

TEST(SPSC, RejectsPushWhenFull) {
    TSPSC<int> queue(1);
    int first = 10;
    int second = 20;
    ASSERT_TRUE(queue.TryPush(std::move(first)));
    EXPECT_FALSE(queue.TryPush(std::move(second)));

    int value = 0;
    ASSERT_TRUE(queue.TryPop(value));
    EXPECT_EQ(value, 10);
    ASSERT_TRUE(queue.TryPush(std::move(second)));
    ASSERT_TRUE(queue.TryPop(value));
    EXPECT_EQ(value, 20);
}

TEST(SPSC, SupportsMoveOnlyValues) {
    TSPSC<std::unique_ptr<int>> queue(1);
    ASSERT_TRUE(queue.TryPush(std::make_unique<int>(42)));

    std::unique_ptr<int> value;
    ASSERT_TRUE(queue.TryPop(value));
    ASSERT_NE(value, nullptr);
    EXPECT_EQ(*value, 42);
}

TEST(SPSC, PreservesCapacityAndOrderAcrossWraparound) {
    for (size_t capacity : {1, 2, 3, 7}) {
        SCOPED_TRACE(capacity);
        TSPSC<int> queue(capacity);
        int value = -1;
        for (int round = 0; round < 200; ++round) {
            for (size_t i = 0; i < capacity; ++i) {
                int item = round * capacity + i;
                ASSERT_TRUE(queue.TryPush(std::move(item)));
            }
            EXPECT_FALSE(queue.CanPush());
            int extra = -2;
            EXPECT_FALSE(queue.TryPush(std::move(extra)));
            for (size_t i = 0; i < capacity; ++i) {
                ASSERT_TRUE(queue.TryPop(value));
                EXPECT_EQ(value, round * capacity + i);
            }
            EXPECT_TRUE(queue.Empty());
            value = -1;
            EXPECT_FALSE(queue.TryPop(value));
            EXPECT_EQ(value, -1);
        }
    }
}

// Slots hold values raw: a popped one is moved out, the ones left go with the queue.
TEST(SPSC, DestroysRemainingValuesOnce) {
    struct TDeleter {
        int* Destroyed;
        void operator()(int* value) const {
            ++*Destroyed;
            delete value;
        }
    };
    using TValue = std::unique_ptr<int, TDeleter>;
    int destroyed = 0;
    {
        TSPSC<TValue> queue(3);
        for (int i = 0; i < 3; ++i) {
            ASSERT_TRUE(queue.TryPush(TValue(new int(i), TDeleter{&destroyed})));
        }
        TValue value(nullptr, TDeleter{&destroyed});
        for (int i = 0; i < 2; ++i) {
            ASSERT_TRUE(queue.TryPop(value));
            EXPECT_EQ(*value, i);
            value.reset();
        }
        EXPECT_EQ(destroyed, 2);
        // The second push wraps to the first slot.
        for (int i = 3; i < 5; ++i) {
            ASSERT_TRUE(queue.TryPush(TValue(new int(i), TDeleter{&destroyed})));
        }
        EXPECT_EQ(destroyed, 2);
    }
    EXPECT_EQ(destroyed, 5);
}

TEST(MPSC, PreservesCapacityAndOrderAcrossWraparound) {
    for (size_t capacity : {1, 2, 3, 7}) {
        SCOPED_TRACE(capacity);
        TMPSCQueue<int> queue(capacity);
        int value = -1;
        EXPECT_FALSE(queue.TryPop(value));
        EXPECT_EQ(value, -1);
        for (int round = 0; round < 200; ++round) {
            for (size_t i = 0; i < capacity; ++i) {
                int item = round * capacity + i;
                ASSERT_TRUE(queue.TryPush(std::move(item)));
            }
            int extra = -2;
            EXPECT_FALSE(queue.TryPush(std::move(extra)));
            for (size_t i = 0; i < capacity; ++i) {
                ASSERT_TRUE(queue.TryPop(value));
                EXPECT_EQ(value, round * capacity + i);
            }
            value = -1;
            EXPECT_FALSE(queue.TryPop(value));
            EXPECT_EQ(value, -1);
        }
    }
}

TEST(MPSC, SupportsMoveOnlyAndPreservesRejectedValues) {
    TMPSCQueue<std::unique_ptr<int>> queue(1);
    auto first = std::make_unique<int>(42);
    auto second = std::make_unique<int>(17);
    ASSERT_TRUE(queue.TryPush(std::move(first)));
    EXPECT_EQ(first, nullptr);
    EXPECT_FALSE(queue.TryPush(std::move(second)));
    ASSERT_NE(second, nullptr);
    EXPECT_EQ(*second, 17);
    std::unique_ptr<int> value;
    ASSERT_TRUE(queue.TryPop(value));
    ASSERT_NE(value, nullptr);
    EXPECT_EQ(*value, 42);
    ASSERT_TRUE(queue.TryPush(std::move(second)));
    ASSERT_TRUE(queue.TryPop(value));
    ASSERT_NE(value, nullptr);
    EXPECT_EQ(*value, 17);
    EXPECT_FALSE(queue.TryPop(value));
    EXPECT_EQ(*value, 17);
}

TEST(MPSC, DestroysRemainingValues) {
    struct TDeleter {
        int* Destroyed;
        void operator()(int* value) const {
            ++*Destroyed;
            delete value;
        }
    };
    using TValue = std::unique_ptr<int, TDeleter>;
    int destroyed = 0;
    {
        TMPSCQueue<TValue> queue(2);
        ASSERT_TRUE(queue.TryPush(TValue(new int(1), TDeleter{&destroyed})));
        ASSERT_TRUE(queue.TryPush(TValue(new int(2), TDeleter{&destroyed})));
        EXPECT_EQ(destroyed, 0);
    }
    EXPECT_EQ(destroyed, 2);
}

// TryPush builds a variant's alternative in its cell; Front shows the next value without
// taking it, the consumer may move from it, and Pop frees the cell and destroys the value once.
TEST(MPSC, FrontAndPopTakeTheValueInItsCell) {
    struct TDeleter {
        int* Destroyed;
        void operator()(int* value) const {
            ++*Destroyed;
            delete value;
        }
    };
    using TPtr = std::unique_ptr<int, TDeleter>;
    using TValue = std::variant<TPtr, int>;
    int destroyed = 0;
    TMPSCQueue<TValue> queue(2);
    EXPECT_EQ(queue.Front(), nullptr);
    ASSERT_TRUE(queue.TryPush(TPtr(new int(1), TDeleter{&destroyed})));
    ASSERT_TRUE(queue.TryPush(2));
    auto* front = queue.Front();
    ASSERT_NE(front, nullptr);
    EXPECT_EQ(queue.Front(), front);
    auto taken = std::move(std::get<TPtr>(*front));
    EXPECT_EQ(*taken, 1);
    // The moved-from value holds its cell until Pop.
    EXPECT_FALSE(queue.TryPush(3));
    queue.Pop();
    EXPECT_EQ(destroyed, 0);
    taken.reset();
    EXPECT_EQ(destroyed, 1);
    // The freed cell takes the next push, across the wraparound.
    ASSERT_TRUE(queue.TryPush(3));
    TValue value;
    ASSERT_TRUE(queue.TryPop(value));
    EXPECT_EQ(std::get<int>(value), 2);
    front = queue.Front();
    ASSERT_NE(front, nullptr);
    EXPECT_EQ(std::get<int>(*front), 3);
    queue.Pop();
    EXPECT_EQ(queue.Front(), nullptr);
    EXPECT_FALSE(queue.TryPop(value));
}

TEST(MPSC, WaitsForReservedSlotPublication) {
    struct TValue {
        int Value;
        std::latch* Reserved = nullptr;
        std::latch* Publish = nullptr;

        explicit TValue(int value, std::latch* reserved = nullptr, std::latch* publish = nullptr)
            : Value(value)
            , Reserved(reserved)
            , Publish(publish)
        {}

        TValue(TValue&& other) noexcept
            : Value(other.Value)
        {
            if (other.Reserved) {
                other.Reserved->count_down();
                other.Publish->wait();
            }
            other.Value = -1;
        }

        TValue& operator=(TValue&& other) noexcept {
            Value = std::exchange(other.Value, -1);
            return *this;
        }
    };
    TMPSCQueue<TValue> queue(2);
    std::latch reserved(1);
    std::latch publish(1);
    TValue first(10, &reserved, &publish);
    bool firstPushed = false;
    std::thread producer([&] { firstPushed = queue.TryPush(std::move(first)); });
    reserved.wait();
    TValue second(20);
    const bool secondPushed = queue.TryPush(std::move(second));
    TValue extra(30);
    const bool extraPushed = queue.TryPush(std::move(extra));
    TValue value(-1);
    const bool poppedBeforePublication = queue.TryPop(value);
    publish.count_down();
    producer.join();

    ASSERT_TRUE(firstPushed);
    ASSERT_TRUE(secondPushed);
    EXPECT_FALSE(extraPushed);
    EXPECT_EQ(extra.Value, 30);
    EXPECT_FALSE(poppedBeforePublication);
    EXPECT_EQ(value.Value, -1);
    ASSERT_TRUE(queue.TryPop(value));
    EXPECT_EQ(value.Value, 10);
    ASSERT_TRUE(queue.TryPop(value));
    EXPECT_EQ(value.Value, 20);
    EXPECT_FALSE(queue.TryPop(value));
}

TEST(MPSC, RejectsPushOnlyWhenFull) {
    constexpr int producerCount = 8;
    constexpr int itemsPerProducer = 100000;
    constexpr int itemCount = producerCount * itemsPerProducer;
    // The queue never fills up, so every rejected push is spurious.
    TMPSCQueue<int> queue(itemCount);
    std::latch start(1);
    std::atomic<int> rejected = 0;
    std::vector<std::thread> producers;
    for (int producer = 0; producer < producerCount; ++producer) {
        producers.emplace_back([&] {
            start.wait();
            for (int i = 0; i < itemsPerProducer; ++i) {
                int item = i;
                while (!queue.TryPush(std::move(item))) {
                    rejected.fetch_add(1, std::memory_order_relaxed);
                }
            }
        });
    }
    start.count_down();
    int consumed = 0;
    int value = 0;
    while (consumed < itemCount) {
        if (queue.TryPop(value)) {
            ++consumed;
        }
    }
    for (auto& producer : producers) {
        producer.join();
    }
    EXPECT_EQ(rejected.load(), 0);
}

TEST(MPSC, NeverRejectsPushWhenQueueCannotBeFull) {
    constexpr int producerCount = 8;
    // Each producer has at most one item queued, so the queue never fills up
    // and every rejected push is spurious.
    TMPSCQueue<int> queue(producerCount + 1);
    struct alignas(64) TFlag {
        std::atomic<bool> InFlight = false;
    };
    std::vector<TFlag> flags(producerCount);
    std::atomic<bool> stop = false;
    std::atomic<int> rejected = 0;
    std::vector<std::thread> producers;
    for (int producer = 0; producer < producerCount; ++producer) {
        producers.emplace_back([&, producer] {
            while (!stop.load(std::memory_order_relaxed)) {
                if (flags[producer].InFlight.load(std::memory_order_acquire)) {
                    continue;
                }
                flags[producer].InFlight.store(true, std::memory_order_relaxed);
                int item = producer;
                if (!queue.TryPush(std::move(item))) {
                    rejected.fetch_add(1, std::memory_order_relaxed);
                    flags[producer].InFlight.store(false, std::memory_order_relaxed);
                }
            }
        });
    }
    std::thread consumer([&] {
        int value = 0;
        while (!stop.load(std::memory_order_relaxed)) {
            if (queue.TryPop(value)) {
                flags[value].InFlight.store(false, std::memory_order_release);
            }
        }
    });
    std::this_thread::sleep_for(std::chrono::seconds(1));
    stop.store(true);
    for (auto& producer : producers) {
        producer.join();
    }
    consumer.join();
    EXPECT_EQ(rejected.load(), 0);
}

TEST(MPSC, TransfersAllItemsWithMultipleProducersInProducerOrder) {
    struct TItem {
        int Producer;
        int Index;
    };
    constexpr int producerCount = 4;
    constexpr int itemsPerProducer = 1000;
    constexpr int itemCount = producerCount * itemsPerProducer;
    for (size_t capacity : {1, 3, 32}) {
        SCOPED_TRACE(capacity);
        TMPSCQueue<TItem> queue(capacity);
        std::latch start(1);
        std::atomic<bool> stop = false;
        std::vector<std::thread> producers;
        for (int producer = 0; producer < producerCount; ++producer) {
            producers.emplace_back([&, producer] {
                start.wait();
                for (int i = 0; i < itemsPerProducer; ++i) {
                    TItem item{producer, i};
                    while (!queue.TryPush(std::move(item))) {
                        if (stop.load(std::memory_order_relaxed)) {
                            return;
                        }
                        std::this_thread::yield();
                    }
                }
            });
        }
        start.count_down();
        // Detects a stall, not slowness: with capacity 1 every item is a handoff, and on
        // a loaded machine each yield gives a whole time slice to another process.
        constexpr auto stallTimeout = std::chrono::seconds(10);
        auto deadline = std::chrono::steady_clock::now() + stallTimeout;
        std::vector<int> next(producerCount, 0);
        int consumed = 0;
        while (consumed < itemCount && std::chrono::steady_clock::now() < deadline) {
            TItem item{-1, -1};
            if (!queue.TryPop(item)) {
                std::this_thread::yield();
                continue;
            }
            EXPECT_GE(item.Producer, 0);
            EXPECT_LT(item.Producer, producerCount);
            if (item.Producer >= 0 && item.Producer < producerCount) {
                EXPECT_EQ(item.Index, next[item.Producer]++);
            }
            ++consumed;
            deadline = std::chrono::steady_clock::now() + stallTimeout;
        }
        stop.store(true, std::memory_order_relaxed);
        for (auto& producer : producers) {
            producer.join();
        }
        ASSERT_EQ(consumed, itemCount);
        for (const auto count : next) {
            EXPECT_EQ(count, itemsPerProducer);
        }
        TItem item{-1, -1};
        EXPECT_FALSE(queue.TryPop(item));
    }
}

TEST(MPMC, PreservesSingleProducerOrder) {
    TMPMCQueue<int> queue(4);
    for (int i = 0; i < 4; ++i) {
        int value = i;
        ASSERT_TRUE(queue.TryPush(std::move(value)));
    }

    int extra = 100;
    EXPECT_FALSE(queue.TryPush(std::move(extra)));

    for (int i = 0; i < 4; ++i) {
        int value = -1;
        ASSERT_TRUE(queue.TryPop(value));
        EXPECT_EQ(value, i);
    }

    int value = -1;
    EXPECT_FALSE(queue.TryPop(value));
}

TEST(MPMC, TransfersAllItemsWithMultipleProducersAndConsumers) {
    constexpr int producerCount = 4;
    constexpr int consumerCount = 4;
    constexpr int itemsPerProducer = 1000;
    constexpr int itemCount = producerCount * itemsPerProducer;

    TMPMCQueue<int> queue(32);
    std::atomic<int> consumed = 0;
    std::vector<std::atomic<int>> seen(itemCount);
    std::vector<std::thread> threads;

    for (int producer = 0; producer < producerCount; ++producer) {
        threads.emplace_back([producer, &queue]() {
            for (int i = 0; i < itemsPerProducer; ++i) {
                int value = producer * itemsPerProducer + i;
                while (!queue.TryPush(std::move(value))) {
                    std::this_thread::yield();
                }
            }
        });
    }

    for (int consumer = 0; consumer < consumerCount; ++consumer) {
        threads.emplace_back([&queue, &consumed, &seen, itemCount]() {
            while (consumed.load(std::memory_order_acquire) < itemCount) {
                int value = -1;
                if (!queue.TryPop(value)) {
                    std::this_thread::yield();
                    continue;
                }
                ASSERT_GE(value, 0);
                ASSERT_LT(value, itemCount);
                seen[value].fetch_add(1, std::memory_order_relaxed);
                consumed.fetch_add(1, std::memory_order_release);
            }
        });
    }

    for (auto& thread : threads) {
        thread.join();
    }

    EXPECT_EQ(consumed.load(std::memory_order_acquire), itemCount);
    for (int i = 0; i < itemCount; ++i) {
        EXPECT_EQ(seen[i].load(std::memory_order_relaxed), 1) << i;
    }
}

// The source runs between every two looks for a task that waits. So it never waits, and the task below it does.
TEST(WorkerQueue, TaskThatHasJustComeDoesNotWait) {
    TWorkerQueue<int> queue;
    int source = 0;
    int below = 0;
    const auto runSource = [&] {
        EXPECT_EQ(queue.PopNewest(), &source);
        queue.Push(&source);
    };
    queue.Push(&source);
    EXPECT_EQ(queue.PopWaiting(), nullptr);
    runSource();
    EXPECT_EQ(queue.PopWaiting(), nullptr);

    EXPECT_EQ(queue.PopNewest(), &source);
    queue.Push(&below);
    queue.Push(&source);
    EXPECT_EQ(queue.PopWaiting(), nullptr);
    runSource();
    EXPECT_EQ(queue.PopWaiting(), &below);
    runSource();
    EXPECT_EQ(queue.PopWaiting(), nullptr);

    // Another worker takes the source, and a new task comes.
    EXPECT_EQ(queue.PopOldest(), &source);
    queue.Push(&below);
    EXPECT_EQ(queue.PopWaiting(), nullptr);
    EXPECT_EQ(queue.PopWaiting(), &below);
    EXPECT_EQ(queue.PopWaiting(), nullptr);

    // Both ends of the queue pass the end of its 64 slots, and it grows while the oldest task is not in the first.
    std::array<int, 140> tasks;
    const auto push = [&](size_t from, size_t to) {
        for (size_t i = from; i < to; ++i) {
            queue.Push(&tasks[i]);
        }
    };
    push(0, 64);
    for (size_t i = 64; i > 50; --i) {
        EXPECT_EQ(queue.PopNewest(), &tasks[i - 1]);
    }
    push(50, 64);
    for (size_t i = 0; i < 63; ++i) {
        EXPECT_EQ(queue.PopOldest(), &tasks[i]);
    }
    push(64, tasks.size());
    EXPECT_EQ(queue.Newest(), &tasks.back());
    for (size_t i = 63; i < tasks.size(); ++i) {
        EXPECT_EQ(queue.PopOldest(), &tasks[i]);
    }
    EXPECT_EQ(queue.PopOldest(), nullptr);
}

TEST(WorkPermits, TakesOnlyReleasedPermits) {
    TWorkPermits permits;
    EXPECT_FALSE(permits.TryAcquire());
    permits.Release(2);
    EXPECT_TRUE(permits.TryAcquire());
    permits.Acquire();
    EXPECT_FALSE(permits.TryAcquire());
}

TEST(WorkPermits, ReleaseWakesAsManyParkedWorkersAsPermits) {
    constexpr int workerCount = 4;
    TWorkPermits permits;
    std::atomic<int> woken = 0;
    std::vector<std::thread> workers;
    for (int i = 0; i < workerCount; ++i) {
        workers.emplace_back([&] {
            permits.Acquire();
            woken.fetch_add(1, std::memory_order_relaxed);
        });
    }
    auto expectWoken = [&](int count) {
        while (woken.load(std::memory_order_relaxed) < count) {
            std::this_thread::yield();
        }
        // A worker woken without a permit of its own would show up within this time.
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
        EXPECT_EQ(woken.load(std::memory_order_relaxed), count);
    };
    // Long enough for the workers to park, so Release has to wake them.
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    EXPECT_EQ(woken.load(std::memory_order_relaxed), 0);
    permits.Release();
    expectWoken(1);
    permits.Release(2);
    expectWoken(3);
    permits.Release(workerCount - 3);
    for (auto& worker : workers) {
        worker.join();
    }
    EXPECT_EQ(woken.load(std::memory_order_relaxed), workerCount);
    EXPECT_FALSE(permits.TryAcquire());
}

#if defined(__linux__)
// Two permits at a time for 64 parked workers. On a single CPU those that woke without a permit would run
// and park again before the next two come, and the process would switch more than a thousand times.
TEST(WorkPermits, ReleaseLetsTheOtherWorkersSleep) {
    constexpr int workerCount = 64;
    cpu_set_t cpus;
    ASSERT_EQ(sched_getaffinity(0, sizeof(cpus), &cpus), 0);
    cpu_set_t one;
    CPU_ZERO(&one);
    CPU_SET(sched_getcpu(), &one);
    ASSERT_EQ(sched_setaffinity(0, sizeof(one), &one), 0);
    const auto switches = [] {
        rusage usage{};
        getrusage(RUSAGE_SELF, &usage);
        return usage.ru_nvcsw;
    };
    const auto before = switches();
    TWorkPermits permits;
    std::atomic<int> taken = 0;
    std::vector<std::thread> workers;
    for (int i = 0; i < workerCount; ++i) {
        workers.emplace_back([&] {
            permits.Acquire();
            ++taken;
        });
    }
    for (int released = 2; released <= workerCount; released += 2) {
        permits.Release(2);
        while (taken < released) {
            std::this_thread::yield();
        }
    }
    for (auto& worker : workers) {
        worker.join();
    }
    EXPECT_LT(switches() - before, 6 * workerCount);
    ASSERT_EQ(sched_setaffinity(0, sizeof(cpus), &cpus), 0);
}
#endif

TEST(WorkPermits, NeverLosesAPermit) {
    constexpr int producerCount = 4;
    constexpr int consumerCount = 4;
    constexpr int permitsPerProducer = 20000;
    TWorkPermits permits;
    std::atomic<int> taken = 0;
    std::vector<std::thread> threads;
    for (int i = 0; i < consumerCount; ++i) {
        threads.emplace_back([&] {
            for (int j = 0; j < producerCount * permitsPerProducer / consumerCount; ++j) {
                permits.Acquire();
                taken.fetch_add(1, std::memory_order_relaxed);
            }
        });
    }
    for (int i = 0; i < producerCount; ++i) {
        threads.emplace_back([&] {
            for (int j = 0; j < permitsPerProducer; ++j) {
                permits.Release();
            }
        });
    }
    for (auto& thread : threads) {
        thread.join();
    }
    EXPECT_EQ(taken.load(std::memory_order_relaxed), producerCount * permitsPerProducer);
    EXPECT_FALSE(permits.TryAcquire());
}

} // namespace

int main(int argc, char** argv) {
    testing::InitGoogleTest(&argc, argv);
    return RUN_ALL_TESTS();
}
