#include <qdb/scheduler/instrumentation/task.h>
#include <qdb/scheduler/impl/threaded_scheduler.h>

#include <qdb/kernel/extent_cache.h>

#include <algorithm>
#include <cassert>
#include <exception>
#include <optional>
#include <thread>
#include <utility>

namespace NQdb {
namespace NScheduler {
TThreadedScheduler::TThreadedScheduler(
    TSealedTaskGraph graph,
    TWorkerPool& workers,
    size_t workerCount,
    size_t readyQueueCapacity,
    EMemoryAllocator allocator)
    : Graph_(graph)
    , Workers_(workers)
    , Execution_(graph.TaskCount())
    , Ready_(std::max({
        readyQueueCapacity,
        graph.TaskCount(),
        size_t{2}}))
    , WorkerCount_(std::max<size_t>(workerCount, 1))
    , Allocator_(allocator)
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
    // Empty also for a moment after a failure, until its error is stored.
    if (Error_.empty()) {
        return std::nullopt;
    }
    return Error_;
}

void TThreadedScheduler::Cancel() {
    bool expected = false;
    if (Failed_.compare_exchange_strong(expected, true, std::memory_order_acq_rel)) {
        std::lock_guard lock(ErrorMutex_);
        Error_ = "scheduler cancelled";
    }
    WorkAvailable_.release(static_cast<ptrdiff_t>(WorkerCount_));
}

void TThreadedScheduler::Schedule(TTaskNode* node) {
    Wake(node, EWake::Event);
}

void TThreadedScheduler::Wake(TTaskNode* node, EWake wake) {
    // A retired node is finished or abandoned; external wakes for it are dropped too.
    if (!node || node->Retired.load(std::memory_order_acquire)) {
        return;
    }

    const bool event = wake == EWake::Event;
    auto state = node->State.load(std::memory_order_acquire);
    for (;;) {
        if (state == ETaskState::Idle || (event && state == ETaskState::Waiting)) {
            if (node->State.compare_exchange_weak(
                    state,
                    ETaskState::Queued,
                    std::memory_order_acq_rel,
                    std::memory_order_acquire)) {
                break;
            }
        } else if (state == ETaskState::Running || (event && state == ETaskState::Reschedule)) {
            if (node->State.compare_exchange_weak(
                    state,
                    event ? ETaskState::Notified : ETaskState::Reschedule,
                    std::memory_order_acq_rel,
                    std::memory_order_acquire)) {
                return;
            }
        } else if (event && (state == ETaskState::Queued || state == ETaskState::Notified)) {
            // A release RMW, not a load: the worker that takes the node or ends its run reads
            // the state from it, so that run sees the event published before this call.
            if (node->State.compare_exchange_weak(
                    state,
                    state,
                    std::memory_order_acq_rel,
                    std::memory_order_acquire)) {
                return;
            }
        } else {
            // Finished, or a neighbour's wake of a node that is queued, rescheduled, notified or waiting.
            return;
        }
    }

    while (!Ready_.TryPush(std::move(node))) {
        ReadyPushRetries_.fetch_add(1, std::memory_order_relaxed);
        std::this_thread::yield();
    }
    Scheduled_.fetch_add(1, std::memory_order_relaxed);
    // Wake one idle worker (release synchronizes with the acquiring worker, so
    // the pushed node is visible before it pops).
    WorkAvailable_.release();
}

TTaskNode* TThreadedScheduler::PopReady() {
    TTaskNode* node = nullptr;
    if (Ready_.TryPop(node)) {
        Popped_.fetch_add(1, std::memory_order_relaxed);
    } else {
        EmptyReadyPolls_.fetch_add(1, std::memory_order_relaxed);
    }
    return node;
}

void TThreadedScheduler::ScheduleInput(TTaskNode* node) {
    bool hasWantedInput = false;
    bool allFinished = true;
    for (auto* edge : node->Inbound) {
        if (!node->Task->WantsInput(*edge)) {
            continue;
        }
        hasWantedInput = true;
        if (edge->Src->State.load(std::memory_order_acquire) ==
            ETaskState::Finished)
        {
            continue;
        }
        allFinished = false;
        Wake(edge->Src, EWake::Neighbour);
    }
    if (hasWantedInput && allFinished) {
        Wake(node, EWake::Neighbour);
    }
}

void TThreadedScheduler::ScheduleOutput(TTaskNode* node, EWake wake) {
    for (auto* edge : node->Outbound) {
        if (edge->Kind == ETaskEdgeKind::Dependency) {
            if (!edge->Dst->Task->TryNotifyDependency()) {
                continue;
            }
        } else if (wake != EWake::Event && !edge->Connection->Readable(edge->SrcLane, edge->DstLane)) {
            // The consumer has fetched all of this lane: the next push wakes it.
            continue;
        }
        Wake(edge->Dst, wake);
    }
}

void TThreadedScheduler::Work() {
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
    // Brief spin on the work permit before blocking, so bursts of scheduling
    // are picked up without an OS wakeup; then park on the semaphore.
    constexpr int acquireSpin = 64;
    for (;;) {
        if (done()) {
            return;
        }
        bool gotPermit = false;
        for (int i = 0; i < acquireSpin; ++i) {
            if (WorkAvailable_.try_acquire()) {
                gotPermit = true;
                break;
            }
        }
        if (!gotPermit) {
            WorkAvailable_.acquire();
        }
        if (done()) {
            return;
        }

        // A permit means a node was enqueued; release/acquire ordering makes it
        // visible, so this pops immediately (the loop only guards a transient
        // MPMC gap or the termination wakeup).
        auto* node = PopReady();
        while (!node) {
            if (done()) {
                return;
            }
            node = PopReady();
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
            bool expected = false;
            if (Failed_.compare_exchange_strong(
                    expected, true, std::memory_order_acq_rel))
            {
                std::lock_guard lock(ErrorMutex_);
                Error_ = e.what();
            }
            WorkAvailable_.release(static_cast<ptrdiff_t>(WorkerCount_));
            return;
        } catch (...) {
            bool expected = false;
            if (Failed_.compare_exchange_strong(
                    expected, true, std::memory_order_acq_rel))
            {
                std::lock_guard lock(ErrorMutex_);
                Error_ = "scheduler task failed with an unknown exception";
            }
            WorkAvailable_.release(static_cast<ptrdiff_t>(WorkerCount_));
            return;
        }
        Executed_.fetch_add(1, std::memory_order_relaxed);
        if (result == ETaskResult::NEED_DATA) {
            NeedData_.fetch_add(1, std::memory_order_relaxed);
            auto reschedule = FinishRun(node) != ETaskState::Running;
            ScheduleInput(node);
            if (reschedule) {
                Rescheduled_.fetch_add(1, std::memory_order_relaxed);
                Wake(node, EWake::Neighbour);
            }
        } else if (result == ETaskResult::BLOCKED_OUTPUT) {
            BlockedOutput_.fetch_add(1, std::memory_order_relaxed);
            auto reschedule = FinishRun(node) != ETaskState::Running;
            ScheduleOutput(node, EWake::Neighbour);
            if (reschedule) {
                Rescheduled_.fetch_add(1, std::memory_order_relaxed);
                Wake(node, EWake::Neighbour);
            }
        } else if (result == ETaskResult::WAITING) {
            Waiting_.fetch_add(1, std::memory_order_relaxed);
            // A neighbour's wake during the run is dropped: the task waits for an event.
            if (FinishRun(node, ETaskState::Waiting) == ETaskState::Notified) {
                Rescheduled_.fetch_add(1, std::memory_order_relaxed);
                Wake(node, EWake::Event);
            }
        } else if (result == ETaskResult::FINISHED) {
            Finished_.fetch_add(1, std::memory_order_relaxed);
            FinishNode(node);
            ScheduleOutput(node, EWake::Event);
        } else if (result == ETaskResult::OK) {
            Ok_.fetch_add(1, std::memory_order_relaxed);
            FinishRun(node);
            Wake(node, EWake::Neighbour);
            ScheduleOutput(node, EWake::Neighbour);
        }
    }
}

ETaskState TThreadedScheduler::FinishRun(TTaskNode* node, ETaskState nextState) {
    auto previous = node->State.exchange(nextState, std::memory_order_acq_rel);
    assert(previous == ETaskState::Running || previous == ETaskState::Reschedule
        || previous == ETaskState::Notified);
    return previous;
}

void TThreadedScheduler::FinishNode(TTaskNode* node) {
    auto previous = node->State.exchange(ETaskState::Finished, std::memory_order_acq_rel);
    assert(previous == ETaskState::Running || previous == ETaskState::Reschedule
        || previous == ETaskState::Notified);
    // Wake the roots on an abandoned producer's dependency edges, as its finish would.
    Retire(*node, [this](TTaskNode& abandoned) {
        ScheduleOutput(&abandoned, EWake::Event);
    });
    if (IsRoot(*node) && UnfinishedRoots_.fetch_sub(1, std::memory_order_acq_rel) == 1) {
        // The last root is done: the graph's output is complete. Wake every worker
        // so they observe termination and exit instead of parking on the permit
        // while upstream branches sit unfinished (abandoned by early termination).
        WorkAvailable_.release(static_cast<ptrdiff_t>(WorkerCount_));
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
