#include <qdb/scheduler/tasks/row_join_build.h>

#include <qdb/scheduler/instrumentation/task.h>

#include <utility>

namespace NQdb {
namespace NScheduler {

TRowJoinBuildTask::TRowJoinBuildTask(TRowJoinTablePtr table, TInputPort input, TOutputPort publish)
    : Table_(std::move(table))
    , Input_(input)
    , Publish_(publish)
{}

ETaskResult TRowJoinBuildTask::Execute() {
    if (Finished_) {
        return ETaskResult::FINISHED;
    }
    while (true) {
        TRowSet rowSet{};
        const auto fetch = Input_.Fetch(rowSet);
        if (fetch == EFetchResult::NO_DATA) {
            return ETaskResult::NEED_DATA;
        }
        if (fetch == EFetchResult::FINISHED) {
            Table_->Seal();
            Finished_ = true;
            Publish_.Finish();
            return ETaskResult::FINISHED;
        }
        Table_->Add(rowSet);
    }
}

void TRowJoinBuildTask::ConfigureInstrumentation(TTaskInstrumentationSetup& setup) {
    setup.Input(Input_);
    setup.Output(Publish_);
    Table_->SetInstrumentation(&setup.Counters(), 0);
}

bool TRowJoinBuildTask::RebindPort(const TPortRebind& rebind) {
    return rebind.Apply(Input_) || rebind.Apply(Publish_);
}

} // namespace NScheduler
} // namespace NQdb
