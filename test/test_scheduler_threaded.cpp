#include <gtest/gtest.h>

#include "expected_result.h"
#include "test_worker_pool.h"

#include <qdb/io/rowset.h>
#include <qdb/scheduler/channel.h>
#include <qdb/scheduler/connection.h>
#include <qdb/scheduler/connections/local.h>
#include <qdb/scheduler/graph.h>
#include <qdb/scheduler/impl/single_threaded_scheduler.h>
#include <qdb/scheduler/impl/threaded_scheduler.h>
#include <qdb/scheduler/port.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <initializer_list>
#include <latch>
#include <memory>
#include <mutex>
#include <set>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

using namespace NQdb::NScheduler;
using NQdb::ErrorOf;
using NQdb::Succeeded;
using NQdb::Unwrap;

namespace {

class TRepeatTask : public ITask {
public:
    explicit TRepeatTask(int repeats)
        : Remaining_(repeats)
    {}

    ETaskResult Execute() override {
        ++Calls_;
        if (Remaining_ > 0) {
            --Remaining_;
            return ETaskResult::OK;
        }
        return ETaskResult::FINISHED;
    }

    int Calls() const {
        return Calls_;
    }

private:
    int Remaining_;
    int Calls_ = 0;
};

class TStressSourceTask : public ITask {
public:
    explicit TStressSourceTask(int total)
        : Total_(total)
    {}

    ETaskResult Execute() override {
        auto produced = Produced.load(std::memory_order_relaxed);
        if (produced < Total_) {
            Produced.store(produced + 1, std::memory_order_release);
            return ETaskResult::OK;
        }
        Finished.store(true, std::memory_order_release);
        return ETaskResult::FINISHED;
    }

    std::atomic<int> Produced = 0;
    std::atomic<bool> Finished = false;

private:
    int Total_;
};

class TStressSinkTask : public ITask {
public:
    TStressSinkTask(TStressSourceTask& source, int total)
        : Source_(source)
        , Total_(total)
    {}

    ETaskResult Execute() override {
        auto produced = Source_.Produced.load(std::memory_order_acquire);
        if (Consumed_ < produced) {
            ++Consumed_;
            return ETaskResult::OK;
        }
        if (
            Source_.Finished.load(std::memory_order_acquire) &&
            Consumed_ == Total_)
        {
            return ETaskResult::FINISHED;
        }
        return ETaskResult::NEED_DATA;
    }

    int Consumed() const {
        return Consumed_;
    }

private:
    TStressSourceTask& Source_;
    int Total_;
    int Consumed_ = 0;
};

class TGuardedTask : public ITask {
public:
    explicit TGuardedTask(int repeats)
        : Remaining_(repeats)
    {}

    ETaskResult Execute() override {
        if (Running_.exchange(true, std::memory_order_acq_rel)) {
            Violations.fetch_add(1, std::memory_order_relaxed);
        }
        std::this_thread::yield();

        ETaskResult result = ETaskResult::FINISHED;
        if (Remaining_.fetch_sub(1, std::memory_order_acq_rel) > 0) {
            result = ETaskResult::OK;
        }

        Running_.store(false, std::memory_order_release);
        return result;
    }

    std::atomic<int> Violations = 0;

private:
    std::atomic<int> Remaining_;
    std::atomic<bool> Running_ = false;
};

class TFinishTask : public ITask {
public:
    ETaskResult Execute() override {
        return ETaskResult::FINISHED;
    }
};

class TThrowTask : public ITask {
public:
    ETaskResult Execute() override {
        throw std::runtime_error("expected task failure");
    }
};

class TManyInputSinkTask : public ITask {
public:
    ETaskResult Execute() override {
        if (!Requested_) {
            Requested_ = true;
            return ETaskResult::NEED_DATA;
        }
        return ETaskResult::FINISHED;
    }

private:
    bool Requested_ = false;
};

std::unique_ptr<TTaskGraph> MakeRepeatGraph(TRepeatTask*& task, int repeats) {
    auto graph = std::make_unique<TTaskGraph>();
    auto repeat = std::make_unique<TRepeatTask>(repeats);
    task = repeat.get();
    graph->AddOwnedNode(std::move(repeat));
    EXPECT_TRUE(graph->Seal());
    return graph;
}

class TSelfWakeTask : public ITask {
public:
    ETaskResult Execute() override {
        if (++Calls == 1) {
            for (int i = 0; i < 100; ++i) {
                Channel->Notify(Node);
            }
            return ETaskResult::WAITING;
        }
        return ETaskResult::FINISHED;
    }

    TSchedulerChannel* Channel = nullptr;
    TTaskNode* Node = nullptr;
    int Calls = 0;
};

class TExternalTask : public ITask {
public:
    ETaskResult Execute() override {
        ++Calls;
        return Ready.load(std::memory_order_acquire) ? ETaskResult::FINISHED : ETaskResult::WAITING;
    }

    std::atomic<bool> Ready = false;
    int Calls = 0;
};

class THeldExternalTask : public ITask {
public:
    ETaskResult Execute() override {
        if (Running_.exchange(true, std::memory_order_acq_rel)) {
            Violations.fetch_add(1, std::memory_order_relaxed);
        }
        const bool first = ++Calls == 1;
        if (first) {
            Entered.count_down();
            Return.wait();
        }
        Running_.store(false, std::memory_order_release);
        return first ? ETaskResult::WAITING : ETaskResult::FINISHED;
    }

    std::latch Entered{1};
    std::latch Return{1};
    int Calls = 0;
    std::atomic<int> Violations = 0;

private:
    std::atomic<bool> Running_ = false;
};

TEST(SchedulerExternal, WakeDuringExecuteIsRetained) {
    for (size_t workers : {1, 4}) {
        SCOPED_TRACE(workers);
        TSelfWakeTask task;
        TTaskGraph graph;
        auto& node = graph.AddNode(task);
        const auto sealed = Unwrap(graph.Seal());
        TThreadedScheduler scheduler(sealed, NQdb::TestWorkerPool(), workers);
        TSchedulerChannel channel(scheduler);
        task.Channel = &channel;
        task.Node = &node;
        EXPECT_TRUE(Succeeded(scheduler.Run()));
        EXPECT_EQ(task.Calls, 2);
        EXPECT_EQ(scheduler.Stats().Executed, 2);
        EXPECT_EQ(scheduler.Stats().Waiting, 1);
    }
}

void CheckWakeAfterWaiting(TThreadedScheduler& scheduler, TTaskNode& node, TExternalTask& task) {
    std::expected<void, NQumir::TError> result;
    std::atomic<bool> returned = false;
    TSchedulerChannel channel(scheduler);
    std::thread runner([&] {
        result = scheduler.Run();
        returned.store(true, std::memory_order_release);
    });
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (node.State.load(std::memory_order_acquire) != ETaskState::Waiting
        && !returned.load(std::memory_order_acquire)
        && std::chrono::steady_clock::now() < deadline)
    {
        std::this_thread::yield();
    }
    EXPECT_EQ(node.State.load(std::memory_order_acquire), ETaskState::Waiting);
    EXPECT_FALSE(returned.load(std::memory_order_acquire));
    task.Ready.store(true, std::memory_order_release);
    channel.Notify(&node);
    runner.join();
    EXPECT_TRUE(Succeeded(result));
    EXPECT_EQ(task.Calls, 2);
    EXPECT_EQ(scheduler.Stats().Waiting, 1);
}

TEST(SchedulerExternal, EmptyReadyQueueWaitsForExternalCompletion) {
    for (size_t workers : {1, 4}) {
        SCOPED_TRACE(workers);
        TTaskGraph graph;
        TExternalTask task;
        auto& node = graph.AddNode(task);
        const auto sealed = Unwrap(graph.Seal());
        TThreadedScheduler scheduler(sealed, NQdb::TestWorkerPool(), workers);
        CheckWakeAfterWaiting(scheduler, node, task);
    }
}

void CheckConcurrentWakes(TThreadedScheduler& scheduler, TTaskNode& node, THeldExternalTask& task) {
    std::expected<void, NQumir::TError> result;
    TSchedulerChannel channel(scheduler);
    std::thread runner([&] { result = scheduler.Run(); });
    task.Entered.wait();
    std::vector<std::thread> producers;
    for (int i = 0; i < 4; ++i) {
        producers.emplace_back([&] {
            for (int j = 0; j < 1000; ++j) {
                channel.Notify(&node);
            }
        });
    }
    for (auto& producer : producers) {
        producer.join();
    }
    task.Return.count_down();
    runner.join();
    EXPECT_TRUE(Succeeded(result));
    EXPECT_EQ(task.Calls, 2);
    EXPECT_EQ(task.Violations.load(std::memory_order_relaxed), 0);
    EXPECT_EQ(scheduler.Stats().Waiting, 1);
}

TEST(SchedulerExternal, ConcurrentDuplicateWakesDoNotExecuteTaskConcurrently) {
    for (size_t workers : {1, 4}) {
        SCOPED_TRACE(workers);
        TTaskGraph graph;
        THeldExternalTask task;
        auto& node = graph.AddNode(task);
        const auto sealed = Unwrap(graph.Seal());
        TThreadedScheduler scheduler(sealed, NQdb::TestWorkerPool(), workers);
        CheckConcurrentWakes(scheduler, node, task);
    }
}

TEST(SchedulerExternal, FinishedTaskIgnoresExternalWakes) {
    TFinishTask task;
    TTaskGraph graph;
    auto& node = graph.AddNode(task);
    const auto sealed = Unwrap(graph.Seal());
    TThreadedScheduler scheduler(sealed, NQdb::TestWorkerPool(), 2);
    TSchedulerChannel channel(scheduler);
    ASSERT_TRUE(Succeeded(scheduler.Run()));
    const auto scheduled = scheduler.Stats().Scheduled;
    channel.Notify(&node);
    channel.Notify(nullptr);
    EXPECT_EQ(scheduler.Stats().Scheduled, scheduled);
}

void CheckEarlyCompletion(TThreadedScheduler& scheduler, TTaskNode& source, TTaskNode& root) {
    std::expected<void, NQumir::TError> result;
    std::thread runner([&] { result = scheduler.Run(); });
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (source.State.load(std::memory_order_acquire) != ETaskState::Waiting
        && std::chrono::steady_clock::now() < deadline)
    {
        std::this_thread::yield();
    }
    EXPECT_EQ(source.State.load(std::memory_order_acquire), ETaskState::Waiting);
    TSchedulerChannel channel(scheduler);
    channel.Notify(&root);
    runner.join();
    EXPECT_TRUE(Succeeded(result));
    EXPECT_EQ(root.State.load(std::memory_order_acquire), ETaskState::Finished);
    EXPECT_EQ(source.State.load(std::memory_order_acquire), ETaskState::Waiting);
}

TEST(SchedulerExternal, RootCompletionAbandonsExternalWaits) {
    for (size_t workers : {1, 4}) {
        SCOPED_TRACE(workers);
        TTaskGraph graph;
        TExternalTask sourceTask;
        TManyInputSinkTask sinkTask;
        auto& source = graph.AddNode(sourceTask);
        auto& root = graph.AddNode(sinkTask);
        graph.AddOwnedEdge(source, root, std::make_unique<TOneToOneConnection>());
        const auto sealed = Unwrap(graph.Seal());
        TThreadedScheduler scheduler(sealed, NQdb::TestWorkerPool(), workers);
        CheckEarlyCompletion(scheduler, source, root);
    }
}

TEST(SchedulerExternal, SingleThreadedRejectsExternalWaits) {
    TTaskGraph graph;
    TExternalTask task;
    graph.AddNode(task);
    const auto sealed = Unwrap(graph.Seal());
    TSingleThreadedScheduler scheduler(sealed);
    const std::string error = ErrorOf(scheduler.Run());
    EXPECT_EQ(error, "single-threaded scheduler does not support external waits");
}

// Cancels a run that stalls, so a lost wakeup fails the test instead of hanging it.
std::expected<void, NQumir::TError> RunOrCancel(TThreadedScheduler& scheduler) {
    std::mutex mutex;
    std::condition_variable done;
    bool returned = false;
    std::thread watchdog([&] {
        std::unique_lock lock(mutex);
        if (!done.wait_for(lock, std::chrono::seconds(30), [&] { return returned; })) {
            scheduler.Cancel();
        }
    });
    auto result = scheduler.Run();
    {
        std::lock_guard lock(mutex);
        returned = true;
    }
    done.notify_one();
    watchdog.join();
    return result;
}

NQdb::TRowSet OneRow() {
    return {.RowCount = 1, .RefCount = 1};
}

// Waits until `ready` holds, for at most five seconds.
template <class TReady>
bool SpinUntil(TReady ready) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (!ready()) {
        if (std::chrono::steady_clock::now() > deadline) {
            return false;
        }
        std::this_thread::yield();
    }
    return true;
}

// Pushes `rows` one-row batches, one per run, then finishes.
class TPushTask : public ITask {
public:
    explicit TPushTask(int rows)
        : Rows_(rows)
    {}

    ETaskResult Execute() override {
        if (Sent_ == Rows_) {
            Output.Finish();
            return ETaskResult::FINISHED;
        }
        if (!Output.Push(OneRow())) {
            return ETaskResult::BLOCKED_OUTPUT;
        }
        ++Sent_;
        return ETaskResult::OK;
    }

    TOutputPort Output;

private:
    int Rows_;
    int Sent_ = 0;
};

// Pulls its input once, then waits for Ready and an external wake before it reads it all.
class TGateTask : public ITask {
public:
    ETaskResult Execute() override {
        ++Calls;
        if (!Pulled_) {
            Pulled_ = true;
            return ETaskResult::NEED_DATA;
        }
        if (!Ready.load(std::memory_order_acquire)) {
            return ETaskResult::WAITING;
        }
        for (;;) {
            NQdb::TRowSet rowSet{};
            switch (Input.Fetch(rowSet)) {
                case EFetchResult::OK:
                    Rows += rowSet.RowCount;
                    NQdb::Release(&rowSet);
                    break;
                case EFetchResult::NO_DATA:
                    return ETaskResult::NEED_DATA;
                case EFetchResult::WATERMARK:
                    // The plain fetch throws on a watermark instead.
                    std::unreachable();
                case EFetchResult::FINISHED:
                    return ETaskResult::FINISHED;
            }
        }
    }

    TInputPort Input;
    std::atomic<bool> Ready = false;
    std::atomic<int> Calls = 0;
    int64_t Rows = 0;

private:
    bool Pulled_ = false;
};

TEST(SchedulerExternal, WaitingTaskIsNotRunForEveryPush) {
    constexpr int rows = 1000;
    for (size_t workers : {1, 4}) {
        SCOPED_TRACE(workers);
        TTaskGraph graph;
        auto& producer = graph.AddOwnedNode(std::make_unique<TPushTask>(rows));
        auto gateTask = std::make_unique<TGateTask>();
        auto& gate = *gateTask;
        auto& gateNode = graph.AddOwnedNode(std::move(gateTask));
        auto& edge = graph.AddOwnedEdge(producer, gateNode, std::make_unique<TOneToOneConnection>(rows));
        static_cast<TPushTask*>(producer.Task)->Output = {.Connection = edge.Connection};
        gate.Input = {.Connection = edge.Connection};
        const auto sealed = Unwrap(graph.Seal());
        TThreadedScheduler scheduler(sealed, NQdb::TestWorkerPool(), workers);
        TSchedulerChannel channel(scheduler);
        std::expected<void, NQumir::TError> result;
        std::thread runner([&] { result = RunOrCancel(scheduler); });
        EXPECT_TRUE(SpinUntil([&] {
            return producer.State.load() == ETaskState::Finished && gateNode.State.load() == ETaskState::Waiting;
        }));
        // The pull, a wait after the first push and one after the producer's finish.
        EXPECT_LE(gate.Calls.load(), 3);
        gate.Ready.store(true, std::memory_order_release);
        channel.Notify(&gateNode);
        runner.join();
        EXPECT_TRUE(Succeeded(result));
        EXPECT_EQ(gate.Rows, rows);
        EXPECT_LE(gate.Calls.load(), 4);
    }
}

// The consumer of TPushDuringRunTask: its second run waits until the producer
// has woken it while it runs, then returns WAITING.
class TWaitDuringPushTask : public ITask {
public:
    ETaskResult Execute() override {
        const int call = ++Calls;
        if (call == 1) {
            return ETaskResult::NEED_DATA;
        }
        if (call == 2) {
            InRun.store(true, std::memory_order_release);
            Woken = SpinUntil([&] {
                return Node->State.load() == ETaskState::Reschedule;
            });
            if (Channel) {
                Channel->Notify(Node);
                Notified = Node->State.load() == ETaskState::Notified;
            }
            return ETaskResult::WAITING;
        }
        if (!Ready.load(std::memory_order_acquire)) {
            return ETaskResult::WAITING;
        }
        for (int i = 0; i < 2; ++i) {
            NQdb::TRowSet rowSet{};
            if (Input.Fetch(rowSet) == EFetchResult::OK) {
                Rows += rowSet.RowCount;
                NQdb::Release(&rowSet);
            }
        }
        return ETaskResult::FINISHED;
    }

    TTaskNode* Node = nullptr;
    // If set, the second run also sends itself an event after the producer's wake.
    TSchedulerChannel* Channel = nullptr;
    TInputPort Input;
    std::atomic<bool> InRun = false;
    std::atomic<bool> Ready = false;
    std::atomic<int> Calls = 0;
    bool Woken = false;
    bool Notified = false;
    int64_t Rows = 0;
};

// Pushes a row, then another one while its consumer runs, then parks.
class TPushDuringRunTask : public ITask {
public:
    ETaskResult Execute() override {
        const int call = ++Calls_;
        if (call == 2 && !SpinUntil([&] { return Consumer->InRun.load(std::memory_order_acquire); })) {
            return ETaskResult::WAITING;
        }
        if (call <= 2) {
            Output.Push(OneRow());
            return ETaskResult::OK;
        }
        return ETaskResult::WAITING;
    }

    TWaitDuringPushTask* Consumer = nullptr;
    TOutputPort Output;

private:
    int Calls_ = 0;
};

TEST(SchedulerExternal, NeighbourWakeDuringARunDoesNotEndAWait) {
    for (size_t workers : {2, 4}) {
        SCOPED_TRACE(workers);
        TTaskGraph graph;
        auto producerTask = std::make_unique<TPushDuringRunTask>();
        auto consumerTask = std::make_unique<TWaitDuringPushTask>();
        auto& producer = *producerTask;
        auto& consumer = *consumerTask;
        auto& producerNode = graph.AddOwnedNode(std::move(producerTask));
        auto& consumerNode = graph.AddOwnedNode(std::move(consumerTask));
        auto& edge = graph.AddOwnedEdge(producerNode, consumerNode, std::make_unique<TOneToOneConnection>(2));
        producer.Consumer = &consumer;
        producer.Output = {.Connection = edge.Connection};
        consumer.Node = &consumerNode;
        consumer.Input = {.Connection = edge.Connection};
        const auto sealed = Unwrap(graph.Seal());
        TThreadedScheduler scheduler(sealed, NQdb::TestWorkerPool(), workers);
        TSchedulerChannel channel(scheduler);
        std::expected<void, NQumir::TError> result;
        std::thread runner([&] { result = RunOrCancel(scheduler); });
        EXPECT_TRUE(SpinUntil([&] {
            return consumer.Calls.load() == 2 && consumerNode.State.load() == ETaskState::Waiting;
        }));
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
        // The producer's wake came during the run that returned WAITING.
        EXPECT_EQ(consumer.Calls.load(), 2);
        consumer.Ready.store(true, std::memory_order_release);
        channel.Notify(&consumerNode);
        runner.join();
        EXPECT_TRUE(Succeeded(result));
        EXPECT_TRUE(consumer.Woken);
        EXPECT_EQ(consumer.Calls.load(), 3);
        EXPECT_EQ(consumer.Rows, 2);
    }
}

TEST(SchedulerExternal, EventAfterANeighbourWakeInOneRunRunsItAgain) {
    for (size_t workers : {2, 4}) {
        SCOPED_TRACE(workers);
        TTaskGraph graph;
        auto producerTask = std::make_unique<TPushDuringRunTask>();
        auto consumerTask = std::make_unique<TWaitDuringPushTask>();
        auto& producer = *producerTask;
        auto& consumer = *consumerTask;
        auto& producerNode = graph.AddOwnedNode(std::move(producerTask));
        auto& consumerNode = graph.AddOwnedNode(std::move(consumerTask));
        auto& edge = graph.AddOwnedEdge(producerNode, consumerNode, std::make_unique<TOneToOneConnection>(2));
        producer.Consumer = &consumer;
        producer.Output = {.Connection = edge.Connection};
        consumer.Node = &consumerNode;
        consumer.Input = {.Connection = edge.Connection};
        consumer.Ready.store(true, std::memory_order_release);
        const auto sealed = Unwrap(graph.Seal());
        TThreadedScheduler scheduler(sealed, NQdb::TestWorkerPool(), workers);
        TSchedulerChannel channel(scheduler);
        consumer.Channel = &channel;
        // Reschedule then Notified in the run that returns WAITING: it runs again at once.
        EXPECT_TRUE(Succeeded(RunOrCancel(scheduler)));
        EXPECT_TRUE(consumer.Woken);
        EXPECT_TRUE(consumer.Notified);
        EXPECT_EQ(consumer.Calls.load(), 3);
        EXPECT_EQ(consumer.Rows, 2);
    }
}

// Waits for Ready and an external wake, then sends one row and finishes.
class TExternalRowTask : public ITask {
public:
    ETaskResult Execute() override {
        ++Calls;
        if (!Ready.load(std::memory_order_acquire)) {
            return ETaskResult::WAITING;
        }
        if (!Output.Push(OneRow())) {
            return ETaskResult::BLOCKED_OUTPUT;
        }
        Output.Finish();
        return ETaskResult::FINISHED;
    }

    TOutputPort Output;
    std::atomic<bool> Ready = false;
    std::atomic<int> Calls = 0;
};

// Counts the rows of its input, one batch per run.
class TRowCountTask : public ITask {
public:
    ETaskResult Execute() override {
        NQdb::TRowSet rowSet{};
        switch (Input.Fetch(rowSet)) {
            case EFetchResult::OK:
                Rows += rowSet.RowCount;
                NQdb::Release(&rowSet);
                return ETaskResult::OK;
            case EFetchResult::NO_DATA:
                return ETaskResult::NEED_DATA;
            case EFetchResult::WATERMARK:
                // The plain fetch throws on a watermark instead.
                std::unreachable();
            case EFetchResult::FINISHED:
                break;
        }
        return ETaskResult::FINISHED;
    }

    TInputPort Input;
    int64_t Rows = 0;
};

TEST(SchedulerExternal, ConsumerDemandDoesNotRunAWaitingSource) {
    constexpr int rows = 1000;
    for (size_t workers : {1, 4}) {
        SCOPED_TRACE(workers);
        // The consumer gathers a waiting source and a producer, and asks both for
        // data each time its lanes are empty.
        TTaskGraph graph;
        auto& source = graph.AddOwnedNode(std::make_unique<TExternalRowTask>());
        auto& producer = graph.AddOwnedNode(std::make_unique<TPushTask>(rows));
        auto consumerTask = std::make_unique<TRowCountTask>();
        auto& consumer = *consumerTask;
        auto& consumerNode = graph.AddOwnedNode(std::move(consumerTask));
        auto& gather = graph.AddConnection(std::make_unique<TGatherConnection>(1));
        gather.Resize(2, 1);
        graph.AddEdge(source, consumerNode, gather, 0, 0);
        graph.AddEdge(producer, consumerNode, gather, 1, 0);
        auto& sourceTask = *static_cast<TExternalRowTask*>(source.Task);
        sourceTask.Output = {.Connection = &gather, .Lane = 0};
        static_cast<TPushTask*>(producer.Task)->Output = {.Connection = &gather, .Lane = 1};
        consumer.Input = {.Connection = &gather};
        const auto sealed = Unwrap(graph.Seal());
        TThreadedScheduler scheduler(sealed, NQdb::TestWorkerPool(), workers);
        TSchedulerChannel channel(scheduler);
        std::expected<void, NQumir::TError> result;
        std::thread runner([&] { result = RunOrCancel(scheduler); });
        EXPECT_TRUE(SpinUntil([&] {
            return producer.State.load() == ETaskState::Finished && source.State.load() == ETaskState::Waiting
                && consumerNode.State.load() == ETaskState::Idle;
        }));
        // The first demand; the consumer's later NEED_DATA do not run the source.
        EXPECT_EQ(sourceTask.Calls.load(), 1);
        sourceTask.Ready.store(true, std::memory_order_release);
        channel.Notify(&source);
        runner.join();
        EXPECT_TRUE(Succeeded(result));
        EXPECT_EQ(consumer.Rows, rows + 1);
        EXPECT_EQ(sourceTask.Calls.load(), 2);
    }
}

// Spends one credit per row, as a remote sink spends its window, and waits
// for an external wake when it has none.
class TCreditSinkTask : public ITask {
public:
    ETaskResult Execute() override {
        if (!HasRow_) {
            NQdb::TRowSet rowSet{};
            const auto fetch = Input.Fetch(rowSet);
            if (fetch == EFetchResult::NO_DATA) {
                return ETaskResult::NEED_DATA;
            }
            if (fetch == EFetchResult::FINISHED) {
                return ETaskResult::FINISHED;
            }
            NQdb::Release(&rowSet);
            HasRow_ = true;
        }
        auto credits = Credits.load(std::memory_order_acquire);
        do {
            if (credits == 0) {
                return ETaskResult::WAITING;
            }
        } while (!Credits.compare_exchange_weak(credits, credits - 1, std::memory_order_acq_rel));
        HasRow_ = false;
        ++Rows;
        return ETaskResult::OK;
    }

    TInputPort Input;
    std::atomic<int> Credits = 0;
    int Rows = 0;

private:
    bool HasRow_ = false;
};

TEST(SchedulerExternal, EveryCreditWakesAWaitingSink) {
    constexpr int rows = 20000;
    for (size_t workers : {1, 2, 4, 8}) {
        for (int round = 0; round < 10; ++round) {
            SCOPED_TRACE(testing::Message() << "workers " << workers << " round " << round);
            TTaskGraph graph;
            auto& producer = graph.AddOwnedNode(std::make_unique<TPushTask>(rows));
            auto sinkTask = std::make_unique<TCreditSinkTask>();
            auto& sink = *sinkTask;
            auto& sinkNode = graph.AddOwnedNode(std::move(sinkTask));
            auto& edge = graph.AddOwnedEdge(producer, sinkNode, std::make_unique<TOneToOneConnection>(2));
            static_cast<TPushTask*>(producer.Task)->Output = {.Connection = edge.Connection};
            sink.Input = {.Connection = edge.Connection};
            const auto sealed = Unwrap(graph.Seal());
            TThreadedScheduler scheduler(sealed, NQdb::TestWorkerPool(), workers);
            TSchedulerChannel channel(scheduler);
            std::expected<void, NQumir::TError> result;
            std::thread runner([&] { result = RunOrCancel(scheduler); });
            for (int i = 0; i < rows; ++i) {
                sink.Credits.fetch_add(1, std::memory_order_acq_rel);
                channel.Notify(&sinkNode);
                if (i % 16 == 0) {
                    std::this_thread::yield();
                }
            }
            runner.join();
            ASSERT_TRUE(Succeeded(result));
            EXPECT_EQ(sink.Rows, rows);
        }
    }
}

TEST(SchedulerThreaded, RunsSmallGraph) {
    constexpr int total = 100;

    auto sourceTask = std::make_unique<TStressSourceTask>(total);
    auto* sourcePtr = sourceTask.get();
    auto sinkTask = std::make_unique<TStressSinkTask>(*sourcePtr, total);
    auto* sinkPtr = sinkTask.get();

    TTaskGraph graph;
    auto& source = graph.AddOwnedNode(std::move(sourceTask));
    auto& sink = graph.AddOwnedNode(std::move(sinkTask));
    graph.AddOwnedEdge(source, sink, std::make_unique<TOneToOneConnection>());
    const auto sealed = Unwrap(graph.Seal());

    TThreadedScheduler scheduler(sealed, NQdb::TestWorkerPool(), 4);
    ASSERT_TRUE(Succeeded(scheduler.Run()));
    EXPECT_EQ(sourcePtr->Produced.load(std::memory_order_acquire), total);
    EXPECT_TRUE(sourcePtr->Finished.load(std::memory_order_acquire));
    EXPECT_EQ(sinkPtr->Consumed(), total);
}

TEST(SchedulerThreaded, OneWorkerMatchesSingleThreadedScheduler) {
    TRepeatTask* singleTask = nullptr;
    auto singleGraph = MakeRepeatGraph(singleTask, 10);
    TSingleThreadedScheduler singleScheduler(Unwrap(singleGraph->Seal()));
    ASSERT_TRUE(Succeeded(singleScheduler.Run()));

    TRepeatTask* threadedTask = nullptr;
    auto threadedGraph = MakeRepeatGraph(threadedTask, 10);
    TThreadedScheduler threadedScheduler(Unwrap(threadedGraph->Seal()), NQdb::TestWorkerPool(), 1);
    ASSERT_TRUE(Succeeded(threadedScheduler.Run()));

    EXPECT_EQ(threadedTask->Calls(), singleTask->Calls());
}

TEST(SchedulerThreaded, StressProducerConsumerWakeups) {
    constexpr int total = 2000;

    auto sourceTask = std::make_unique<TStressSourceTask>(total);
    auto* sourcePtr = sourceTask.get();
    auto sinkTask = std::make_unique<TStressSinkTask>(*sourcePtr, total);
    auto* sinkPtr = sinkTask.get();

    TTaskGraph graph;
    auto& source = graph.AddOwnedNode(std::move(sourceTask));
    auto& sink = graph.AddOwnedNode(std::move(sinkTask));
    graph.AddOwnedEdge(source, sink, std::make_unique<TOneToOneConnection>());
    const auto sealed = Unwrap(graph.Seal());

    TThreadedScheduler scheduler(sealed, NQdb::TestWorkerPool(), 4);
    ASSERT_TRUE(Succeeded(scheduler.Run()));
    EXPECT_EQ(sinkPtr->Consumed(), total);
}

TEST(SchedulerThreaded, DoesNotExecuteSameTaskConcurrently) {
    auto task = std::make_unique<TGuardedTask>(1000);
    auto* taskPtr = task.get();

    TTaskGraph graph;
    graph.AddOwnedNode(std::move(task));
    const auto sealed = Unwrap(graph.Seal());

    TThreadedScheduler scheduler(sealed, NQdb::TestWorkerPool(), 8);
    ASSERT_TRUE(Succeeded(scheduler.Run()));
    EXPECT_EQ(taskPtr->Violations.load(std::memory_order_relaxed), 0);
}

TEST(SchedulerThreaded, ReadyQueueCapacityIsAtLeastNodeCount) {
    // More tasks than the least capacity of the ready queue, 1024.
    constexpr size_t inputCount = 2048;

    TTaskGraph graph;
    std::vector<TTaskNode*> inputs;
    inputs.reserve(inputCount);
    for (size_t i = 0; i < inputCount; ++i) {
        inputs.push_back(&graph.AddOwnedNode(std::make_unique<TFinishTask>()));
    }
    auto& sink = graph.AddOwnedNode(std::make_unique<TManyInputSinkTask>());
    for (auto* input : inputs) {
        graph.AddOwnedEdge(
            *input,
            sink,
            std::make_unique<TOneToOneConnection>());
    }
    const auto sealed = Unwrap(graph.Seal());

    TThreadedScheduler scheduler(sealed, NQdb::TestWorkerPool(), 4);
    ASSERT_TRUE(Succeeded(scheduler.Run()));
}

TEST(SchedulerThreaded, CannotRunTwice) {
    TRepeatTask* task = nullptr;
    auto graph = MakeRepeatGraph(task, 1);
    TThreadedScheduler scheduler(Unwrap(graph->Seal()), NQdb::TestWorkerPool(), 2);

    ASSERT_TRUE(Succeeded(scheduler.Run()));
    EXPECT_NE(ErrorOf(scheduler.Run()).find("cannot run twice"), std::string::npos);
}

TEST(SchedulerThreaded, ReportsTaskExceptions) {
    auto run = [](bool threaded) {
        TTaskGraph graph;
        graph.AddOwnedNode(std::make_unique<TThrowTask>());
        const auto sealed = Unwrap(graph.Seal());
        const auto result = threaded
            ? TThreadedScheduler(sealed, NQdb::TestWorkerPool(), 2).Run()
            : TSingleThreadedScheduler(sealed).Run();
        EXPECT_EQ(ErrorOf(result), "expected task failure");
    };

    run(false);
    run(true);
}

TEST(SchedulerThreaded, BackToBackRunsReuseThePoolThreads) {
    TWorkerPool pool(4);
    for (int run = 0; run < 20; ++run) {
        TRepeatTask* task = nullptr;
        auto graph = MakeRepeatGraph(task, 10);
        TThreadedScheduler scheduler(Unwrap(graph->Seal()), pool, 4);
        ASSERT_TRUE(Succeeded(scheduler.Run()));
        EXPECT_EQ(pool.Threads(), 4u);
    }
}

// Finishes once every task that shares `all` runs at the same time, and then
// `hold`, if given, is released.
class TRendezvousTask : public ITask {
public:
    explicit TRendezvousTask(std::latch& all, std::latch* hold = nullptr)
        : All_(all)
        , Hold_(hold)
    {}

    ETaskResult Execute() override {
        All_.arrive_and_wait();
        if (Hold_) {
            Hold_->wait();
        }
        return ETaskResult::FINISHED;
    }

private:
    std::latch& All_;
    std::latch* Hold_;
};

// Each run's task waits for the other's, as a query on one node waits for its part on
// another: the second run starts threads of its own instead of waiting for the first's.
TEST(SchedulerThreaded, RunsThatWaitForEachOtherGetTheirOwnThreads) {
    // Two idle threads stay after the runs; the other two exit.
    TWorkerPool pool(2);
    std::latch both(2);
    std::latch hold(1);
    std::vector<std::unique_ptr<TTaskGraph>> graphs;
    std::vector<std::unique_ptr<TThreadedScheduler>> schedulers;
    for (int run = 0; run < 2; ++run) {
        auto& graph = *graphs.emplace_back(std::make_unique<TTaskGraph>());
        graph.AddOwnedNode(std::make_unique<TRendezvousTask>(both, &hold));
        schedulers.push_back(std::make_unique<TThreadedScheduler>(Unwrap(graph.Seal()), pool, 2));
        EXPECT_TRUE(schedulers.back()->Start());
    }
    // The tasks are held, so no thread has left yet.
    EXPECT_EQ(pool.Threads(), 4u);
    hold.count_down();
    for (auto& scheduler : schedulers) {
        EXPECT_TRUE(Succeeded(scheduler->Wait()));
    }
    // A thread over the idle cap leaves the pool in the step that ends its run.
    EXPECT_EQ(pool.Threads(), 2u);
}

// All jobs meet, so each gets a thread of its own; those over the idle cap exit
// one after another, each joining the one before. The pool dies right after Wait.
TEST(SchedulerThreaded, WorkerPoolJoinsEveryExitingThreadOnce) {
    for (int round = 0; round < 50; ++round) {
        std::atomic<int> done = 0;
        {
            TWorkerPool pool(1);
            TWorkerPool::TRun run;
            std::latch all(8);
            pool.Start(8, [&] {
                all.arrive_and_wait();
                done.fetch_add(1);
            }, run);
            pool.Wait(run);
            EXPECT_EQ(done.load(), 8);
        }
    }
}

// Pushes `rows` one-row batches to its outputs, each to a lane among the first
// `lanes` that a seeded generator picks, at most `burst` per run. Like a hash
// shuffle, a run that meets a full lane ends with BLOCKED_OUTPUT, maybe after
// some pushes.
class TFanOutTask : public ITask {
public:
    TFanOutTask(int rows, int burst, uint32_t seed, size_t lanes)
        : Rows_(rows)
        , Burst_(burst)
        , Seed_(seed)
        , Lanes_(lanes)
    {}

    ETaskResult Execute() override {
        ++Calls;
        for (int pushed = 0; pushed < Burst_; ++pushed) {
            if (Sent_ == Rows_) {
                for (const auto& output : Outputs) {
                    output.Finish();
                }
                return ETaskResult::FINISHED;
            }
            if (!Outputs[(Seed_ >> 16) % Lanes_].Push(NQdb::TRowSet{.RowCount = 1, .RefCount = 1})) {
                return ETaskResult::BLOCKED_OUTPUT;
            }
            ++Sent_;
            Seed_ = Seed_ * 1103515245u + 12345u;
        }
        return ETaskResult::OK;
    }

    std::vector<TOutputPort> Outputs;
    int Calls = 0;

private:
    int Rows_;
    int Burst_;
    uint32_t Seed_;
    size_t Lanes_;
    int Sent_ = 0;
};

// Counts the rows of its input, one batch per run.
class TCountTask : public ITask {
public:
    ETaskResult Execute() override {
        ++Calls;
        NQdb::TRowSet rowSet{};
        switch (Input.Fetch(rowSet)) {
            case EFetchResult::OK:
                Rows += rowSet.RowCount;
                NQdb::Release(&rowSet);
                return Rows == Limit ? ETaskResult::FINISHED : ETaskResult::OK;
            case EFetchResult::NO_DATA:
                return ETaskResult::NEED_DATA;
            case EFetchResult::WATERMARK:
                // The plain fetch throws on a watermark instead.
                std::unreachable();
            case EFetchResult::FINISHED:
                break;
        }
        return ETaskResult::FINISHED;
    }

    TInputPort Input;
    // Finishes in the run that has taken this many rows.
    int64_t Limit = -1;
    int64_t Rows = 0;
    int Calls = 0;
};

// Every producer has a lane of capacity one to every consumer, which gathers them.
struct TFanOutGraph {
    TTaskGraph Graph;
    std::vector<TCountTask*> Consumers;
};

std::unique_ptr<TFanOutGraph> MakeFanOut(size_t producers, size_t consumers, int rows, int burst, size_t lanes) {
    auto fanOut = std::make_unique<TFanOutGraph>();
    std::vector<TFanOutTask*> tasks;
    std::vector<TTaskNode*> nodes;
    for (size_t i = 0; i < producers; ++i) {
        auto task = std::make_unique<TFanOutTask>(rows, burst, static_cast<uint32_t>(i + 1), lanes);
        tasks.push_back(task.get());
        nodes.push_back(&fanOut->Graph.AddOwnedNode(std::move(task)));
    }
    for (size_t i = 0; i < consumers; ++i) {
        auto task = std::make_unique<TCountTask>();
        auto& consumer = *task;
        auto& node = fanOut->Graph.AddOwnedNode(std::move(task));
        auto& gather = fanOut->Graph.AddConnection(std::make_unique<TGatherConnection>(1));
        gather.Resize(producers, 1);
        consumer.Input = {.Connection = &gather, .Lane = 0};
        for (size_t j = 0; j < producers; ++j) {
            fanOut->Graph.AddEdge(*nodes[j], node, gather, j, 0);
            tasks[j]->Outputs.push_back({.Connection = &gather, .Lane = j});
        }
        fanOut->Consumers.push_back(&consumer);
    }
    return fanOut;
}

// Zero workers runs the single-threaded scheduler.
std::expected<void, NQumir::TError> RunGraph(
    TTaskGraph& graph, size_t workers, std::chrono::nanoseconds timeSlice = TThreadedScheduler::TimeSlice)
{
    const auto sealed = graph.Seal();
    if (!sealed) {
        return std::unexpected(sealed.error());
    }
    if (workers == 0) {
        return TSingleThreadedScheduler(*sealed).Run();
    }
    TThreadedScheduler scheduler(
        *sealed, NQdb::TestWorkerPool(), workers, NQdb::EMemoryAllocator::System, timeSlice);
    return RunOrCancel(scheduler);
}

TEST(SchedulerWakeups, FanOutDeliversEveryRow) {
    constexpr size_t producers = 3;
    constexpr size_t consumers = 4;
    constexpr int rows = 20000;
    for (size_t workers : {0, 1, 4, 8}) {
        for (int round = 0; round < 10; ++round) {
            SCOPED_TRACE(testing::Message() << "workers " << workers << " round " << round);
            auto fanOut = MakeFanOut(producers, consumers, rows, /*burst=*/3, consumers);
            ASSERT_TRUE(Succeeded(RunGraph(fanOut->Graph, workers)));
            int64_t received = 0;
            for (const auto* consumer : fanOut->Consumers) {
                received += consumer->Rows;
            }
            EXPECT_EQ(received, static_cast<int64_t>(producers) * rows);
        }
    }
}

TEST(SchedulerWakeups, PushesToOtherLanesDoNotRunAConsumer) {
    for (size_t workers : {0, 4}) {
        SCOPED_TRACE(workers);
        // The producer sends all rows to the first consumer.
        auto fanOut = MakeFanOut(/*producers=*/1, /*consumers=*/2, /*rows=*/1000, /*burst=*/1, /*lanes=*/1);
        ASSERT_TRUE(Succeeded(RunGraph(fanOut->Graph, workers)));
        EXPECT_EQ(fanOut->Consumers[0]->Rows, 1000);
        EXPECT_EQ(fanOut->Consumers[1]->Rows, 0);
        // Its first run asks for data, the last sees the finish.
        EXPECT_LE(fanOut->Consumers[1]->Calls, 3);
    }
}

// Reads its left input to the end before its right one, as a hash join reads
// its build side first. It returns NEED_DATA while its right lanes hold rows.
class TBuildThenProbeTask : public ITask {
public:
    ETaskResult Execute() override {
        ++Calls;
        NQdb::TRowSet rowSet{};
        switch ((LeftDone_ ? Right : Left).Fetch(rowSet)) {
            case EFetchResult::OK:
                Rows += rowSet.RowCount;
                NQdb::Release(&rowSet);
                return ETaskResult::OK;
            case EFetchResult::NO_DATA:
                return ETaskResult::NEED_DATA;
            case EFetchResult::WATERMARK:
                // The plain fetch throws on a watermark instead.
                std::unreachable();
            case EFetchResult::FINISHED:
                break;
        }
        return std::exchange(LeftDone_, true) ? ETaskResult::FINISHED : ETaskResult::OK;
    }

    TInputPort Left;
    TInputPort Right;
    int64_t Rows = 0;
    int Calls = 0;

private:
    bool LeftDone_ = false;
};

TEST(SchedulerWakeups, ConsumerThatSkipsAFullLaneGetsEveryRow) {
    constexpr int rows = 5000;
    for (size_t workers : {0, 1, 4, 8}) {
        for (int round = 0; round < 5; ++round) {
            SCOPED_TRACE(testing::Message() << "workers " << workers << " round " << round);
            TTaskGraph graph;
            auto consumerTask = std::make_unique<TBuildThenProbeTask>();
            auto& consumer = *consumerTask;
            auto& consumerNode = graph.AddOwnedNode(std::move(consumerTask));
            for (auto* input : {&consumer.Left, &consumer.Right}) {
                auto producerTask = std::make_unique<TFanOutTask>(rows, /*burst=*/2, /*seed=*/1, /*lanes=*/1);
                auto& producer = *producerTask;
                auto& producerNode = graph.AddOwnedNode(std::move(producerTask));
                auto& edge = graph.AddOwnedEdge(producerNode, consumerNode, std::make_unique<TOneToOneConnection>(1));
                producer.Outputs.push_back({.Connection = edge.Connection});
                *input = {.Connection = edge.Connection};
            }
            ASSERT_TRUE(Succeeded(RunGraph(graph, workers)));
            EXPECT_EQ(consumer.Rows, 2 * rows);
        }
    }
}

// Computes for `runs` runs, then sends one row to each output.
class TSlowBuildTask : public ITask {
public:
    explicit TSlowBuildTask(int runs)
        : Runs_(runs)
    {}

    ETaskResult Execute() override {
        if (Runs_-- > 0) {
            return ETaskResult::OK;
        }
        for (const auto& output : Outputs) {
            output.Push(OneRow());
            output.Finish();
        }
        return ETaskResult::FINISHED;
    }

    std::vector<TOutputPort> Outputs;

private:
    int Runs_;
};

// Circle of the model in qumirdb-lean (QumirDB/SchedulerWakes.lean). Two joins wait for one slow
// build, and each probe producer waits for room at one join while its lane to the other is empty.
// If a join woke the producer of any empty lane, and that one the join whose lane it finds full,
// the four would run in a circle until the build ends.
TEST(SchedulerWakeups, TasksThatCannotMoveDoNotRunInACircle) {
    for (size_t workers : {0, 1, 4}) {
        SCOPED_TRACE(workers);
        TTaskGraph graph;
        auto buildTask = std::make_unique<TSlowBuildTask>(/*runs=*/10000);
        auto& build = *buildTask;
        auto& buildNode = graph.AddOwnedNode(std::move(buildTask));
        TFanOutTask* probes[2];
        TTaskNode* probeNodes[2];
        for (size_t i = 0; i < 2; ++i) {
            auto probe = std::make_unique<TFanOutTask>(/*rows=*/2, /*burst=*/1, /*seed=*/1, /*lanes=*/1);
            probes[i] = probe.get();
            probeNodes[i] = &graph.AddOwnedNode(std::move(probe));
        }
        TBuildThenProbeTask* joins[2];
        for (size_t i = 0; i < 2; ++i) {
            auto join = std::make_unique<TBuildThenProbeTask>();
            joins[i] = join.get();
            auto& node = graph.AddOwnedNode(std::move(join));
            auto& left = graph.AddOwnedEdge(buildNode, node, std::make_unique<TOneToOneConnection>(1));
            build.Outputs.push_back({.Connection = left.Connection});
            joins[i]->Left = {.Connection = left.Connection};
            auto& right = graph.AddConnection(std::make_unique<TGatherConnection>(1));
            right.Resize(2, 1);
            joins[i]->Right = {.Connection = &right};
            for (size_t j = 0; j < 2; ++j) {
                graph.AddEdge(*probeNodes[j], node, right, j, 0);
                // Both rows of a producer go to its first output: producer 0 fills join 0, 1 join 1.
                auto& outputs = probes[j]->Outputs;
                outputs.insert(i == j ? outputs.begin() : outputs.end(), {.Connection = &right, .Lane = j});
            }
        }
        ASSERT_TRUE(Succeeded(RunGraph(graph, workers)));
        for (size_t i = 0; i < 2; ++i) {
            EXPECT_EQ(joins[i]->Rows, 3);
            // Exec.useful_le and Exec.empty_le of the model, for three rows from three lanes and
            // for two rows into two lanes.
            EXPECT_LE(joins[i]->Calls, 7 + 7);
            EXPECT_LE(probes[i]->Calls, 5 + 3);
        }
    }
}

// The first consumer of a broadcast never reads and finishes after `runs` runs. The second one gets all rows.
void BroadcastToOneThatNeverReads(int rows, int runs, size_t workers) {
    TTaskGraph graph;
    auto producerTask = std::make_unique<TPushTask>(rows);
    auto countTask = std::make_unique<TCountTask>();
    auto& count = *countTask;
    auto& broadcast = graph.AddConnection(std::make_unique<TBroadcastConnection>(1));
    broadcast.Resize(1, 2);
    producerTask->Output = {.Connection = &broadcast};
    count.Input = {.Connection = &broadcast, .Lane = 1};
    auto& producer = graph.AddOwnedNode(std::move(producerTask));
    graph.AddEdge(producer, graph.AddOwnedNode(std::make_unique<TRepeatTask>(runs)), broadcast, 0, 0);
    graph.AddEdge(producer, graph.AddOwnedNode(std::move(countTask)), broadcast, 0, 1);
    ASSERT_TRUE(Succeeded(RunGraph(graph, workers)));
    ASSERT_EQ(count.Rows, rows);
}

// The first consumer finishes while the producer waits for room in its lane: only the close of the
// lane can wake the producer for the other one.
TEST(SchedulerWakeups, ClosedLaneWakesTheProducerThatWaitsThere) {
    for (size_t workers : {0, 1, 4}) {
        SCOPED_TRACE(workers);
        ASSERT_NO_FATAL_FAILURE(BroadcastToOneThatNeverReads(/*rows=*/100, /*runs=*/10000, workers));
    }
}

// The first consumer finishes at about the time when the producer finds its lane full: either the
// producer sees the close at its second look, or the close sees the mark.
TEST(SchedulerWakeups, ConsumerThatClosesAFullLane) {
    for (int round = 0; round < 20000; ++round) {
        SCOPED_TRACE(testing::Message() << "round " << round);
        ASSERT_NO_FATAL_FAILURE(BroadcastToOneThatNeverReads(/*rows=*/5, /*runs=*/round % 32, /*workers=*/2));
    }
}

// The first consumer finishes in the run that empties its lane, while the producer may wait for room
// there.
TEST(SchedulerWakeups, ConsumerThatStopsEarlyWakesTheProducer) {
    constexpr int rows = 20;
    for (size_t workers : {0, 1, 4}) {
        for (int round = 0; round < 300; ++round) {
            SCOPED_TRACE(testing::Message() << "workers " << workers << " round " << round);
            TTaskGraph graph;
            auto producerTask = std::make_unique<TPushTask>(rows);
            auto& broadcast = graph.AddConnection(std::make_unique<TBroadcastConnection>(1));
            broadcast.Resize(1, 2);
            producerTask->Output = {.Connection = &broadcast};
            auto& producer = graph.AddOwnedNode(std::move(producerTask));
            TCountTask* counts[2];
            for (size_t lane = 0; lane < 2; ++lane) {
                auto count = std::make_unique<TCountTask>();
                counts[lane] = count.get();
                count->Input = {.Connection = &broadcast, .Lane = lane};
                graph.AddEdge(producer, graph.AddOwnedNode(std::move(count)), broadcast, 0, lane);
            }
            counts[0]->Limit = 1 + round % 5;
            ASSERT_TRUE(Succeeded(RunGraph(graph, workers)));
            ASSERT_EQ(counts[1]->Rows, rows);
        }
    }
}

// Runs `step`.
class TStepTask : public ITask {
public:
    explicit TStepTask(std::function<ETaskResult()> step)
        : Step_(std::move(step))
    {}

    ETaskResult Execute() override {
        return Step_();
    }

private:
    std::function<ETaskResult()> Step_;
};

// Sends a row into each lane, and the end after the last one.
ETaskResult SendRow(std::initializer_list<IConnection*> lanes, bool last) {
    for (auto* lane : lanes) {
        lane->Push(0, OneRow());
        if (last) {
            lane->Finish(0);
        }
    }
    return last ? ETaskResult::FINISHED : ETaskResult::OK;
}

// Reads a row. OK: there was one.
ETaskResult ReadRow(IConnection& lane) {
    NQdb::TRowSet rowSet{};
    const auto fetch = lane.Fetch(0, rowSet);
    if (fetch == EFetchResult::OK) {
        NQdb::Release(&rowSet);
        return ETaskResult::OK;
    }
    return fetch == EFetchResult::FINISHED ? ETaskResult::FINISHED : ETaskResult::NEED_DATA;
}

// No pause of the machine ends such a time slice, so none changes the order of the runs.
constexpr auto Endless = std::chrono::hours(1);

// The order in which one worker runs two pipelines: S with its reader R and T with its reader Q. S also
// sends its rows to G, which gathers and so belongs to nobody. S and T run twice and make two rows each time.
// Those of S fill the lane to R, which gives S room when it has read them. T has room for more at once.
std::string OrderOfTwoPipelines(std::chrono::nanoseconds timeSlice) {
    TTaskGraph graph;
    auto& firstRows = graph.AddConnection(std::make_unique<TOneToOneConnection>(/*capacity=*/2));
    auto& secondRows = graph.AddConnection(std::make_unique<TOneToOneConnection>(/*capacity=*/4));
    auto& gather = graph.AddConnection(std::make_unique<TGatherConnection>(/*capacity=*/4));
    std::string order;
    const auto send = [&](std::initializer_list<IConnection*> lanes, char name) {
        const bool last = order.contains(name);
        order += name;
        SendRow(lanes, /*last=*/false);
        const auto result = SendRow(lanes, last);
        return last || (*lanes.begin())->CanPush(0) ? result : ETaskResult::BLOCKED_OUTPUT;
    };
    const auto read = [&](IConnection& lane, char name) {
        const auto result = ReadRow(lane);
        if (result == ETaskResult::OK) {
            order += name;
        }
        return result;
    };
    TStepTask s([&] {
        return send({&firstRows, &gather}, 'S');
    });
    TStepTask r([&] {
        return read(firstRows, 'R');
    });
    TStepTask g([&] {
        return read(gather, 'G');
    });
    TStepTask t([&] {
        return send({&secondRows}, 'T');
    });
    TStepTask q([&] {
        return read(secondRows, 'Q');
    });
    auto& node = graph.AddNode(s);
    graph.AddEdge(node, graph.AddNode(r), firstRows);
    graph.AddEdge(node, graph.AddNode(g), gather);
    graph.AddEdge(graph.AddNode(t), graph.AddNode(q), secondRows);
    EXPECT_TRUE(Succeeded(RunGraph(graph, /*workers=*/1, timeSlice)));
    return order;
}

// A reader goes on while there are rows, and only then comes the shared queue, where T and G wait. The
// worker makes new rows last. S got its room from R alone, so it does not line up behind G but below T.
TEST(SchedulerQueues, WorkerGoesOnWithTheRowsItHasMade) {
    EXPECT_EQ(OrderOfTwoPipelines(Endless), "SRRTQQGGTQQSRRGG");
}

// A slice that is over at once has two runs. The first one starts with the shared queue: T, then G. The second
// one is a turn: it leaves R alone when it has just come, so Q goes, and takes it when it has waited.
TEST(SchedulerQueues, LongRunsLeaveTheSharedQueueItsPlace) {
    EXPECT_EQ(OrderOfTwoPipelines(std::chrono::nanoseconds(0)), "STQGRRTQQGSGQRRG");
}

// The source S fills the lane in its first run. The root R reads these rows before S, which gets
// its room from R alone and so belongs to the worker, makes new ones.
TEST(SchedulerQueues, RowsThatWaitGoBeforeNewOnes) {
    TTaskGraph graph;
    auto& lane = graph.AddConnection(std::make_unique<TGatherConnection>(/*capacity=*/3));
    std::string order;
    int rows = 3;
    TStepTask source([&] {
        order += 'S';
        if (order == "S") {
            while (lane.CanPush(0)) {
                lane.Push(0, OneRow());
            }
            return ETaskResult::BLOCKED_OUTPUT;
        }
        return SendRow({&lane}, --rows == 0);
    });
    TStepTask root([&] {
        const auto result = ReadRow(lane);
        if (result == ETaskResult::OK) {
            order += 'R';
        }
        return result;
    });
    graph.AddEdge(graph.AddNode(source), graph.AddNode(root), lane);
    ASSERT_TRUE(Succeeded(RunGraph(graph, /*workers=*/1, Endless)));
    EXPECT_EQ(order, "SRRRSRSRSR");
}

// R is woken from outside during its first run, so it belongs to nobody and lines up before the
// root, which gets its row later.
TEST(SchedulerQueues, TaskWokenDuringItsRunLinesUpForAnyWorker) {
    for (auto answer : {ETaskResult::NEED_DATA, ETaskResult::BLOCKED_OUTPUT, ETaskResult::WAITING}) {
        SCOPED_TRACE(static_cast<int>(answer));
        TTaskGraph graph;
        auto& lane = graph.AddConnection(std::make_unique<TGatherConnection>());
        std::function<void()> wake;
        int runs = 0;
        int runsBeforeTheRow = 0;
        TStepTask woken([&] {
            if (++runs == 1) {
                wake();
                return answer;
            }
            return ETaskResult::FINISHED;
        });
        TStepTask source([&] {
            return SendRow({&lane}, /*last=*/true);
        });
        TStepTask root([&] {
            const auto result = ReadRow(lane);
            if (result == ETaskResult::OK) {
                runsBeforeTheRow = runs;
            }
            return result;
        });
        auto& node = graph.AddNode(woken);
        graph.AddEdge(graph.AddNode(source), graph.AddNode(root), lane);
        const auto sealed = Unwrap(graph.Seal());
        TThreadedScheduler scheduler(sealed, NQdb::TestWorkerPool(), /*workers=*/1);
        TSchedulerChannel channel(scheduler);
        wake = [&] {
            channel.Notify(&node);
        };
        ASSERT_TRUE(Succeeded(RunOrCancel(scheduler)));
        EXPECT_EQ(runsBeforeTheRow, 2);
    }
}

// The root wants one row, and A sends it. B and C never have one and never end, so all three
// must start before the worker goes on with one of them.
TEST(SchedulerQueues, EveryProducerStartsBeforeOneGoesOn) {
    TTaskGraph graph;
    auto& lanes = graph.AddConnection(std::make_unique<TGatherConnection>());
    std::string order;
    TStepTask a([&] {
        order += 'A';
        return SendRow({&lanes}, /*last=*/true);
    });
    TStepTask b([&] {
        order += 'B';
        return ETaskResult::OK;
    });
    TStepTask c([&] {
        order += 'C';
        return ETaskResult::OK;
    });
    TStepTask root([&] {
        return ReadRow(lanes) == ETaskResult::OK ? ETaskResult::FINISHED : ETaskResult::NEED_DATA;
    });
    auto& node = graph.AddNode(root);
    for (auto* source : {&a, &b, &c}) {
        graph.AddEdge(graph.AddNode(*source), node, lanes);
    }
    ASSERT_TRUE(Succeeded(RunGraph(graph, /*workers=*/1)));
    EXPECT_EQ(order, "ABC");
}

// Each run queues one task: the source fills the lane, and the root empties it. So the worker that
// has started goes on with both and never wakes the others.
TEST(SchedulerQueues, OneTaskAtATimeStaysWithOneWorker) {
    TTaskGraph graph;
    auto& lane = graph.AddConnection(std::make_unique<TOneToOneConnection>(/*capacity=*/1));
    std::set<std::thread::id> workers;
    int rows = 20000;
    TStepTask source([&] {
        workers.insert(std::this_thread::get_id());
        while (lane.CanPush(0)) {
            if (SendRow({&lane}, --rows == 0) == ETaskResult::FINISHED) {
                return ETaskResult::FINISHED;
            }
        }
        return ETaskResult::BLOCKED_OUTPUT;
    });
    TStepTask root([&] {
        workers.insert(std::this_thread::get_id());
        auto result = ETaskResult::OK;
        while (result == ETaskResult::OK) {
            result = ReadRow(lane);
        }
        return result;
    });
    graph.AddEdge(graph.AddNode(source), graph.AddNode(root), lane);
    ASSERT_TRUE(Succeeded(RunGraph(graph, /*workers=*/4)));
    EXPECT_EQ(workers.size(), 1u);
}

// Every run first gives the other worker the time to fall asleep or to wake up. So it sleeps when the source
// ends its run, and it gets the row. The source stays where it is, whichever queue its reader is in.
TEST(SchedulerQueues, SourceStaysWhileAnotherWorkerSleeps) {
    for (bool gather : {false, true}) {
        SCOPED_TRACE(gather);
        TTaskGraph graph;
        auto& lane = graph.AddConnection(gather ? std::unique_ptr<IConnection>(std::make_unique<TGatherConnection>())
            : std::make_unique<TOneToOneConnection>());
        constexpr int rows = 100;
        int sent = 0;
        std::atomic<int> read = 0;
        int moves = 0;
        std::thread::id last;
        constexpr auto pause = std::chrono::microseconds(200);
        TStepTask source([&] {
            SpinUntil([&] { return read == sent; });
            std::this_thread::sleep_for(pause);
            const auto worker = std::this_thread::get_id();
            moves += std::exchange(last, worker) != worker;
            return SendRow({&lane}, ++sent == rows);
        });
        TStepTask root([&] {
            std::this_thread::sleep_for(pause);
            auto result = ReadRow(lane);
            while (result == ETaskResult::OK) {
                ++read;
                result = ReadRow(lane);
            }
            return result;
        });
        graph.AddEdge(graph.AddNode(source), graph.AddNode(root), lane);
        ASSERT_TRUE(Succeeded(RunGraph(graph, /*workers=*/2)));
        EXPECT_LT(moves, rows / 2);
    }
}

// The root does not end its run before the source has run again. So the other worker has to take the
// source, also when it is busy with a root of its own that never ends.
TEST(SchedulerQueues, AnotherWorkerTakesTheTaskBehindALongRun) {
    for (bool busy : {false, true}) {
        SCOPED_TRACE(busy);
        TTaskGraph graph;
        auto& lane = graph.AddConnection(std::make_unique<TOneToOneConnection>());
        std::atomic<int> runs = 0;
        std::atomic<bool> stop = !busy;
        bool taken = true;
        TStepTask endless([&] {
            return stop ? ETaskResult::FINISHED : ETaskResult::OK;
        });
        TStepTask source([&] {
            return SendRow({&lane}, ++runs == 2);
        });
        TStepTask root([&] {
            taken = taken && (runs == 0 || SpinUntil([&] { return runs == 2; }));
            stop = stop || runs == 2;
            return ReadRow(lane);
        });
        graph.AddNode(endless);
        graph.AddEdge(graph.AddNode(source), graph.AddNode(root), lane);
        ASSERT_TRUE(Succeeded(RunGraph(graph, /*workers=*/2)));
        EXPECT_TRUE(taken);
    }
}

} // namespace

int main(int argc, char** argv) {
    testing::InitGoogleTest(&argc, argv);
    return RUN_ALL_TESTS();
}
