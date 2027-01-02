#include <qdb/scheduler/instrumentation/task.h>
#include <qdb/scheduler/impl/threaded_scheduler.h>

#include <qdb/kernel/extent_cache.h>

#include <algorithm>
#include <cassert>
#include <chrono>
#include <exception>
#include <optional>
#include <thread>
#include <utility>
#include <vector>

namespace NQdb {
namespace NScheduler {

namespace {

constexpr size_t ReadyQueueMinCapacity = 1024;

// The state after a wake. A waiting task is woken by events alone.
ETaskState Woken(ETaskState state, EWake wake) {
    const bool event = wake == EWake::Event;
    switch (state) {
    case ETaskState::Fresh:
    case ETaskState::Idle:
        return ETaskState::Queued;
    case ETaskState::Waiting:
        return event ? ETaskState::Queued : ETaskState::Waiting;
    case ETaskState::Running:
    case ETaskState::Reschedule:
        return event ? ETaskState::Notified : ETaskState::Reschedule;
    case ETaskState::Queued:
    case ETaskState::Notified:
    case ETaskState::Finished:
        return state;
    }
    std::unreachable();
}

} // namespace

TThreadedScheduler::TThreadedScheduler(
    TSealedTaskGraph graph,
    TWorkerPool& workers,
    size_t workerCount,
    EMemoryAllocator allocator,
    std::chrono::nanoseconds timeSlice)
    : Graph_(graph)
    , Workers_(workers)
    , Execution_(graph.TaskCount())
    , Ready_(std::max(ReadyQueueMinCapacity, graph.TaskCount()))
    , WorkerQueues_(std::max<size_t>(workerCount, 1))
    , WorkerCount_(std::max<size_t>(workerCount, 1))
    , Allocator_(allocator)
    , TimeSlice_(timeSlice)
{}

TThreadedScheduler::~TThreadedScheduler()
{
    // After Wait the pool may be gone already: the graph cleaner frees schedulers late.
    // So only a scheduler that was never waited for touches the pool here.
    if (HasRun_ && !Waited_) {
        Cancel();
        Wait();
    }
}

std::expected<void, NQumir::TError> TThreadedScheduler::Run() {
    if (auto started = Start(); !started) {
        return started;
    }
    return Wait();
}

std::expected<void, NQumir::TError> TThreadedScheduler::Start() {
    if (!Graph_) {
        return std::unexpected(NQumir::TError("task graph is not sealed"));
    }
    if (HasRun_) {
        return std::unexpected(NQumir::TError("threaded scheduler cannot run twice"));
    }
    HasRun_ = true;

    ResetStats();
    // Every root pulls its own inputs; the run ends when all of them finish.
    size_t roots = 0;
    for (const auto& graph : Graph_.Graphs()) {
        roots += graph.size();
        for (auto* root : graph) {
            Schedule(root);
        }
    }
    UnfinishedRoots_.store(roots, std::memory_order_release);

    try {
        Workers_.Start(WorkerCount_, [this] {
            Work();
        }, WorkersRun_);
    } catch (...) {
        // The workers that did start must leave the graph before it can be freed.
        Cancel();
        Workers_.Wait(WorkersRun_);
        throw;
    }
    return {};
}

std::expected<void, NQumir::TError> TThreadedScheduler::Wait() {
    Workers_.Wait(WorkersRun_);
    Waited_ = true;
    if (Failed_.load(std::memory_order_acquire)) {
        std::lock_guard lock(ErrorMutex_);
        return std::unexpected(NQumir::TError(Error_));
    }
    return {};
}

std::optional<std::string> TThreadedScheduler::Failure() const {
    std::lock_guard lock(ErrorMutex_);
    if (!Failed_.load(std::memory_order_relaxed)) {
        return std::nullopt;
    }
    return Error_;
}

void TThreadedScheduler::BindFailureNotifier(std::function<void()> notifier) {
    FailureNotifier_ = std::move(notifier);
}

void TThreadedScheduler::Cancel() {
    Fail("scheduler cancelled");
}

bool TThreadedScheduler::Fail(std::string error) {
    bool first = false;
    {
        std::lock_guard lock(ErrorMutex_);
        if (!Failed_.load(std::memory_order_relaxed)) {
            Error_ = std::move(error);
            Failed_.store(true, std::memory_order_release);
            first = true;
        }
    }
    WorkAvailable_.Release(static_cast<int64_t>(WorkerCount_));
    return first;
}

void TThreadedScheduler::FailTask(std::string error) {
    // An exception without a message still fails the run, so its error must not be empty.
    if (error.empty()) {
        error = "scheduler task failed with an exception without a message";
    }
    if (Fail(std::move(error)) && FailureNotifier_) {
        FailureNotifier_();
    }
}

void TThreadedScheduler::Schedule(TTaskNode* node) {
    if (Wake(node, EWake::Event, nullptr)) {
        // Wake one idle worker (release synchronizes with the acquiring worker, so
        // the pushed node is visible before it pops).
        WorkAvailable_.Release();
    }
}

bool TThreadedScheduler::Wake(TTaskNode* node, EWake wake, TWorkerQueue<TTaskNode>* owner) {
    // A retired node is finished or abandoned; external wakes for it are dropped too.
    if (!node || node->Retired.load(std::memory_order_acquire)) {
        return false;
    }

    // An RMW even if the state stays: the worker that takes the node or ends its run reads the
    // state from it, so the next run sees what was pushed or published before this call. A plain
    // load could pass that push, and the wake would be lost.
    auto state = node->State.load(std::memory_order_acquire);
    while (!node->State.compare_exchange_weak(
        state, Woken(state, wake), std::memory_order_acq_rel, std::memory_order_acquire))
    {
    }
    if (state == ETaskState::Queued || Woken(state, wake) != ETaskState::Queued) {
        return false;
    }

    if (owner) {
        owner->Push(node);
    } else {
        while (!Ready_.TryPush(std::move(node))) {
            ReadyPushRetries_.fetch_add(1, std::memory_order_relaxed);
            std::this_thread::yield();
        }
    }
    Scheduled_.fetch_add(1, std::memory_order_relaxed);
    return true;
}

TTaskNode* TThreadedScheduler::PopReady(size_t worker, size_t turn, bool ownFirst) {
    const auto queue = [&](size_t i) -> TWorkerQueue<TTaskNode>& {
        return WorkerQueues_[(worker + i) % WorkerCount_];
    };
    TTaskNode* node = turn == 0 ? nullptr : queue(turn).PopWaiting();
    if (!node && ownFirst) {
        node = queue(0).PopNewest();
    }
    if (!node && !Ready_.TryPop(node)) {
        node = queue(0).PopNewest();
    }
    for (size_t i = 1; !node && i < WorkerCount_; ++i) {
        node = queue(i).PopOldest();
    }
    auto& count = node ? Popped_ : EmptyReadyPolls_;
    count.fetch_add(1, std::memory_order_relaxed);
    return node;
}

void TThreadedScheduler::Work() {
    const auto worker = Entered_.fetch_add(1, std::memory_order_relaxed);
    auto& own = WorkerQueues_[worker];
    std::optional<TKernelExtentCache> cache;
    if (Allocator_ == EMemoryAllocator::Extent) {
        cache.emplace();
    }
    TExecutionContext context{.State = &Execution_, .Allocator = Allocator_, .ExtentCache = cache ? &*cache : nullptr};
    // Terminate once every root is Finished: all output the graph needs has
    // been produced. Nodes still unfinished then feed only finished roots and
    // were abandoned by early termination (a satisfied LIMIT stops pulling,
    // leaving its producers blocked on a Finished consumer) - waiting for them to
    // finish would deadlock. External waits on abandoned branches do not delay
    // completion.
    auto done = [&] {
        return Failed_.load(std::memory_order_acquire) ||
            UnfinishedRoots_.load(std::memory_order_acquire) == 0;
    };
    // Whom the last run wakes, how many tasks this queues, and whether the worker goes on with its own queue.
    std::vector<TWakeup> producers;
    std::vector<TWakeup> consumers;
    int64_t queued = 0;
    bool ownNext = false;
    const auto wakeAll = [&](const std::vector<TWakeup>& wakes) {
        for (const auto& [neighbour, kind, alone] : wakes) {
            queued += Wake(neighbour, kind, alone ? &own : nullptr);
        }
    };
    size_t turns = 0;
    std::optional<std::chrono::steady_clock::time_point> sliceEnd;
    while (true) {
        if (done()) {
            return;
        }
        // The worker of a run keeps the permit of one task and goes on. Each of the others wakes a worker.
        if (queued == 0) {
            WorkAvailable_.Acquire();
        } else if (queued > 1) {
            WorkAvailable_.Release(queued - 1);
        }
        queued = 0;
        if (done()) {
            return;
        }

        // Now a node waits for this worker in one of the queues; release/acquire ordering
        // makes it visible. The loop guards the termination wakeup, a transient MPMC gap and
        // a look at the queues in turn while others change them.
        const auto now = std::chrono::steady_clock::now();
        // A batch goes down its pipeline to the end before the worker looks into the shared queue, as the
        // run of a task from there would drive it out of the cache.
        bool ownFirst = std::exchange(ownNext, false);
        size_t turn = 0;
        if (!sliceEnd) {
            // A slice starts with the shared queue, or runs longer than a slice would pass it by.
            sliceEnd = now + TimeSlice_;
            ownFirst = false;
        } else if (now >= *sliceEnd) {
            // The next slice starts after this run.
            sliceEnd.reset();
            turn = ++turns;
        }
        auto* node = PopReady(worker, turn, ownFirst);
        while (!node) {
            if (done()) {
                return;
            }
            node = PopReady(worker, turn, ownFirst);
        }

        // The last root may have finished while this node sat queued. Leaving it
        // unrun is safe - the graph is being torn down.
        if (done()) {
            return;
        }
        // Abandoned while queued: no consumer needs its output, so it never runs,
        // and a satisfied LIMIT stops its upstream promptly.
        if (node->Retired.load(std::memory_order_acquire)) {
            continue;
        }

        auto expected = ETaskState::Queued;
        if (!node->State.compare_exchange_strong(
                expected,
                ETaskState::Running,
                std::memory_order_acq_rel,
                std::memory_order_acquire)) {
            continue;
        }

        ETaskResult result;
        try {
            result = ExecuteTask(*node, context);
        } catch (const std::exception& e) {
            FailTask(e.what());
            return;
        } catch (...) {
            FailTask("scheduler task failed with an unknown exception");
            return;
        }
        Executed_.fetch_add(1, std::memory_order_relaxed);
        producers.clear();
        consumers.clear();
        if (result == ETaskResult::FINISHED) {
            Finished_.fetch_add(1, std::memory_order_relaxed);
            FinishNode(node, producers);
        }
        // Before the end of the run, as another worker may run the node again after it.
        CollectWakes(*node, result, producers, consumers);
        // The worker takes the newest task first: the consumers of the rows just made, then the node itself,
        // which may have more rows to read, then the producers of new ones. So they are queued the other way round.
        wakeAll(producers);
        const bool parked = WorkAvailable_.AnyParked();
        if (parked) {
            // That worker gets the rows then, and the node stays on the core that has its state.
            wakeAll(consumers);
            consumers.clear();
        }
        if (result == ETaskResult::NEED_DATA || result == ETaskResult::BLOCKED_OUTPUT) {
            auto& count = result == ETaskResult::NEED_DATA ? NeedData_ : BlockedOutput_;
            count.fetch_add(1, std::memory_order_relaxed);
            if (FinishRun(node) != ETaskState::Running) {
                Rescheduled_.fetch_add(1, std::memory_order_relaxed);
                // Another worker has brought it rows or room meanwhile.
                queued += Wake(node, EWake::Neighbour, nullptr);
            }
        } else if (result == ETaskResult::WAITING) {
            Waiting_.fetch_add(1, std::memory_order_relaxed);
            // A neighbour's wake during the run is dropped: the task waits for an event.
            if (FinishRun(node, ETaskState::Waiting) == ETaskState::Notified) {
                Rescheduled_.fetch_add(1, std::memory_order_relaxed);
                queued += Wake(node, EWake::Event, nullptr);
            }
        } else if (result == ETaskResult::OK) {
            Ok_.fetch_add(1, std::memory_order_relaxed);
            FinishRun(node);
            queued += Wake(node, EWake::Neighbour, &own);
        }
        wakeAll(consumers);
        // A task that reads rows goes before the shared queue, a leaf, which makes new ones, after it. But beside
        // a parked worker, which finds the consumers in the shared queue too, this one goes on with the node.
        const auto* newest = own.Newest();
        ownNext = parked || (newest && !IsLeaf(*newest));
    }
}

ETaskState TThreadedScheduler::FinishRun(TTaskNode* node, ETaskState nextState) {
    auto previous = node->State.exchange(nextState, std::memory_order_acq_rel);
    assert(previous == ETaskState::Running || previous == ETaskState::Reschedule
        || previous == ETaskState::Notified);
    return previous;
}

void TThreadedScheduler::FinishNode(TTaskNode* node, std::vector<TWakeup>& wakes) {
    auto previous = node->State.exchange(ETaskState::Finished, std::memory_order_acq_rel);
    assert(previous == ETaskState::Running || previous == ETaskState::Reschedule
        || previous == ETaskState::Notified);
    Retire(*node, wakes);
    if (IsRoot(*node) && UnfinishedRoots_.fetch_sub(1, std::memory_order_acq_rel) == 1) {
        // The last root is done: the graph's output is complete. Wake every worker
        // so they observe termination and exit instead of parking on the permit
        // while upstream branches sit unfinished (abandoned by early termination).
        WorkAvailable_.Release(static_cast<int64_t>(WorkerCount_));
    }
}

void TThreadedScheduler::ResetStats() {
    Scheduled_.store(0, std::memory_order_relaxed);
    Popped_.store(0, std::memory_order_relaxed);
    Executed_.store(0, std::memory_order_relaxed);
    NeedData_.store(0, std::memory_order_relaxed);
    BlockedOutput_.store(0, std::memory_order_relaxed);
    Ok_.store(0, std::memory_order_relaxed);
    Finished_.store(0, std::memory_order_relaxed);
    Waiting_.store(0, std::memory_order_relaxed);
    Rescheduled_.store(0, std::memory_order_relaxed);
    ReadyPushRetries_.store(0, std::memory_order_relaxed);
    EmptyReadyPolls_.store(0, std::memory_order_relaxed);
}

TSchedulerRunStats TThreadedScheduler::Stats() const {
    return TSchedulerRunStats{
        .Scheduled = Scheduled_.load(std::memory_order_relaxed),
        .Popped = Popped_.load(std::memory_order_relaxed),
        .Executed = Executed_.load(std::memory_order_relaxed),
        .NeedData = NeedData_.load(std::memory_order_relaxed),
        .BlockedOutput = BlockedOutput_.load(std::memory_order_relaxed),
        .Ok = Ok_.load(std::memory_order_relaxed),
        .Finished = Finished_.load(std::memory_order_relaxed),
        .Waiting = Waiting_.load(std::memory_order_relaxed),
        .Rescheduled = Rescheduled_.load(std::memory_order_relaxed),
        .ReadyPushRetries = ReadyPushRetries_.load(std::memory_order_relaxed),
        .EmptyReadyPolls = EmptyReadyPolls_.load(std::memory_order_relaxed),
    };
}

} // namespace NScheduler
} // namespace NQdb
