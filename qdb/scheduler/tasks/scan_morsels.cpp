#include <qdb/scheduler/tasks/scan_morsels.h>

#include <qdb/scheduler/tasks/runtime_adapter.h>

#include <algorithm>
#include <iterator>
#include <utility>

namespace NQdb::NScheduler {

void TScanMorselQueue::Add(std::vector<std::vector<int>> morsels)
{
    Morsels_.insert(
        Morsels_.end(), std::make_move_iterator(morsels.begin()), std::make_move_iterator(morsels.end()));
}

void TScanMorselQueue::AddRuntimeFilter(TScanRuntimeFilter filter)
{
    if (std::ranges::find(Filters_, filter) == Filters_.end()) {
        Filters_.push_back(std::move(filter));
    }
}

std::optional<std::vector<int>> TScanMorselQueue::Take()
{
    // The morsels are fixed before the graph runs; only the cursor is shared.
    const auto index = Next_.fetch_add(1, std::memory_order_relaxed);
    if (index >= Morsels_.size()) {
        return std::nullopt;
    }
    return Morsels_[index];
}

bool TScanMorselQueue::Empty() const
{
    return Next_.load(std::memory_order_relaxed) >= Morsels_.size();
}

void TScanMorselQueue::Prune(
    const ITable& table, std::vector<int>& morsel,
    std::vector<std::shared_ptr<TRuntimeFilterProbeState>>& states) const
{
    states.resize(Filters_.size());
    for (size_t i = 0; i < Filters_.size(); ++i) {
        const auto& filter = Filters_[i];
        // A filter not ready yet never waits: the scan reads what it takes.
        if (!filter.Probe->Ready() || filter.Key >= filter.Probe->KeyRanges().size()) {
            continue;
        }
        const auto range = filter.Probe->KeyRanges()[filter.Key];
        const auto skipped = std::erase_if(morsel, [&](int rowGroup) {
            return !table.MayContainIntegers(rowGroup, filter.Column, range.Min, range.Max);
        });
        if (!states[i]) {
            states[i] = filter.Probe->CreateProbeState();
        }
        states[i]->SkippedRowGroups += skipped;
    }
}

std::shared_ptr<const TSourceCode> MakeMorselSourceCode()
{
    auto next = [](bool windowed) {
        return [windowed](void* state, TRowSet& rowSet) {
            auto& lane = *static_cast<TMorselSourceState*>(state);
            while (true) {
                if (!lane.Source) {
                    auto morsel = lane.Queue->Take();
                    if (!morsel) {
                        return ETaskResult::FINISHED;
                    }
                    lane.Queue->Prune(*lane.Table, *morsel, lane.FilterStates);
                    if (morsel->empty()) {
                        continue;
                    }
                    lane.Source = lane.Table->MakeSource(
                        std::move(morsel), lane.Columns, lane.DictionaryColumns, lane.StringCodes);
                }
                if (ReadSource(*lane.Source, rowSet, lane.Filter.get(), windowed)) {
                    const bool last = rowSet.RowCount && lane.Source->NoRowsLeft() && lane.Queue->Empty();
                    return last ? ETaskResult::FINISHED : ETaskResult::OK;
                }
                lane.Source.reset();
            }
        };
    };
    return std::make_shared<TSourceCode>(next(false), next(true));
}

} // namespace NQdb::NScheduler
