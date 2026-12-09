#include <qdb/exec/aggregate_exec.h>
#include <qdb/exec/kernel_rowset.h>
#include <qdb/modules/qumirdb_runtime.h>

#include <algorithm>
#include <array>
#include <bit>
#include <cstdint>
#include <functional>
#include <limits>
#include <numeric>
#include <stdexcept>
#include <utility>

namespace NQdb {

namespace {

struct TSumRunsOutput {
    std::array<std::unique_ptr<char[]>, 2> Buffers;
    std::array<TColumn, 2> Columns;
};

// Mirrors the HashTable C layout from qdb/modules/qumirdb.cpp. The processor
// reads only Size; the row layout's structs are the kernel's.
struct THashTable {
    uint8_t* Keys = nullptr;
    uint8_t* Ctrl = nullptr;
    int64_t* SlotId = nullptr;
    uint8_t* GroupKeys = nullptr;
    int64_t** AggBuffers = nullptr;
    uint8_t** OwnedBlocks = nullptr;
    int64_t OwnedBlockCount = 0;
    int64_t OwnedBlockCapacity = 0;
    int64_t Capacity = 0;
    int64_t Size = 0;
    int64_t NumAggs = 0;
    int64_t NumKeys = 0;
    int64_t KeySize = 0;
    std::array<uint8_t, TKernelCompiler::RowArenaSize + TKernelCompiler::RowTableSize
        + TKernelCompiler::RowScratchSize> RowLayout = {};
    int64_t RowSwitchGroups = 0;
    int64_t RowExpectedGroups = 0;
    int64_t RowRebuilds = 0;
    int64_t RowMovedFromSlots = 0;
};
static_assert(sizeof(THashTable) == TKernelCompiler::HashTableSize);

// SwissTable groups are 8 slots wide, so capacity starts at 8.
constexpr int64_t InitialCapacity = 8;

int64_t Dispatch(
    const TAggregateKernels& kernels, void* table, TRowSet* batch, int64_t arg, EAggregateKernelOp op)
{
    return kernels.Dispatch(table, batch, arg, static_cast<int64_t>(op));
}

} // namespace

TUnaryStreamProcess MakeSumRunsProcess(
    std::shared_ptr<TKernelSlot> slot, size_t keyWidth, size_t sumWidth)
{
    if (keyWidth == 0 || keyWidth > 8 || !std::has_single_bit(keyWidth) ||
        (sumWidth != 8 && sumWidth != 16))
    {
        throw std::invalid_argument("invalid partial sum column widths");
    }
    return [slot = std::move(slot), widths = std::array{keyWidth, sumWidth}](
        TRowSet& input, TUnaryStreamingKernelState&)
    {
        using TSumRunsFn = int64_t(*)(TRowSet*, TRowSet*);
        const size_t capacity = input.RowCount;
        if (capacity > std::numeric_limits<size_t>::max() / widths[1]) {
            throw std::overflow_error("partial sum batch is too large");
        }
        auto data = std::make_unique<TSumRunsOutput>();
        for (size_t i = 0; i < widths.size(); ++i) {
            data->Buffers[i] = std::make_unique_for_overwrite<char[]>(capacity * widths[i]);
            data->Columns[i] = TColumn{.Data = data->Buffers[i].get()};
        }
        TRowSet output{
            .Columns = data->Columns.data(),
            .ColumnCount = static_cast<int64_t>(widths.size()),
            .Destroy = [](TRowSet* rowSet) { delete static_cast<TSumRunsOutput*>(rowSet->Private); },
            .Private = data.get(),
            .RefCount = 1,
        };
        output.RowCount = slot->Call<TSumRunsFn>(0, &input, &output);
        if (output.RowCount < 0 || static_cast<uint64_t>(output.RowCount) > capacity) {
            throw std::runtime_error("partial sum kernel returned an invalid row count");
        }
        Release(&input);
        input = output;
        data.release();
    };
}

TAggregateProcessor::TAggregateProcessor(
    TAggregateKernels kernels,
    TAggregateTablePlan plan)
    : Kernels_(std::move(kernels))
    , Plan_(plan)
{
    // aht_init only accepts a power-of-two capacity of at least 8.
    Plan_.InitialCapacity = static_cast<int64_t>(std::bit_ceil(static_cast<uint64_t>(
        std::max(Plan_.InitialCapacity, InitialCapacity))));
    if (Kernels_.RowBytes == 0
        && (Plan_.Layout == EAggregateTableLayout::Row || Plan_.RowSwitchGroups != 0
            || Plan_.RowExpectedGroups != 0))
    {
        throw std::invalid_argument("aggregate has no row layout");
    }
}

TAggregateProcessor::TAggregateProcessor(
    TAggregateKernels kernels,
    TAggregateTablePlan plan,
    std::optional<int64_t> seedGroup)
    : TAggregateProcessor(std::move(kernels), plan)
{
    // SeedGroup inserts into the swiss table; it may move to rows later.
    if (seedGroup && Plan_.Layout == EAggregateTableLayout::Row) {
        throw std::invalid_argument("a seeded aggregate table starts swiss");
    }
    OwnSeed_ = true;
    SeedGroup_ = seedGroup;
}

// Deferred so a processor can be constructed before its kernels are finalized.
void TAggregateProcessor::EnsureInit()
{
    if (Initialized_) {
        return;
    }
    void* table = HashTable_.data();
    const bool initialized = Plan_.Layout == EAggregateTableLayout::Row
        ? Dispatch(Kernels_, table, nullptr, Plan_.InitialGroups, EAggregateKernelOp::InitRows) != 0
        : Dispatch(Kernels_, table, nullptr, Plan_.InitialCapacity,
            OwnSeed_ ? EAggregateKernelOp::InitUnseeded : EAggregateKernelOp::Init) != 0;
    // A failing init or seed frees what the table allocated.
    if (!initialized
        || (SeedGroup_ && Dispatch(Kernels_, table, nullptr, *SeedGroup_, EAggregateKernelOp::SeedGroup) == 0))
    {
        throw std::runtime_error("aggregate initialization failed");
    }
    Initialized_ = true;
    // Both only set a field; the constructor checked that the kernel serves them.
    if (Plan_.RowSwitchGroups != 0) {
        Dispatch(Kernels_, table, nullptr, Plan_.RowSwitchGroups, EAggregateKernelOp::SwitchToRowsAt);
    }
    if (Plan_.RowExpectedGroups != 0) {
        Dispatch(Kernels_, table, nullptr, Plan_.RowExpectedGroups, EAggregateKernelOp::ExpectRowGroups);
    }
    if (Instrumentation_) {
        Instrumentation_->ObserveHash(
            HashTable_.data(), InstrumentationTable_, false, Kernels_.StringMetadataBuffers);
    }
}

void TAggregateProcessor::SetInstrumentation(TOperatorInstrumentation* instrumentation, size_t table) {
    Instrumentation_ = instrumentation;
    InstrumentationTable_ = table;
}

void TGroupingSetsAggregateProcessor::SetInstrumentation(TOperatorInstrumentation* instrumentation) {
    for (size_t set = 0; set < Tables_.size(); ++set) {
        Tables_[set]->SetInstrumentation(instrumentation, set);
    }
}

void TAggregateProcessor::Add(TRowSet& rowSet)
{
    TKernelHeapScope scope(StandaloneHeap_);
    if (Finished_) {
        throw std::runtime_error("aggregate processor is already finished");
    }
    EnsureInit();
    if (Dispatch(Kernels_, HashTable_.data(), &rowSet, 0, EAggregateKernelOp::Update) < 0) {
        throw std::runtime_error("aggregate update failed");
    }
    if (Instrumentation_) {
        Instrumentation_->ObserveHash(
            HashTable_.data(), InstrumentationTable_, false, Kernels_.StringMetadataBuffers);
    }
}

bool TAggregateProcessor::Finish(TRowSet& rowSet)
{
    TKernelHeapScope scope(StandaloneHeap_);
    if (Finished_) {
        return false;
    }
    Finished_ = true;
    EnsureInit();

    const int64_t size = reinterpret_cast<THashTable*>(HashTable_.data())->Size;
    const int64_t finalized = Kernels_.FinishRowSet(HashTable_.data(), &rowSet);
    if (finalized != size) {
        throw std::runtime_error("aggregate finalize returned an unexpected row count");
    }
    if (Instrumentation_) {
        Instrumentation_->ReleaseHash(InstrumentationTable_);
    }

    AdoptKernelOwnedRowSet(rowSet);
    return true;
}

int64_t TAggregateProcessor::Groups() const
{
    if (!Initialized_ || Finished_) {
        return 0;
    }
    return reinterpret_cast<const THashTable*>(HashTable_.data())->Size;
}

bool TAggregateProcessor::Flush(TRowSet& rowSet)
{
    if (Groups() == 0) {
        return false;
    }
    Finish(rowSet);
    // Finish destroyed the table; the next Add initializes a new one.
    Initialized_ = false;
    Finished_ = false;
    return true;
}

TPartialAggregateProcessor::TPartialAggregateProcessor(
    TAggregateKernels kernels,
    TAggregateTablePlan plan,
    TPartialAggregatePolicy policy,
    TUnaryStreamProcess passThrough)
    : Table_(std::move(kernels), plan)
    , Policy_(policy)
    , PassThrough_(std::move(passThrough))
{
}

TPartialAggregateProcessor::~TPartialAggregateProcessor()
{
    if (HasPending_) {
        Release(&Pending_);
    }
}

void TPartialAggregateProcessor::SetInstrumentation(TOperatorInstrumentation* instrumentation)
{
    Table_.SetInstrumentation(instrumentation);
}

void TPartialAggregateProcessor::Add(TRowSet& rowSet)
{
    if (HasPending_) {
        throw std::runtime_error("partial aggregate output was not taken");
    }
    if (PassingThrough_) {
        // The projection takes the batch over and leaves the partial states.
        PassThrough_(rowSet, PassThroughState_);
        Pending_ = rowSet;
        rowSet = {};
        HasPending_ = true;
        return;
    }

    HashedRows_ += static_cast<uint64_t>(rowSet.RowCount);
    Table_.Add(rowSet);
    Release(&rowSet);
    rowSet = {};
    const int64_t groups = Table_.Groups();
    // The reduction counts every group the lane produced, emitted or held: a
    // table that is emptied often has not reduced its rows.
    const double groupsSoFar = static_cast<double>(EmittedGroups_ + static_cast<uint64_t>(groups));
    if (PassThrough_ && HashedRows_ >= Policy_.SampleRows
        && static_cast<double>(HashedRows_) < static_cast<double>(Policy_.MinReduction) * groupsSoFar)
    {
        PassingThrough_ = true;
        HasPending_ = Table_.Flush(Pending_);
        return;
    }
    if (groups >= Policy_.MaxGroups) {
        EmittedGroups_ += static_cast<uint64_t>(groups);
        HasPending_ = Table_.Flush(Pending_);
    }
}

bool TPartialAggregateProcessor::Next(TRowSet& rowSet)
{
    if (!HasPending_) {
        return false;
    }
    rowSet = Pending_;
    Pending_ = {};
    HasPending_ = false;
    return true;
}

bool TPartialAggregateProcessor::Finish(TRowSet& rowSet)
{
    if (PassingThrough_) {
        return false;
    }
    return Table_.Finish(rowSet);
}

TGroupingSetsAggregateProcessor::TGroupingSetsAggregateProcessor(
    TAggregateKernels kernels,
    TAggregateTablePlan plan,
    TAggregateKernels merge,
    TAggregateTablePlan mergePlan,
    std::vector<std::vector<size_t>> sets,
    size_t numKeys)
    : Sets_(std::move(sets))
    , NumKeys_(numKeys)
    , Order_(Sets_.size())
    , Parents_(Sets_.size())
{
    std::iota(Order_.begin(), Order_.end(), size_t{0});
    std::ranges::stable_sort(Order_, std::ranges::greater{}, [&](size_t set) { return Sets_[set].size(); });
    std::vector<std::vector<size_t>> sorted = Sets_;
    for (auto& keys : sorted) {
        std::ranges::sort(keys);
    }
    for (size_t i = 0; i < Order_.size(); ++i) {
        const size_t set = Order_[i];
        for (size_t j = 0; j < i; ++j) {
            const size_t candidate = Order_[j];
            if (std::ranges::includes(sorted[candidate], sorted[set])
                && (!Parents_[set] || Sets_[candidate].size() < Sets_[*Parents_[set]].size()))
            {
                Parents_[set] = candidate;
            }
        }
    }
    // A table holds the empty-input group of its own set only, so an empty set
    // is emitted once. Seeding takes the swiss table, and that table holds one
    // group.
    Tables_.reserve(Sets_.size());
    for (size_t set = 0; set < Sets_.size(); ++set) {
        std::optional<int64_t> seed;
        if (Sets_[set].empty()) {
            seed = static_cast<int64_t>(set);
        }
        const auto& tablePlan = seed ? TAggregateTablePlan{} : (Parents_[set] ? mergePlan : plan);
        Tables_.push_back(std::make_unique<TAggregateProcessor>(
            Parents_[set] ? merge : kernels, tablePlan, seed));
    }
}

TRowSet TGroupingSetsAggregateProcessor::MaskedView(const TRowSet& rows, size_t set, size_t skip)
{
    const int64_t count = rows.RowCount;
    if (static_cast<int64_t>(SetIdBuf_.size()) < count) {
        SetIdBuf_.resize(count);
    }
    const size_t maskBytes = static_cast<size_t>((count + 7) / 8);
    if (NullMask_.size() < maskBytes) {
        NullMask_.assign(maskBytes, 0); // all bits 0 => every row NULL
    }
    const size_t columns = static_cast<size_t>(rows.ColumnCount) - skip;
    Cols_.resize(columns + 1);

    std::fill_n(SetIdBuf_.begin(), count, static_cast<int32_t>(set));
    Cols_[0] = TColumn{};
    Cols_[0].Data = reinterpret_cast<char*>(SetIdBuf_.data());
    Cols_[0].Mask = nullptr;
    const auto& keys = Sets_[set];
    for (size_t c = 0; c < columns; ++c) {
        TColumn col = rows.Columns[c + skip];
        if (c < NumKeys_ && std::find(keys.begin(), keys.end(), c) == keys.end()) {
            col.Mask = NullMask_.data();
            col.MaskBitOffset = 0;
        }
        Cols_[c + 1] = col;
    }

    TRowSet masked = rows;
    masked.Columns = Cols_.data();
    masked.ColumnCount = static_cast<int64_t>(columns + 1);
    masked.Destroy = nullptr;
    masked.Private = nullptr;
    masked.RefCount = 1;
    return masked;
}

void TGroupingSetsAggregateProcessor::Add(TRowSet& batch)
{
    for (size_t set = 0; set < Sets_.size(); ++set) {
        if (!Parents_[set]) {
            auto masked = MaskedView(batch, set, 0);
            Tables_[set]->Add(masked);
        }
    }
}

bool TGroupingSetsAggregateProcessor::Finish(TRowSet& rowSet)
{
    if (Emitted_ == Order_.size()) {
        return false;
    }
    const size_t set = Order_[Emitted_++];
    Tables_[set]->Finish(rowSet);
    // The groups of `set`, with its id in their leading column, feed its subsets.
    for (size_t subset = 0; subset < Sets_.size(); ++subset) {
        if (Parents_[subset] == set) {
            auto masked = MaskedView(rowSet, subset, 1);
            Tables_[subset]->Add(masked);
        }
    }
    return true;
}

} // namespace NQdb
