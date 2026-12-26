#include <qdb/exec/instrumentation/operator.h>

#include <qdb/io/rowset.h>
#include <qdb/kernel/column_value.h>
#include <qdb/kernel/execution_context.h>
#include <qdb/kernel/generated.h>
#include <qdb/modules/qumirdb_runtime.h>
#include <qdb/plan/types/date.h>
#include <qdb/plan/types/decimal.h>
#include <qdb/plan/types/nullable.h>

#include <algorithm>
#include <numeric>
#include <stdexcept>

namespace NQdb {

std::vector<int64_t> InstrumentationColumnWidths(const NQumir::NAst::TTypePtr& type) {
    using namespace NQumir::NAst;
    auto structure = TMaybeType<TStructType>(UnwrapNamedValueType(type));
    if (!structure) {
        throw std::logic_error("instrumentation rowset schema must be a struct");
    }
    std::vector<int64_t> widths;
    for (const auto& [name, field] : structure.Cast()->Fields) {
        const auto& value = UnwrapNamedValueType(UnwrapNullableType(field));
        if (TMaybeType<TStringType>(value)) {
            widths.push_back(-1);
        } else if (const auto width = NKernel::FixedValueWidth(field)) {
            widths.push_back(width);
        } else {
            throw std::logic_error("unsupported instrumentation column: " + field->ToString());
        }
    }
    return widths;
}

void TRowSetInstrumentation::Add(const TRowSet& rowSet) {
    if (rowSet.ColumnCount != static_cast<int64_t>(Widths.size())) {
        throw std::logic_error("instrumentation rowset/schema column count mismatch");
    }
    using TMeasure = void(*)(const TRowSet*, const int64_t*, int64_t*);
    int64_t values[2] = {};
    Kernel->Call<TMeasure>(0, &rowSet, Widths.data(), values);
    Rows += values[0];
    Bytes += values[1];
}

bool MaterializesOutput(std::string_view kind) {
    return kind == "aggregate" || kind == "join" || kind == "cross-join" || kind == "sort"
        || kind == "top-sort" || kind == "window" || kind == "late-materialize"
        || kind == "hash-shuffle" || kind == "cte-producer";
}

uint64_t TOperatorInstrumentation::InputPayloadBytes(const TRowSet& rowSet, size_t input) const {
    auto counter = Inputs.at(input);
    counter.Rows = 0;
    counter.Bytes = 0;
    auto allRows = rowSet;
    allRows.Selection = nullptr;
    counter.Add(allRows);
    return counter.Bytes;
}

void TOperatorInstrumentation::SetRetainedInputBytes(uint64_t bytes) {
    RetainedInputBytes = bytes;
    RetainedInputPeakBytes = std::max(RetainedInputPeakBytes, bytes);
    HasBuildMemory = true;
    BuildMemoryPeakBytes = std::max(BuildMemoryPeakBytes, bytes + std::accumulate(Memory_.begin(), Memory_.end(), uint64_t{0}));
}

void TOperatorInstrumentation::RetainInput(const TRowSet& rowSet, size_t input, bool append) {
    const auto bytes = InputPayloadBytes(rowSet, input);
    SetRetainedInputBytes(append ? RetainedInputBytes + bytes : bytes);
}

void TOperatorInstrumentation::ReleaseInput(const TRowSet& rowSet, size_t input) {
    SetRetainedInputBytes(RetainedInputBytes - InputPayloadBytes(rowSet, input));
}

void TOperatorInstrumentation::ObserveHash(
    void* table,
    size_t side,
    bool join,
    std::span<const int64_t> stringBuffers)
{
    using TMeasure = void(*)(void*, int64_t, const int64_t*, int64_t, int64_t*);
    int64_t values[6] = {};
    Kernel->Call<TMeasure>(1,
        table, join, stringBuffers.data(), stringBuffers.size(), values);
    HasHash = true;
    HasBuildMemory = true;
    Grow(side);
    if (Released_[side]) {
        // Its growth counts from its own initial capacity, which is not a rehash.
        ReplacedGroups_ += Groups_[side];
        ReplacedCapacity_ += Capacities_[side];
        Capacities_[side] = 0;
        RowRebuilds_[side] = 0;
        Released_[side] = false;
    }
    const bool rowLayout = values[3] != 0;
    RowLayout = RowLayout || rowLayout;
    const uint64_t capacity = values[1];
    const uint64_t rowRebuilds = values[4];
    if (Capacities_[side]) {
        // A swiss table only grows by doubling, so the doublings between two
        // observations are its rehashes, several inside one batch included.
        // A table that moved to the row layout since the last observation
        // doubled up to the slots it moved from. The row layout counts its
        // own rebuilds: the move, then each growth of its entries. Initial
        // reservation is not a rehash.
        const bool wasSwiss = RowRebuilds_[side] == 0;
        const uint64_t swissEnd = !rowLayout ? capacity
            : (wasSwiss ? static_cast<uint64_t>(values[5]) : 0);
        for (auto old = Capacities_[side]; old < swissEnd; old *= 2) {
            ++HashGrowthEvents;
            ++Rehashes;
        }
        HashGrowthEvents += rowRebuilds - RowRebuilds_[side];
        Rehashes += rowRebuilds - RowRebuilds_[side];
    }
    RowRebuilds_[side] = rowRebuilds;
    Capacities_[side] = capacity;
    Groups_[side] = values[0];
    Memory_[side] = values[2];
    Update();
}

void TOperatorInstrumentation::ObserveBuildTable(
    size_t side,
    uint64_t keys,
    uint64_t capacity,
    uint64_t bytes)
{
    HasHash = true;
    HasBuildMemory = true;
    RowLayout = true;
    Grow(side);
    Capacities_[side] = capacity;
    Groups_[side] = keys;
    Memory_[side] = bytes;
    Update();
}

void TOperatorInstrumentation::ReleaseHash(size_t side)
{
    if (side < Memory_.size()) {
        Memory_[side] = 0;
        Released_[side] = true;
        Update();
    }
}

void TOperatorInstrumentation::Grow(size_t side)
{
    if (side >= Capacities_.size()) {
        Capacities_.resize(side + 1);
        Groups_.resize(side + 1);
        Memory_.resize(side + 1);
        RowRebuilds_.resize(side + 1);
        Released_.resize(side + 1);
    }
}

void TOperatorInstrumentation::Update()
{
    Groups = ReplacedGroups_ + std::accumulate(Groups_.begin(), Groups_.end(), uint64_t{0});
    HashCapacity = ReplacedCapacity_ + std::accumulate(Capacities_.begin(), Capacities_.end(), uint64_t{0});
    const uint64_t memory = std::accumulate(Memory_.begin(), Memory_.end(), uint64_t{0});
    HashMemoryPeakBytes = std::max(HashMemoryPeakBytes, memory);
    BuildMemoryPeakBytes = std::max(BuildMemoryPeakBytes, RetainedInputBytes + memory);
}

namespace {

TOperatorInstrumentation* RunningCounters() noexcept {
    auto* context = TryExecutionContext();
    return context ? context->Instrumentation : nullptr;
}

} // namespace

} // namespace NQdb

extern "C" {

void qdb_observe_hash(void* table, int64_t side, int64_t join, const int64_t* stringBuffers, int64_t stringCount) {
    if (auto* counters = NQdb::RunningCounters()) {
        counters->ObserveHash(table, side, join != 0,
            std::span(stringBuffers, static_cast<size_t>(stringCount)));
    }
}

void qdb_observe_hash_released(int64_t side) {
    if (auto* counters = NQdb::RunningCounters()) {
        counters->ReleaseHash(side);
    }
}

void qdb_observe_build_table(int64_t side, int64_t keys, int64_t capacity, int64_t bytes) {
    if (auto* counters = NQdb::RunningCounters()) {
        counters->ObserveBuildTable(side, keys, capacity, bytes);
    }
}

void qdb_observe_retained(const NQdb::TRowSet* batch, int64_t input) {
    if (auto* counters = NQdb::RunningCounters()) {
        counters->RetainInput(*batch, input);
    }
}

void qdb_observe_released(const NQdb::TRowSet* batch, int64_t input) {
    if (auto* counters = NQdb::RunningCounters()) {
        counters->ReleaseInput(*batch, input);
    }
}

void qdb_observe_step(const NQdb::TRowSet* view, int64_t step) {
    auto* counters = NQdb::RunningCounters();
    if (!counters) {
        return;
    }
    const auto index = step + static_cast<int64_t>(counters->FirstKernelStep);
    if (index >= 0 && static_cast<size_t>(index) < counters->Steps.size()) {
        counters->Steps[static_cast<size_t>(index)].Add(*view);
    }
}

} // extern "C"
