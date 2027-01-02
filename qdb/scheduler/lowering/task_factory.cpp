#include <qdb/scheduler/lowering/task_factory.h>

#include <algorithm>
#include <chrono>

namespace NQdb::NScheduler::NLowering {

namespace {

using TEmit = NScheduler::TProcessorCode::TEmit;

// Gives `add` every row set of `inputs` with the index of its input; true once all of them
// have ended, on later calls too.
template <class TAdd>
bool ReadToEnd(std::span<const NScheduler::TInputPort> inputs, TAdd add)
{
    bool ended = true;
    for (size_t i = 0; i < inputs.size(); ++i) {
        TRowSet rowSet{};
        auto fetch = inputs[i].Fetch(rowSet);
        while (fetch == NScheduler::EFetchResult::OK) {
            add(rowSet, i);
            rowSet = {};
            fetch = inputs[i].Fetch(rowSet);
        }
        ended &= fetch == NScheduler::EFetchResult::FINISHED;
    }
    return ended;
}

} // namespace

std::shared_ptr<const NScheduler::TSourceCode> MakeSourceCode(bool watermark)
{
    auto next = [](bool windowed) {
        return [windowed](void* state, TRowSet& rowSet) {
            auto* sourceState = static_cast<TSchedulerSourceState*>(state);
            if (ReadSource(*sourceState->Source, rowSet, sourceState->Filter.get(), windowed)) {
                const bool last = rowSet.RowCount && sourceState->Source->NoRowsLeft();
                return last ? NScheduler::ETaskResult::FINISHED : NScheduler::ETaskResult::OK;
            }
            return sourceState->Source->Waiting() ? NScheduler::ETaskResult::WAITING : NScheduler::ETaskResult::FINISHED;
        };
    };
    auto bindWake = [](void* state, TSourceWake wake) {
        static_cast<TSchedulerSourceState*>(state)->Source->BindWake(std::move(wake));
    };
    auto code = std::make_shared<NScheduler::TSourceCode>(next(false), next(true), bindWake);
    if (watermark) {
        code->Watermark = [](void* state) {
            auto& scan = *static_cast<TSchedulerSourceState*>(state);
            const auto tag = scan.Source->Idle() ? TWatermark::IdleTag : TWatermark::ActiveTag;
            const auto time = scan.Source->Watermark();
            // Dated once: a watermark that the output refused keeps the time the scan reached it.
            if (tag != scan.Watermark.Tag || time != scan.Watermark.Time) {
                scan.Watermark = {.Tag = tag, .Time = time, .Reached = std::chrono::steady_clock::now()};
            }
            return scan.Watermark;
        };
        code->DroppedRows = [](void* state) {
            return static_cast<TSchedulerSourceState*>(state)->Source->DroppedRows();
        };
    }
    return code;
}

std::shared_ptr<const NScheduler::TProcessorCode> MakeForwardCode()
{
    return std::make_shared<NScheduler::TProcessorCode>(
        [](NScheduler::ITaskState&, std::span<NScheduler::TInputPort> inputs, TEmit& emit) {
            switch (inputs[0].Fetch(emit.RowSet)) {
                case NScheduler::EFetchResult::OK: return NScheduler::ETaskResult::OK;
                case NScheduler::EFetchResult::FINISHED: return NScheduler::ETaskResult::FINISHED;
                default: return NScheduler::ETaskResult::NEED_DATA;
            }
        });
}

std::shared_ptr<const NScheduler::TProcessorCode> MakeWindowSampleCode()
{
    static constexpr size_t RowsOutput = 0;
    static constexpr size_t SampleOutput = 1;
    return std::make_shared<NScheduler::TProcessorCode>(
        [](NScheduler::ITaskState& state, std::span<NScheduler::TInputPort> inputs, TEmit& emit) {
            auto* s = &static_cast<TWindowSampleState&>(state);
            if (!ReadToEnd(inputs, [&](TRowSet& rowSet, size_t) { s->Processor.Add(rowSet); })) {
                return NScheduler::ETaskResult::NEED_DATA;
            }
            // The sample goes first and its output finishes before any row is
            // sent: the splitters need every lane's sample, and the route lane
            // reads the rows only after the splitters.
            if (!s->SampleSent) {
                s->SampleSent = true;
                if (s->Processor.Sample(emit.RowSet)) {
                    emit.Output = SampleOutput;
                    return NScheduler::ETaskResult::OK;
                }
            }
            if (!s->SampleFinished) {
                s->SampleFinished = true;
                emit.Output = SampleOutput;
                emit.Finish = true;
                return NScheduler::ETaskResult::OK;
            }
            if (s->Processor.Next(emit.RowSet)) {
                emit.Output = RowsOutput;
                return NScheduler::ETaskResult::OK;
            }
            return NScheduler::ETaskResult::FINISHED;
        },
        [](NScheduler::ITaskState&) -> std::optional<size_t> {
            return 0;
        });
}

std::shared_ptr<const NScheduler::TProcessorCode> MakeWindowRouteCode()
{
    static constexpr size_t SampleInput = 0;
    static constexpr size_t RowsInput = 1;
    return std::make_shared<NScheduler::TProcessorCode>(
        [](NScheduler::ITaskState& state, std::span<NScheduler::TInputPort> inputs, TEmit& emit) {
            auto* s = &static_cast<TWindowRouteState&>(state);
            s->SampleFinished = ReadToEnd(
                inputs.subspan(SampleInput, 1), [&](TRowSet& sample, size_t) { s->Processor.AddSample(sample); });
            if (!s->SampleFinished) {
                return NScheduler::ETaskResult::NEED_DATA;
            }
            TRowSet rowSet{};
            while (s->Pending.empty() && !s->RowsFinished) {
                auto fetch = inputs[RowsInput].Fetch(rowSet);
                if (fetch == NScheduler::EFetchResult::NO_DATA) {
                    return NScheduler::ETaskResult::NEED_DATA;
                }
                if (fetch == NScheduler::EFetchResult::FINISHED) {
                    s->RowsFinished = true;
                    break;
                }
                s->Processor.Route(rowSet, s->Pending);
                std::ranges::reverse(s->Pending);
            }
            if (!s->Pending.empty()) {
                emit.Output = s->Pending.back().first;
                emit.RowSet = s->Pending.back().second;
                s->Pending.pop_back();
                return NScheduler::ETaskResult::OK;
            }
            // Every range has all rows of this lane before its carry, so the
            // range task can read its rows to the end first.
            if (s->NextRowOutput < s->Ranges) {
                emit.Output = s->NextRowOutput++;
                emit.Finish = true;
                return NScheduler::ETaskResult::OK;
            }
            while (s->NextCarry < s->Ranges) {
                const size_t range = s->NextCarry++;
                if (s->Processor.Carry(range, emit.RowSet)) {
                    emit.Output = s->Ranges + range;
                    return NScheduler::ETaskResult::OK;
                }
            }
            return NScheduler::ETaskResult::FINISHED;
        },
        [](NScheduler::ITaskState& state) -> std::optional<size_t> {
            return static_cast<TWindowRouteState&>(state).SampleFinished ? RowsInput : SampleInput;
        });
}

std::shared_ptr<const NScheduler::TProcessorCode> MakeLimitCode()
{
    return std::make_shared<NScheduler::TProcessorCode>(
        [](NScheduler::ITaskState& state, std::span<NScheduler::TInputPort> inputs, TEmit& emit) {
            auto* s = &static_cast<TLimitState&>(state);
            if (s->Processor.Finished()) {
                return NScheduler::ETaskResult::FINISHED;
            }
            TRowSet rowSet{};
            while (!s->Processor.Finished()) {
                auto fetch = inputs[0].Fetch(rowSet);
                if (fetch == NScheduler::EFetchResult::NO_DATA) {
                    return NScheduler::ETaskResult::NEED_DATA;
                }
                if (fetch == NScheduler::EFetchResult::FINISHED) {
                    return NScheduler::ETaskResult::FINISHED;
                }
                if (s->Processor.Process(rowSet, emit.RowSet)) {
                    return NScheduler::ETaskResult::OK;
                }
                rowSet = {};
            }
            return NScheduler::ETaskResult::FINISHED;
        });
}

std::shared_ptr<const NScheduler::TProcessorCode> MakeLateLookupCode()
{
    return std::make_shared<NScheduler::TProcessorCode>(
        [](NScheduler::ITaskState& state, std::span<NScheduler::TInputPort> inputs, TEmit& emit) {
            auto* s = &static_cast<TLateMaterializeState&>(state);
            if (!ReadToEnd(inputs, [&](TRowSet& rowSet, size_t) { s->Processor.Add(rowSet); })) {
                return NScheduler::ETaskResult::NEED_DATA;
            }
            return s->Processor.Next(emit.RowSet)
                ? NScheduler::ETaskResult::OK : NScheduler::ETaskResult::FINISHED;
        });
}

std::shared_ptr<const NScheduler::TProcessorCode> MakeLateMergeCode()
{
    return std::make_shared<NScheduler::TProcessorCode>(
        [](NScheduler::ITaskState& state, std::span<NScheduler::TInputPort> inputs, TEmit& emit) {
            auto& partitions = static_cast<TLateMaterializeMergeState&>(state).Partitions;
            if (!ReadToEnd(inputs, [&](TRowSet& partition, size_t lookup) { partitions[lookup] = partition; })) {
                return NScheduler::ETaskResult::NEED_DATA;
            }
            // The lookups found no rows, or the merged ones are out.
            if (std::ranges::all_of(partitions, [](const TRowSet& partition) { return partition.RowCount == 0; })) {
                return NScheduler::ETaskResult::FINISHED;
            }
            MergeLateMaterializedColumns(partitions, emit.RowSet);
            partitions.clear();
            return NScheduler::ETaskResult::OK;
        });
}

std::shared_ptr<const NScheduler::TProcessorCode> MakeMergeCode()
{
    return std::make_shared<NScheduler::TProcessorCode>(
        [](NScheduler::ITaskState& state, std::span<NScheduler::TInputPort> inputs, TEmit& emit) {
            auto* s = &static_cast<TMergeState&>(state);
            if (!ReadToEnd(inputs, [&](TRowSet& batch, size_t run) { s->Processor.Add(batch, run); })) {
                return NScheduler::ETaskResult::NEED_DATA;
            }
            return s->Processor.Next(emit.RowSet)
                ? NScheduler::ETaskResult::OK : NScheduler::ETaskResult::FINISHED;
        });
}

} // namespace NQdb::NScheduler::NLowering
