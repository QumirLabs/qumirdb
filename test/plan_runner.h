#pragma once

// Test-only helper: run a logical plan through the scheduler and expose the
// buffered output via a pull `Next()` interface, so tests that previously drove
// the deleted `IRuntimeNode`/`TPhysicalPlanner` pull engine keep working with a
// one-line change (`RunPlan(root[, settings])` instead of building a planner).

#include "test_types.h"
#include "test_worker_pool.h"

#include <qdb/io/io.h>
#include <qdb/kernel/annotate_type.h>
#include <qdb/kernel/finalize.h>
#include <qdb/scheduler/lowering/plan_lowerer.h>
#include <qdb/scheduler/settings/settings.h>

#include <chrono>
#include <memory>
#include <stdexcept>
#include <string_view>
#include <utility>
#include <vector>

namespace NQdb {

class TTestRuntime {
public:
    TTestRuntime(std::vector<TRowSet> rowSets, NQumir::NAst::TTypePtr outputType)
        : RowSets_(std::move(rowSets))
        , OutputType_(std::move(outputType))
    {}

    ~TTestRuntime() {
        for (size_t i = Pos_; i < RowSets_.size(); ++i) {
            if (RowSets_[i].RefCount) {
                Release(&RowSets_[i]);
            }
        }
    }

    bool Next(TRowSet& rowSet) {
        if (Pos_ >= RowSets_.size()) {
            return false;
        }
        rowSet = RowSets_[Pos_];
        RowSets_[Pos_] = {};
        ++Pos_;
        return true;
    }

    // The batches that Next has not returned yet.
    std::vector<TRowSet> TakeOutputs() {
        std::vector<TRowSet> outputs(RowSets_.begin() + Pos_, RowSets_.end());
        Pos_ = RowSets_.size();
        return outputs;
    }

    NQumir::NAst::TTypePtr OutputType() const { return OutputType_; }

private:
    std::vector<TRowSet> RowSets_;
    size_t Pos_ = 0;
    NQumir::NAst::TTypePtr OutputType_ = nullptr;
};

namespace NTestDetail {

// Buffers each output rowset (single-owner copy, as the old buffered pipeline
// did) so the test can inspect them after the scheduler finishes.
class TCollectingSink : public ISink {
public:
    void Write(const TRowSet& rowSet) override {
        auto* retained = const_cast<TRowSet*>(&rowSet);
        Retain(retained);
        auto copy = *retained;
        copy.RefCount = 1;
        RowSets.push_back(copy);
    }

    std::vector<TRowSet> RowSets;
};

} // namespace NTestDetail

struct TPlanRunTimings {
    double LowerMs = 0;
    double JitMs = 0;
    double ExecuteMs = 0;
};

// `types` is the factory the plan is built in, `annotation` the context it was planned with
// (a new TestAnnotation() when null).
inline std::unique_ptr<TTestRuntime> RunPlan(
    const TOperatorPtr& root,
    NScheduler::TSettings settings = {},
    const NKernel::TAnnotationContext* annotation = nullptr,
    std::shared_ptr<IRuntimeFilterBindingFactory> filterBindings = nullptr,
    TPlanRunTimings* timings = nullptr,
    std::shared_ptr<NQumir::NAst::TTypeFactory> types = SharedTestTypes())
{
    using TClock = std::chrono::steady_clock;
    auto started = timings ? TClock::now() : TClock::time_point{};
    auto lowered = NScheduler::LowerPlanToGraph(
        root, types, settings, nullptr, annotation ? *annotation : TestAnnotation(), std::move(filterBindings));
    auto outputType = lowered.OutputType;

    if (timings) {
        auto now = TClock::now();
        timings->LowerMs = std::chrono::duration<double, std::milli>(now - started).count();
        started = now;
        FinalizeKernels(
            lowered.Kernels, lowered.Types, lowered.Annotation, settings.Kernel.Backend, nullptr,
            settings.Jit.CacheDir);
        now = TClock::now();
        timings->JitMs = std::chrono::duration<double, std::milli>(now - started).count();
        started = now;
    }

    NTestDetail::TCollectingSink sink;
    if (auto run = NScheduler::RunPlanIntoSink(
            lowered, sink, settings, TestWorkerPool(), nullptr); !run) {
        throw std::runtime_error(run.error().what());
    }
    if (timings) {
        timings->ExecuteMs = std::chrono::duration<double, std::milli>(TClock::now() - started).count();
    }
    return std::make_unique<TTestRuntime>(
        std::move(sink.RowSets), std::move(outputType));
}

// The label of the scan whose lane `node` reads, else empty: a source task's, or the head of the
// label of a pipeline task that runs its scan first (FusedStages).
inline std::string_view ScanLaneLabel(const NScheduler::TTaskNode& node)
{
    const std::string_view label = node.DebugLabel;
    if (node.DebugKind == "source") {
        return label;
    }
    if (!node.FusedStages.empty() && node.FusedStages.front().DebugKind == "source") {
        return label.substr(0, label.find(" -> "));
    }
    return {};
}

} // namespace NQdb
