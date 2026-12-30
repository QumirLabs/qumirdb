#pragma once

#include <qdb/kernel/execution_context.h>
#include <qdb/scheduler/graph.h>

#include <atomic>
#include <list>
#include <string>
#include <unordered_set>

namespace NQdb {
namespace NScheduler {

class TSingleThreadedScheduler {
public:
    explicit TSingleThreadedScheduler(TSealedTaskGraph graph, EMemoryAllocator allocator = EMemoryAllocator::System);

    std::expected<void, NQumir::TError> Run();
    // Makes a running Run() fail before its next task; safe from any thread.
    void Cancel();
    TSchedulerRunStats Stats() const;

private:
    void Schedule(TTaskNode* node);
    void ScheduleInput(TTaskNode* node);
    // Wakes the consumers of a finished node, else those with something to fetch from it.
    void ScheduleOutput(TTaskNode* node, bool finished);

    TSealedTaskGraph Graph_;
    TExecutionState Execution_;
    std::list<TTaskNode*> Ready_;
    std::unordered_set<TTaskNode*> Scheduled_;
    TSchedulerRunStats Stats_;
    EMemoryAllocator Allocator_;
    std::atomic<bool> Cancelled_ = false;
    bool HasRun_ = false;
};

} // namespace NScheduler
} // namespace NQdb
