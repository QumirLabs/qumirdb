#pragma once

#include <qdb/scheduler/graph.h>
#include <qdb/scheduler/impl/worker_pool.h>
#include <qdb/scheduler/settings/settings.h>

#include <stop_token>
#include <string>

namespace NQdb {
namespace NScheduler {

// Runs the serializable part (sealed graph, kernels) with a dynamic part, the
// scheduler and its task heaps, that lives only inside Run(). Task and connection
// destructors run after it, so they must not free task-heap blocks.
class TSchedulerExecutor {
public:
    // Gets only the static graph part, the sealed graph. The other static part, the
    // kernels, is TLoweredPlan::Kernels: FinalizeKernels compiles it into the kernel
    // slots the tasks share before Run(). The threaded scheduler takes its workers from `workers`.
    TSchedulerExecutor(TSealedTaskGraph graph, TSettings settings, TWorkerPool& workers);

    // A stop request on `stop` cancels the run, as the scheduler's Cancel() does.
    std::expected<void, NQumir::TError> Run(std::stop_token stop = {});
    TSchedulerRunStats Stats() const;

private:
    TSealedTaskGraph Graph_;
    TSettings Settings_;
    TWorkerPool& Workers_;
    TSchedulerRunStats Stats_;
};

} // namespace NScheduler
} // namespace NQdb
