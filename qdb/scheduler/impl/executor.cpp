#include <qdb/scheduler/impl/executor.h>

#include <qdb/scheduler/impl/single_threaded_scheduler.h>
#include <qdb/scheduler/impl/threaded_scheduler.h>

#include <algorithm>
#include <utility>

namespace NQdb {
namespace NScheduler {
TSchedulerExecutor::TSchedulerExecutor(TSealedTaskGraph graph, TSettings settings, TWorkerPool& workers)
    : Graph_(graph)
    , Settings_(settings)
    , Workers_(workers)
{}

std::expected<void, NQumir::TError> TSchedulerExecutor::Run(std::stop_token stop) {
    if (Settings_.Scheduler.Mode == EExecutionMode::SingleThreadedScheduler) {
        TSingleThreadedScheduler scheduler(Graph_, Settings_.Scheduler.MemoryAllocator);
        const std::stop_callback cancel(stop, [&scheduler] {
            scheduler.Cancel();
        });
        auto result = scheduler.Run();
        Stats_ = scheduler.Stats();
        return result;
    }

    if (Settings_.Scheduler.Mode == EExecutionMode::ThreadedScheduler) {
        TThreadedScheduler scheduler(
            Graph_,
            Workers_,
            std::max<size_t>(Settings_.Scheduler.WorkerCount, 1),
            Settings_.Scheduler.MemoryAllocator);
        const std::stop_callback cancel(stop, [&scheduler] {
            scheduler.Cancel();
        });
        auto result = scheduler.Run();
        Stats_ = scheduler.Stats();
        return result;
    }

    return std::unexpected(NQumir::TError("unknown scheduler execution mode"));
}

TSchedulerRunStats TSchedulerExecutor::Stats() const {
    return Stats_;
}

} // namespace NScheduler
} // namespace NQdb
