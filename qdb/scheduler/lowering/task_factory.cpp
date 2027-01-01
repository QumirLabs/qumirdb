#include <qdb/scheduler/lowering/task_factory.h>

#include <algorithm>
#include <chrono>
#include <stdexcept>

namespace NQdb::NScheduler::NLowering {

namespace {

using TEmit = NScheduler::TProcessorCode::TEmit;

// Gives `add` every row set `input` has; true once the input ended, on later calls too.
template <class TAdd>
bool ReadToEnd(const NScheduler::TInputPort& input, TAdd add)
{
    for (;;) {
        TRowSet rowSet{};
        const auto fetch = input.Fetch(rowSet);
        if (fetch != NScheduler::EFetchResult::OK) {
            return fetch == NScheduler::EFetchResult::FINISHED;
        }
        add(rowSet);
    }
}

} // namespace

std::shared_ptr<const NScheduler::TSourceCode> MakeSourceCode(bool watermark)
{
    auto next = [](bool windowed) {
        return [windowed](void* state, TRowSet& rowSet) {
            auto* sourceState = static_cast<TSchedulerSourceState*>(state);
            if (ReadSource(*sourceState->Source, rowSet, sourceState->Filter.get(), windowed)) {
                return NScheduler::ETaskResult::OK;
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

std::shared_ptr<const NScheduler::TProcessorCode> MakeWindowSampleCode()
{
    static constexpr size_t RowsOutput = 0;
    static constexpr size_t SampleOutput = 1;
    return std::make_shared<NScheduler::TProcessorCode>(
        [](NScheduler::ITaskState& state, std::span<NScheduler::TInputPort> inputs, TEmit& emit) {
            auto* s = &static_cast<TWindowSampleState&>(state);
            if (!ReadToEnd(inputs[0], [&](TRowSet& rowSet) { s->Processor.Add(rowSet); })) {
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
                inputs[SampleInput], [&](TRowSet& sample) { s->Processor.AddSample(sample); });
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
            if (!ReadToEnd(inputs[0], [&](TRowSet& rowSet) { s->Processor.Add(rowSet); })) {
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
            auto* merge = &static_cast<TLateMaterializeMergeState&>(state);
            if (merge->Emitted) {
                return NScheduler::ETaskResult::FINISHED;
            }

            for (size_t i = 0; i < inputs.size(); ++i) {
                if (merge->Received[i] || merge->Finished[i]) {
                    continue;
                }
                TRowSet partition{};
                switch (inputs[i].Fetch(partition)) {
                    case NScheduler::EFetchResult::OK:
                        merge->Partitions[i] = partition;
                        merge->Received[i] = true;
                        break;
                    case NScheduler::EFetchResult::NO_DATA:
                        break;
                    case NScheduler::EFetchResult::WATERMARK:
                        // The plain fetch throws on a watermark instead.
                        throw std::logic_error(
                            "late materialize: a watermark from the plain fetch");
                    case NScheduler::EFetchResult::FINISHED:
                        merge->Finished[i] = true;
                        break;
                }
            }

            const bool allReceived = std::ranges::all_of(
                merge->Received, [](bool value) { return value; });
            if (allReceived) {
                MergeLateMaterializedColumns(merge->Partitions, emit.RowSet);
                std::ranges::fill(merge->Received, false);
                merge->Emitted = true;
                return NScheduler::ETaskResult::OK;
            }

            const bool allFinished = std::ranges::all_of(
                merge->Finished, [](bool value) { return value; });
            const bool anyReceived = std::ranges::any_of(
                merge->Received, [](bool value) { return value; });
            const bool anyFinished = std::ranges::any_of(
                merge->Finished, [](bool value) { return value; });
            if (allFinished && !anyReceived) {
                return NScheduler::ETaskResult::FINISHED;
            }
            if (anyReceived && anyFinished) {
                throw std::logic_error(
                    "late materialize: lookup partitions returned "
                    "different result counts");
            }
            return NScheduler::ETaskResult::NEED_DATA;
        });
}

std::shared_ptr<const NScheduler::TProcessorCode> MakeMergeCode()
{
    return std::make_shared<NScheduler::TProcessorCode>(
        [](NScheduler::ITaskState& state, std::span<NScheduler::TInputPort> inputs, TEmit& emit) {
            auto* s = &static_cast<TMergeState&>(state);
            bool ended = true;
            for (size_t i = 0; i < inputs.size(); ++i) {
                ended &= ReadToEnd(inputs[i], [&](TRowSet& batch) { s->Processor.Add(batch, i); });
            }
            if (!ended) {
                return NScheduler::ETaskResult::NEED_DATA;
            }
            return s->Processor.Next(emit.RowSet)
                ? NScheduler::ETaskResult::OK : NScheduler::ETaskResult::FINISHED;
        });
}

} // namespace NQdb::NScheduler::NLowering
