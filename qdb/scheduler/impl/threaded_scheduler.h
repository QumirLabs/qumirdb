#pragma once

#include <qdb/kernel/execution_context.h>
#include <qdb/scheduler/graph.h>
#include <qdb/scheduler/impl/worker_pool.h>
#include <qdb/scheduler/utils/mpmc.h>
#include <qdb/scheduler/utils/work_permits.h>
#include <qdb/scheduler/utils/worker_queue.h>

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

namespace NQdb {
namespace NScheduler {

class IThreadedScheduler {
public:
    virtual ~IThreadedScheduler() = default;

    // An event from outside the graph: it also wakes a WAITING task.
    virtual void Schedule(TTaskNode* task) = 0;
};

// Runs a graph on `workerCount` threads of a pool that outlives it.
//
// The worker that made a batch also reads it, while the batch is still in the cache of its core:
//
// | The task is ready because                                | Queue                |
// |---------------------------------------------------------|----------------------|
// | it got rows over a one-to-one connection                | of the worker        |
// | it got room in its output                               | of the worker        |
// | it has more to do after its run                         | of the worker        |
// | it got rows over another connection (gather, broadcast) | shared               |
// | another worker gave it rows or room while it ran        | shared               |
// | it starts, or a task that it depends on has finished    | shared               |
// | an event from outside has come                          | shared               |
//
// A worker takes its newest task if that reads rows, then the oldest shared one, then its newest, then the oldest
// of another worker. Details: docs/arch/scheduler_runtime.md, Ready queues.
class TThreadedScheduler : public IThreadedScheduler {
public:
    // How often a worker lets a task go first that has waited long in one of the queues.
    static constexpr std::chrono::nanoseconds TimeSlice = std::chrono::milliseconds(100);

    TThreadedScheduler(
        TSealedTaskGraph graph,
        TWorkerPool& workers,
        size_t workerCount,
        EMemoryAllocator allocator = EMemoryAllocator::System,
        std::chrono::nanoseconds timeSlice = TimeSlice);
    // Stops and waits for a run that was started, so no worker outlives the graph.
    ~TThreadedScheduler() override;

    // Start() and Wait().
    std::expected<void, NQumir::TError> Run();
    // Hands the graph to the workers and returns at once.
    std::expected<void, NQumir::TError> Start();
    // Returns once every worker has left the graph: all roots finished, or the run failed.
    std::expected<void, NQumir::TError> Wait();
    // Makes a running Run() fail; safe from any thread.
    void Cancel();
    // Set before Start(). Called once, on the worker, when a task's exception stops the run
    // and Failure() has its error; never for a Cancel().
    void BindFailureNotifier(std::function<void()> notifier);
    // The error that stopped the run, a task's or the cancel's; none while it runs. Any thread.
    std::optional<std::string> Failure() const;
    TSchedulerRunStats Stats() const;
    void Schedule(TTaskNode* node) override;

private:
    // Queues the node if the wake makes it ready, into the shared queue without an `owner`.
    // After `true` the caller makes sure that a worker comes for it.
    bool Wake(TTaskNode* node, EWake wake, TWorkerQueue<TTaskNode>* owner);
    // `turn`: whose waiting task goes first, counted from this worker; 0: nobody's.
    // `ownFirst`: this worker's queue goes before the shared one.
    TTaskNode* PopReady(size_t worker, size_t turn, bool ownFirst);
    void Work();
    // Stores the first error, of a task or the cancel, and wakes every worker to leave.
    // False for a later one: its error is dropped.
    bool Fail(std::string error);
    void FailTask(std::string error);
    // Ends a run and returns the state it had: Reschedule or Notified asks for another run.
    ETaskState FinishRun(TTaskNode* node, ETaskState nextState = ETaskState::Idle);
    void FinishNode(TTaskNode* node, std::vector<TWakeup>& wakes);
    void ResetStats();

    TSealedTaskGraph Graph_;
    TWorkerPool& Workers_;
    TWorkerPool::TRun WorkersRun_;
    TExecutionState Execution_;
    TMPMCQueue<TTaskNode*> Ready_; // shared
    std::vector<TWorkerQueue<TTaskNode>> WorkerQueues_;
    std::atomic<size_t> Entered_ = 0;
    // One permit per ready task; idle workers sleep on it.
    TWorkPermits WorkAvailable_;
    std::atomic<size_t> UnfinishedRoots_ = 0;
    // Set with Error_, under ErrorMutex_; Work() reads it without the lock.
    std::atomic<bool> Failed_ = false;
    mutable std::mutex ErrorMutex_;
    std::string Error_;
    std::function<void()> FailureNotifier_;
    std::atomic<uint64_t> Scheduled_ = 0;
    std::atomic<uint64_t> Popped_ = 0;
    std::atomic<uint64_t> Executed_ = 0;
    std::atomic<uint64_t> NeedData_ = 0;
    std::atomic<uint64_t> BlockedOutput_ = 0;
    std::atomic<uint64_t> Ok_ = 0;
    std::atomic<uint64_t> Finished_ = 0;
    std::atomic<uint64_t> Waiting_ = 0;
    std::atomic<uint64_t> Rescheduled_ = 0;
    std::atomic<uint64_t> ReadyPushRetries_ = 0;
    std::atomic<uint64_t> EmptyReadyPolls_ = 0;
    size_t WorkerCount_;
    EMemoryAllocator Allocator_;
    std::chrono::nanoseconds TimeSlice_;
    bool HasRun_ = false;
    bool Waited_ = false;
};

} // namespace NScheduler
} // namespace NQdb
