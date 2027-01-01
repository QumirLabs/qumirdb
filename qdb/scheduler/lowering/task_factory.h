#pragma once

#include <qdb/exec/late_materialize_exec.h>
#include <qdb/exec/sort_exec.h>
#include <qdb/exec/window_exec.h>
#include <qdb/scheduler/tasks/runtime_adapter.h>

#include <cstdint>
#include <memory>
#include <optional>
#include <utility>
#include <vector>

namespace NQdb::NScheduler::NLowering {

// Task state structs and code factories used by the plan lowerer.

template <class TState>
struct TProcessorTaskState : NScheduler::ITaskState {
    void ConfigureInstrumentation(TOperatorInstrumentation* instrumentation) override {
        if constexpr (requires(TState& state) { state.Processor.SetInstrumentation(instrumentation); }) {
            static_cast<TState&>(*this).Processor.SetInstrumentation(instrumentation);
        }
    }
};

// The source a source task reads; OwnedSource is set when the task owns it.
struct TSchedulerSourceState {
    ISource* Source = nullptr;
    std::unique_ptr<ISource> OwnedSource;
    // The runtime filters the scan probes as it decodes their keys, if any.
    std::shared_ptr<IScanFilter> Filter;
    // The source's last watermark, dated when the task first saw it.
    TWatermark Watermark;
};

// Source code that reads TSchedulerSourceState::Source until it ends; it waits while the source does.
// With `watermark` it reports the source's Watermark(), Idle() and DroppedRows(): only an event-time
// scan has them, so the others make no call for them.
std::shared_ptr<const NScheduler::TSourceCode> MakeSourceCode(bool watermark);

struct TLimitState : TProcessorTaskState<TLimitState> {
    TLimitState(int64_t limit, int64_t offset)
        : Processor(limit, offset)
    {}

    TLimitProcessor Processor;
};

struct TWindowSampleState : NScheduler::ITaskState {
    TWindowSampleState(TKernelCompiler::TWindowRangeDispatch kernel, uint64_t sampleRows)
        : Processor(std::move(kernel), sampleRows)
    {}

    TWindowSampleProcessor Processor;
    bool SampleSent = false;
    bool SampleFinished = false;
};

// Fan-out code for TWindowSampleState: input 0 the lane; output 0 its rows,
// output 1 its sample, finished before the rows are sent.
std::shared_ptr<const NScheduler::TProcessorCode> MakeWindowSampleCode();

struct TWindowRouteState : NScheduler::ITaskState {
    TWindowRouteState(
        TKernelCompiler::TWindowRangeDispatch kernel,
        size_t ranges,
        std::vector<TValueLayout> carryLayouts)
        : Processor(std::move(kernel), ranges, std::move(carryLayouts))
        , Ranges(ranges)
    {}

    TWindowRouteProcessor Processor;
    size_t Ranges = 0;
    bool SampleFinished = false;
    bool RowsFinished = false;
    // Routed pieces not handed out yet, in reverse.
    std::vector<std::pair<size_t, TRowSet>> Pending;
    // The next output to finish (rows) or send a carry to (carries).
    size_t NextRowOutput = 0;
    size_t NextCarry = 0;

    ~TWindowRouteState() override {
        for (auto& [range, rowSet] : Pending) {
            Release(&rowSet);
        }
    }
};

// Fan-out code for TWindowRouteState: input 0 the sorted sample, input 1 the
// lane's rows; outputs 0..ranges-1 the rows of each range, then the carries.
std::shared_ptr<const NScheduler::TProcessorCode> MakeWindowRouteCode();

struct TMergeState : TProcessorTaskState<TMergeState> {
    TMergeState(
        std::vector<TValueLayout> outputLayouts,
        std::vector<TSortKey> keys,
        std::vector<TSortColumnRef> keyColumns,
        size_t runCount)
        : Processor(
            std::move(outputLayouts),
            std::move(keys),
            std::move(keyColumns),
            runCount)
    {}

    TMergeProcessor Processor;
};

struct TLateMaterializeState : TProcessorTaskState<TLateMaterializeState> {
    TLateMaterializeState(
        std::shared_ptr<const IPhysicalRowReader> reader,
        int32_t locatorColumn)
        : Processor(std::move(reader), locatorColumn)
    {}

    TLateMaterializeProcessor Processor;
};

struct TLateMaterializeMergeState : NScheduler::ITaskState {
    explicit TLateMaterializeMergeState(size_t partitionCount)
        : Partitions(partitionCount)
        , Received(partitionCount, false)
        , Finished(partitionCount, false)
    {}

    ~TLateMaterializeMergeState() {
        for (size_t i = 0; i < Partitions.size(); ++i) {
            if (Received[i]) {
                Release(&Partitions[i]);
            }
        }
    }

    std::vector<TRowSet> Partitions;
    std::vector<bool> Received;
    std::vector<bool> Finished;
    bool Emitted = false;
};

std::shared_ptr<const NScheduler::TProcessorCode> MakeLimitCode();

// Code for TLateMaterializeState: reads every row id, then looks the rows up.
std::shared_ptr<const NScheduler::TProcessorCode> MakeLateLookupCode();

// Merge code for TLateMaterializeMergeState: joins the column slices of the
// lookups once each has produced one.
std::shared_ptr<const NScheduler::TProcessorCode> MakeLateMergeCode();

// Merge code for TMergeState: reads every sorted run, then emits the merge.
std::shared_ptr<const NScheduler::TProcessorCode> MakeMergeCode();

} // namespace NQdb::NScheduler::NLowering
