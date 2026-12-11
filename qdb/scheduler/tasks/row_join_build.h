#pragma once

#include <qdb/exec/row_join_exec.h>
#include <qdb/scheduler/port.h>
#include <qdb/scheduler/task.h>

namespace NQdb {
namespace NScheduler {

// Builds the row join table that every probe lane of a join reads: adds each
// batch of its input, seals the table, then finishes its output, a broadcast
// without rows that publishes the table to the probe tasks. They read it in
// this process: TPartitioner gives the probe lanes of another one a replica.
class TRowJoinBuildTask final : public ITask {
public:
    TRowJoinBuildTask(TRowJoinTablePtr table, TInputPort input, TOutputPort publish);

    ETaskResult Execute() override;
    void ConfigureInstrumentation(TTaskInstrumentationSetup& setup) override;
    bool RebindPort(const TPortRebind& rebind) override;

private:
    TRowJoinTablePtr Table_;
    TInputPort Input_;
    TOutputPort Publish_;
    bool Finished_ = false;
};

} // namespace NScheduler
} // namespace NQdb
