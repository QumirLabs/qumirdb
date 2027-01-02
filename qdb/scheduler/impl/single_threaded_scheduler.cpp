#include <qdb/scheduler/instrumentation/task.h>
#include <qdb/scheduler/impl/single_threaded_scheduler.h>

#include <qdb/kernel/extent_cache.h>

#include <exception>
#include <format>
#include <optional>
#include <utility>
#include <vector>

namespace NQdb {
namespace NScheduler {
TSingleThreadedScheduler::TSingleThreadedScheduler(TSealedTaskGraph graph, EMemoryAllocator allocator)
    : Graph_(graph)
    , Execution_(graph.TaskCount())
    , Allocator_(allocator)
{}

std::expected<void, NQumir::TError> TSingleThreadedScheduler::Run() {
    if (!Graph_) {
        return std::unexpected(NQumir::TError("task graph is not sealed"));
    }
    if (HasRun_) {
        return std::unexpected(NQumir::TError("single-threaded scheduler cannot run twice"));
    }
    HasRun_ = true;

    Ready_.clear();
    Scheduled_.clear();
    Stats_ = {};
    std::optional<TKernelExtentCache> cache;
    if (Allocator_ == EMemoryAllocator::Extent) {
        cache.emplace();
    }
    TExecutionContext context{.State = &Execution_, .Allocator = Allocator_, .ExtentCache = cache ? &*cache : nullptr};
    // Every root pulls its own inputs; the run ends when all of them finish.
    size_t unfinishedRoots = 0;
    for (const auto& graph : Graph_.Graphs()) {
        unfinishedRoots += graph.size();
        for (auto* root : graph) {
            Schedule(root);
        }
    }
    const size_t roots = unfinishedRoots;
    std::vector<TWakeup> wakes;

    while (unfinishedRoots != 0 && !Ready_.empty()) {
        if (Cancelled_.load(std::memory_order_relaxed)) {
            return std::unexpected(NQumir::TError("scheduler cancelled"));
        }
        auto* node = Ready_.front();
        Ready_.pop_front();
        Scheduled_.erase(node);
        ++Stats_.Popped;
        // Abandoned while queued: no consumer needs its output.
        if (node->Retired.load(std::memory_order_acquire)) {
            continue;
        }

        node->State.store(ETaskState::Idle, std::memory_order_release);
        ETaskResult state;
        try {
            state = ExecuteTask(*node, context);
        } catch (const std::exception& e) {
            return std::unexpected(NQumir::TError(e.what()));
        } catch (...) {
            return std::unexpected(NQumir::TError("scheduler task failed with an unknown exception"));
        }
        ++Stats_.Executed;
        wakes.clear();
        if (state == ETaskResult::NEED_DATA) {
            ++Stats_.NeedData;
        } else if (state == ETaskResult::BLOCKED_OUTPUT) {
            ++Stats_.BlockedOutput;
        } else if (state == ETaskResult::FINISHED) {
            ++Stats_.Finished;
            node->State.store(ETaskState::Finished, std::memory_order_release);
            Retire(*node, wakes);
            if (IsRoot(*node)) {
                --unfinishedRoots;
            }
        } else if (state == ETaskResult::WAITING) {
            return std::unexpected(NQumir::TError("single-threaded scheduler does not support external waits"));
        } else if (state == ETaskResult::OK) {
            ++Stats_.Ok;
            Schedule(node);
        }
        CollectWakes(*node, state, wakes, wakes);
        for (const auto& wakeup : wakes) {
            Schedule(wakeup.Node);
        }
    }

    // Nothing can run, yet a root has not finished: its output is incomplete.
    if (unfinishedRoots != 0) {
        return std::unexpected(NQumir::TError(std::format(
            "single-threaded scheduler stalled with {} of {} roots unfinished", unfinishedRoots, roots)));
    }
    return {};
}

void TSingleThreadedScheduler::Cancel() {
    Cancelled_.store(true, std::memory_order_relaxed);
}

void TSingleThreadedScheduler::Schedule(TTaskNode* node) {
    // A retired node is finished or abandoned.
    if (!node || Scheduled_.contains(node)
        || node->Retired.load(std::memory_order_acquire)) {
        return;
    }
    Ready_.push_back(node);
    Scheduled_.insert(node);
    ++Stats_.Scheduled;
}

TSchedulerRunStats TSingleThreadedScheduler::Stats() const {
    return Stats_;
}

} // namespace NScheduler
} // namespace NQdb
