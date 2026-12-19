#include <qdb/exec/runtime_filter.h>
#include <qdb/exec/runtime_context.h>
#include <qdb/io/io.h>
#include <qdb/kernel/generated.h>
#include <qdb/scheduler/lowering/pipeline_window.h>

#include <algorithm>
#include <bit>
#include <cassert>
#include <stdexcept>
#include <utility>

namespace NQdb {
namespace {

// A Bloom filter is a power-of-two number of words, at least eight.
constexpr size_t MinBloomBytes = 8 * sizeof(uint64_t);

// A lane queues up to 128 hashes for each of up to 128 stripes, 128 KiB: the
// stripe locks stay uncontended and an insert stays within 1/128 of the
// words. Relaxed atomic ORs into the shared words cost twice as much per key.
constexpr size_t BloomStripes = 128;
constexpr size_t BloomQueueRows = 128;

size_t NormalizeBloomBytes(size_t bytes) {
    return bytes < MinBloomBytes ? 0 : std::bit_floor(bytes);
}

// Mirror RuntimeFilterPartial, RuntimeFilterPublish and RuntimeFilterData in
// the kernel, which documents the fields.
struct TPartialView {
    const uint64_t* Keys;
    int64_t KeyCount;
    const uint64_t* Bloom;
    int64_t BloomWords;
};

struct TPublishState {
    int64_t MaxKeys = 0;
    uint64_t* Keys = nullptr;
    uint8_t* SetCtrl = nullptr;
    uint64_t* SetSlots = nullptr;
    int64_t SetCapacity = 0;
    uint64_t* Table = nullptr;
    uint64_t* Bloom = nullptr;
    int64_t BloomWords = 0;
    int64_t BloomSeeded = 0;
    int64_t CacheWords = 0;
    int64_t Kind = 0;
    int64_t ExactKeys = 0;
    int64_t TableSize = 0;
    int64_t BloomSetBits = 0;
};

struct TFilterData {
    const uint64_t* Words;
    int64_t WordCount;
};

static_assert(sizeof(TRuntimeFilterBuildState) == 16 * sizeof(int64_t));
static_assert(sizeof(TPartialView) == 4 * sizeof(int64_t));
static_assert(sizeof(TPublishState) == 14 * sizeof(int64_t));
static_assert(sizeof(TFilterData) == 2 * sizeof(int64_t));

using EMode = TRuntimeFilterBuildState::EMode;
using EWant = TRuntimeFilterBuildState::EWant;

// Parallel to RuntimeFilterKernelEntrypoints.
enum EEntry : size_t { Build, Publish, Probe, Insert };

using TBuild = int64_t (*)(TRuntimeFilterBuildState*, const uint64_t*, const uint8_t*, int64_t);
using TPublish = void (*)(TPublishState*, const TPartialView*, int64_t);
using TProbe = int64_t (*)(const TFilterData*, const uint64_t*, const uint8_t*, uint8_t*, int64_t);
using TInsert = void (*)(uint64_t*, int64_t, const uint64_t*, int64_t);

template <typename T, typename... TArgs>
auto CallEntry(const TRuntimeContext& context, EEntry entry, TArgs... args) {
    return context.RuntimeFilterKernels->Call<T>(entry, args...);
}

void CheckKernels(const std::shared_ptr<TRuntimeContext>& context) {
    if (!context || !context->RuntimeFilterKernels) {
        throw std::logic_error("runtime filter requires the runtime-filter kernel");
    }
}

// Scratch for sorting count keys: two index arrays and the radix counters.
size_t SortOrderSize(size_t count) {
    return count * 2 + 256;
}

// Keeps a deduplicating set of up to keys + 1 hashes at most half full, in
// whole swiss groups.
size_t SetCapacity(size_t keys) {
    return std::bit_ceil(std::max<size_t>(16, (keys + 1) * 2));
}

template <typename T>
void Free(std::vector<T>& storage) {
    std::vector<T>().swap(storage);
}

void CheckBatchSizes(size_t rows, size_t output, size_t selection) {
    if (rows != output || (selection != 0 && selection != rows)) {
        throw std::logic_error("runtime filter batch size mismatch");
    }
}

// Widens `into` by `from`; a contribution without ranges leaves none.
void MergeKeyRanges(
    std::vector<TRuntimeFilterKeyRange>& into, std::span<const TRuntimeFilterKeyRange> from)
{
    if (into.size() != from.size()) {
        into.clear();
        return;
    }
    for (size_t key = 0; key < into.size(); ++key) {
        into[key].Min = std::min(into[key].Min, from[key].Min);
        into[key].Max = std::max(into[key].Max, from[key].Max);
    }
}

} // namespace

std::shared_ptr<TRuntimeFilterProbeState> IRuntimeFilterProbe::CreateProbeState() {
    return std::make_shared<TRuntimeFilterProbeState>();
}

bool IRuntimeFilterProbe::BeginBatch(TRuntimeFilterProbeState& state, size_t rows) const {
    if (!rows) {
        return false;
    }
    const auto batch = NextBatch(state);
    CountBatch(state, rows, batch);
    return batch == ERuntimeFilterBatch::Probe;
}

ERuntimeFilterBatch IRuntimeFilterProbe::NextBatch(TRuntimeFilterProbeState&) const {
    return ERuntimeFilterBatch::Probe;
}

void IRuntimeFilterProbe::CountBatch(TRuntimeFilterProbeState& state, size_t rows, ERuntimeFilterBatch) const {
    state.ProbeRows += rows;
}

TRuntimeFilterBloom::TRuntimeFilterBloom(
    std::shared_ptr<TRuntimeContext> runtimeContext, size_t bytes)
    : RuntimeContext_(std::move(runtimeContext))
{
    CheckKernels(RuntimeContext_);
    WordCount_ = NormalizeBloomBytes(bytes) / sizeof(uint64_t);
    Stripes_ = std::min(BloomStripes, WordCount_);
    StripeShift_ = Stripes_ ? std::countr_zero(WordCount_) - std::countr_zero(Stripes_) : 0;
    Locks_ = std::make_unique<TStripeLock[]>(Stripes_);
}

void TRuntimeFilterBloom::Allocate() {
    std::call_once(Allocated_, [this] {
        Words_.assign(WordCount_, 0);
    });
}

void TRuntimeFilterBloom::Insert(size_t stripe, std::span<const uint64_t> hashes) {
    std::lock_guard lock(Locks_[stripe].Mutex);
    CallEntry<TInsert>(*RuntimeContext_, EEntry::Insert, Words_.data(),
        static_cast<int64_t>(Words_.size()), hashes.data(), static_cast<int64_t>(hashes.size()));
}

TRuntimeFilterBuilder::TRuntimeFilterBuilder(std::shared_ptr<TRuntimeContext> runtimeContext,
    size_t maxKeys, std::shared_ptr<TRuntimeFilterBloom> bloom)
    : RuntimeContext_(std::move(runtimeContext))
    , Bloom_(std::move(bloom))
{
    CheckKernels(RuntimeContext_);
    if (!Bloom_) {
        throw std::logic_error("runtime filter builder requires a Bloom filter");
    }
    State_.MaxKeys = static_cast<int64_t>(maxKeys);
}

void TRuntimeFilterBuilder::Add(
    std::span<const uint64_t> hashes, std::span<const uint8_t> selection)
{
    CheckBatchSizes(hashes.size(), hashes.size(), selection.size());
    BuildRows_ += SelectedRows(hashes.size(), selection.empty() ? nullptr : selection.data());
    size_t row = 0;
    // The kernel stops only to ask for storage or an insert, and continues
    // from that row.
    do {
        if (State_.Want == EWant::Insert) {
            InsertQueue(static_cast<size_t>(State_.Stripe));
        }
        ProvideStorage(hashes.size() - row);
        row += static_cast<size_t>(CallEntry<TBuild>(*RuntimeContext_, EEntry::Build,
            &State_, hashes.data() + row,
            selection.empty() ? nullptr : selection.data() + row,
            static_cast<int64_t>(hashes.size() - row)));
    } while (State_.Want != EWant::Nothing);

    if (State_.Mode != EMode::Collecting) {
        Free(SortOrder_);
        Free(SortKeys_);
    }
    if (State_.Mode == EMode::Bloom) {
        Free(Keys_);
        Free(SetCtrl_);
        Free(SetSlots_);
    }
}

void TRuntimeFilterBuilder::ProvideStorage(size_t rows) {
    if (State_.Want == EWant::CompactionStorage) {
        const auto keys = static_cast<size_t>(State_.KeyCount);
        SortOrder_.resize(SortOrderSize(keys));
        SortKeys_.resize(keys);
        const size_t capacity = SetCapacity(static_cast<size_t>(State_.MaxKeys));
        SetCtrl_.resize(capacity);
        SetSlots_.resize(capacity);
        State_.SetCapacity = static_cast<int64_t>(capacity);
    } else if (State_.Want == EWant::BloomStorage) {
        Bloom_->Allocate();
        Queues_.resize(Bloom_->Stripes() * BloomQueueRows);
        QueueCounts_.assign(Bloom_->Stripes(), 0);
        State_.BloomWords = static_cast<int64_t>(Bloom_->WordCount());
        State_.StripeShift = Bloom_->StripeShift();
        State_.QueueRows = static_cast<int64_t>(BloomQueueRows);
    }
    // However big the batch is, the kernel keeps at most 2 * MaxKeys hashes while
    // collecting and MaxKeys + 1 while deduplicating.
    const size_t keyRoom = std::min(static_cast<size_t>(State_.KeyCount) + rows,
        2 * static_cast<size_t>(State_.MaxKeys) + 1);
    if (State_.Mode != EMode::Bloom && Keys_.size() < keyRoom) {
        Keys_.resize(keyRoom);
    }
    State_.Keys = Keys_.data();
    State_.SetCtrl = SetCtrl_.data();
    State_.SetSlots = SetSlots_.data();
    State_.SortOrder = SortOrder_.data();
    State_.SortKeys = SortKeys_.data();
    State_.Queues = Queues_.data();
    State_.QueueCounts = QueueCounts_.data();
}

void TRuntimeFilterBuilder::InsertQueue(size_t stripe) {
    auto& count = QueueCounts_[stripe];
    Bloom_->Insert(stripe, std::span(Queues_).subspan(stripe * BloomQueueRows, static_cast<size_t>(count)));
    count = 0;
}

TRuntimeFilterPartial TRuntimeFilterBuilder::TakePartial() && {
    for (size_t stripe = 0; stripe < QueueCounts_.size(); ++stripe) {
        if (QueueCounts_[stripe]) {
            InsertQueue(stripe);
        }
    }
    Keys_.resize(static_cast<size_t>(State_.KeyCount));
    // Without Bloom words an overflowed lane has nothing that answers for its keys.
    const bool inBloom = Overflowed() && Bloom_->WordCount() != 0;
    return TRuntimeFilterPartial{
        .Hashes = std::move(Keys_),
        .Bloom = inBloom ? std::move(Bloom_) : nullptr,
        .KeyRanges = std::move(KeyRanges_),
        .ExactSetOverflowed = Overflowed(),
        .BuildRows = BuildRows_,
    };
}

TRuntimeFilter::TRuntimeFilter(std::shared_ptr<TRuntimeContext> runtimeContext,
    size_t cacheBytes, size_t maxKeys, size_t bloomBytes)
    : RuntimeContext_(std::move(runtimeContext))
    , MaxKeys_(maxKeys)
    , CacheBytes_(cacheBytes)
    , Bloom_(std::make_shared<TRuntimeFilterBloom>(RuntimeContext_, bloomBytes))
{
    SetProducerCount(1);
}

void TRuntimeFilter::SetProducerCount(size_t producers) {
    if (!producers || NextPartial_.load(std::memory_order_relaxed) != 0 || Ready()) {
        throw std::logic_error("runtime filter producers must be configured before execution");
    }
    Partials_.resize(producers);
    PendingProducers_.store(producers, std::memory_order_relaxed);
}

void TRuntimeFilter::StartExecutionClock() {
    ExecutionStart_ = std::chrono::steady_clock::now();
}

void TRuntimeFilter::FinishProducer(TRuntimeFilterPartial&& partial) {
    const size_t slot = NextPartial_.fetch_add(1, std::memory_order_relaxed);
    const size_t producers = partial.Producers;
    // Each producer writes its own slot. The acq_rel decrement chain makes all
    // contributions visible to the last producer, which alone builds Data_.
    assert(slot < Partials_.size());
    Partials_[slot] = std::move(partial);
    const size_t pending = PendingProducers_.fetch_sub(producers, std::memory_order_acq_rel);
    assert(producers <= pending);
    if (pending == producers) {
        Publish();
    }
}

void TRuntimeFilter::BuildPublishedData() {
    const size_t bloomWords = Bloom_->WordCount();
    bool incomplete = false;
    size_t exactHashes = 0;
    // A merged partial fills one slot for several producers; the rest stay empty.
    const auto delivered = std::span(Partials_).first(NextPartial_.load(std::memory_order_relaxed));
    Data_.KeyRanges = delivered.front().KeyRanges;
    for (const auto& partial : delivered) {
        MergeKeyRanges(Data_.KeyRanges, partial.KeyRanges);
    }
    for (const auto& partial : Partials_) {
        Data_.Stats.BuildRows += partial.BuildRows;
        exactHashes += partial.Hashes.size();
        incomplete |= partial.ExactSetOverflowed && !partial.Bloom && partial.BloomWords.empty();
        incomplete |= partial.Bloom && partial.Bloom != Bloom_;
        incomplete |= !partial.BloomWords.empty() && partial.BloomWords.size() != bloomWords;
    }
    if (incomplete) {
        // A missing contribution or a transport/configuration mismatch must
        // never reject a key.
        Data_.Stats.BloomDisabled = true;
        return;
    }

    TPublishState state{
        .MaxKeys = static_cast<int64_t>(MaxKeys_),
        .CacheWords = static_cast<int64_t>(std::max(MinBloomBytes, CacheBytes_) / sizeof(uint64_t)),
    };
    std::vector<uint64_t> bloom;
    std::vector<uint64_t> table;
    std::vector<uint64_t> keys;
    std::vector<uint8_t> setCtrl;
    std::vector<uint64_t> setSlots;
    // The lanes' shared Bloom, or else another fragment's words, holds the
    // result; the other contributions are OR-ed or added into it.
    if (Bloom_->Allocated()) {
        bloom = Bloom_->Take();
        state.BloomSeeded = 1;
    }
    for (auto& partial : Partials_) {
        if (!state.BloomSeeded && !partial.BloomWords.empty()) {
            bloom.swap(partial.BloomWords);
            state.BloomSeeded = 1;
        }
    }
    if (!state.BloomSeeded) {
        // The kernel stops at the first distinct key over the cap.
        const size_t exactKeys = std::min(exactHashes, MaxKeys_);
        keys.resize(std::min(exactHashes, MaxKeys_ + 1));
        setCtrl.resize(SetCapacity(exactKeys));
        setSlots.resize(setCtrl.size());
        // The kernel's word for two keys.
        table.assign(std::bit_ceil(std::max<size_t>(8, (exactKeys + 1) / 2)), 0);
        if (exactHashes > MaxKeys_) {
            bloom.assign(bloomWords, 0);
        }
    }
    std::vector<TPartialView> partials;
    partials.reserve(Partials_.size());
    for (const auto& partial : Partials_) {
        partials.push_back(TPartialView{
            .Keys = partial.Hashes.data(),
            .KeyCount = static_cast<int64_t>(partial.Hashes.size()),
            .Bloom = partial.BloomWords.data(),
            .BloomWords = static_cast<int64_t>(partial.BloomWords.size()),
        });
    }
    state.Keys = keys.data();
    state.SetCtrl = setCtrl.data();
    state.SetSlots = setSlots.data();
    state.SetCapacity = static_cast<int64_t>(setCtrl.size());
    state.Table = table.data();
    state.Bloom = bloom.data();
    state.BloomWords = static_cast<int64_t>(bloom.size());
    CallEntry<TPublish>(*RuntimeContext_, EEntry::Publish,
        &state, partials.data(), static_cast<int64_t>(partials.size()));

    // The kernel's kinds: 1 the filter of the distinct keys in table, 2 the Bloom words.
    if (state.Kind == 1) {
        table.resize(static_cast<size_t>(state.TableSize));
        Data_.Stats.ExactKeys = static_cast<size_t>(state.ExactKeys);
        Data_.Stats.BloomBytes = table.size() * sizeof(uint64_t);
        Data_.Words = std::move(table);
        return;
    }
    if (state.Kind != 2) {
        // More keys than the distinct-key filter may hold, and no Bloom storage.
        Data_.Stats.BloomDisabled = true;
        return;
    }
    // The kernel folded the Bloom into its first BloomWords words.
    bloom.resize(static_cast<size_t>(state.BloomWords));
    bloom.shrink_to_fit();
    Data_.Stats.BloomBytes = bloom.size() * sizeof(uint64_t);
    Data_.Stats.BloomSetBits = static_cast<size_t>(state.BloomSetBits);
    // At this density the false-positive rate approaches 50%, making the
    // extra probe unlikely to pay for itself.
    if (Data_.Stats.BloomSetBits * 10 >= bloom.size() * 64 * 9) {
        Data_.Stats.BloomDisabled = true;
        return;
    }
    Data_.Words = std::move(bloom);
    Data_.FromBloom = true;
}

void TRuntimeFilter::Publish() {
    BuildPublishedData();
    // The probe reads the word of every row, unselected ones too, whatever its
    // hash; that stays in bounds for a power of two of at least 8 words.
    const size_t words = Data_.Words.size();
    if (words != 0 && (words < 8 || !std::has_single_bit(words))) {
        throw std::logic_error("runtime filter words are not a power of two of at least 8");
    }
    std::vector<TRuntimeFilterPartial>().swap(Partials_);
    if (ExecutionStart_ != std::chrono::steady_clock::time_point{}) {
        Data_.Stats.ReadyLatencyMs = std::chrono::duration<double, std::milli>(
            std::chrono::steady_clock::now() - ExecutionStart_).count();
    }
    Data_.Stats.Ready = true;
    Ready_.store(true, std::memory_order_release);
}

std::shared_ptr<TRuntimeFilterProbeState> TRuntimeFilter::CreateProbeState() {
    auto state = IRuntimeFilterProbe::CreateProbeState();
    {
        std::lock_guard lock(ProbeStatesMutex_);
        ProbeStates_.push_back(state);
    }
    return state;
}

ERuntimeFilterBatch TRuntimeFilter::NextBatch(TRuntimeFilterProbeState& state) const {
    if (!Ready() || Data_.Words.empty()) {
        return ERuntimeFilterBatch::Skip;
    }
    if (state.PauseBatches) {
        --state.PauseBatches;
        return ERuntimeFilterBatch::Pause;
    }
    return ERuntimeFilterBatch::Probe;
}

void TRuntimeFilter::CountBatch(TRuntimeFilterProbeState& state, size_t rows, ERuntimeFilterBatch batch) const {
    state.ProbeRows += rows;
    if (batch != ERuntimeFilterBatch::Probe) {
        state.SkippedProbeRows += rows;
    }
    if (batch == ERuntimeFilterBatch::Pause) {
        state.PausedProbeRows += rows;
    }
}

size_t TRuntimeFilter::MayContainBatch(
    std::span<const uint64_t> hashes,
    std::span<uint8_t> output,
    TRuntimeFilterProbeState& state,
    size_t selected,
    std::span<const uint8_t> selection) const
{
    CheckBatchSizes(hashes.size(), output.size(), selection.size());
    const TFilterData data{
        .Words = Data_.Words.data(),
        .WordCount = static_cast<int64_t>(Data_.Words.size()),
    };
    const auto accepted = static_cast<size_t>(CallEntry<TProbe>(*RuntimeContext_, EEntry::Probe,
        &data, hashes.data(), selection.empty() ? nullptr : selection.data(),
        output.data(), static_cast<int64_t>(hashes.size())));
    state.RecordBloomBatch(selected, accepted);
    state.RejectedRows += selected - accepted;
    return accepted;
}

void TRuntimeFilterProbeState::RecordBloomBatch(size_t rows, size_t accepted) {
    SampleRows += rows;
    SampleAccepted += accepted;
    ++SampleBatches;
    if (SampleBatches < 6 || SampleRows < 32768) {
        return;
    }
    if (SampleAccepted * 2 >= SampleRows) {
        PauseMultiplier = std::min<size_t>(PauseMultiplier + 1, 16);
        PauseBatches = PauseMultiplier * 4;
    } else {
        PauseMultiplier = 0;
    }
    SampleRows = 0;
    SampleAccepted = 0;
    SampleBatches = 0;
}

std::span<const TRuntimeFilterKeyRange> TRuntimeFilter::KeyRanges() const {
    if (!Ready()) {
        return {};
    }
    return Data_.KeyRanges;
}

TRuntimeFilterStats TRuntimeFilter::StatsSnapshot() const {
    TRuntimeFilterStats stats = Ready() ? Data_.Stats : TRuntimeFilterStats{};
    for (const auto& state : ProbeStates_) {
        stats.ProbeRows += state->ProbeRows;
        stats.RejectedRows += state->RejectedRows;
        stats.SkippedProbeRows += state->SkippedProbeRows;
        stats.PausedProbeRows += state->PausedProbeRows;
        stats.SkippedRowGroups += state->SkippedRowGroups;
    }
    return stats;
}

TRuntimeFilterExport::TRuntimeFilterExport(
    std::shared_ptr<IRuntimeFilterProducer> filter, bool forward, size_t producers)
    : Filter_(std::move(filter))
    , Forward_(forward)
    , Producers_(producers)
    , Complete_(producers == 0)
{}

void TRuntimeFilterExport::FinishProducer(TRuntimeFilterPartial&& partial) {
    {
        std::lock_guard lock(Mutex_);
        if (Merged_.Producers == 0) {
            Merged_.KeyRanges = partial.KeyRanges;
        }
        MergeKeyRanges(Merged_.KeyRanges, partial.KeyRanges);
        Merged_.Hashes.insert(Merged_.Hashes.end(), partial.Hashes.begin(), partial.Hashes.end());
        if (partial.Bloom) {
            Merged_.Bloom = partial.Bloom;
        }
        Merged_.ExactSetOverflowed |= partial.ExactSetOverflowed;
        Merged_.BuildRows += partial.BuildRows;
        Merged_.Producers += partial.Producers;
        if (Merged_.Producers == Producers_) {
            // Every lane has inserted its keys, and the filter cannot publish,
            // which adds other fragments' bits to the words, before this
            // lane's forward below.
            if (Merged_.Bloom) {
                Merged_.BloomWords = Forward_ ? Merged_.Bloom->Copy() : Merged_.Bloom->Take();
                Merged_.Bloom.reset();
            }
            Complete_.store(true, std::memory_order_release);
        }
    }
    if (Forward_) {
        Filter_->FinishProducer(std::move(partial));
    }
}

TRuntimeFilterPartial TRuntimeFilterExport::Merged() const {
    std::lock_guard lock(Mutex_);
    return Merged_;
}

TRuntimeFilterPartial TRuntimeFilterExport::PassAll() const {
    // An overflowed exact set without Bloom words never rejects a key.
    return TRuntimeFilterPartial{.ExactSetOverflowed = true, .Producers = static_cast<uint32_t>(Producers_)};
}

TRuntimeFilterBinding TLocalRuntimeFilterBindingFactory::Create(
    uint32_t id, size_t producerCount, size_t bloomBytes,
    std::shared_ptr<TRuntimeContext> runtimeContext)
{
    (void)id;
    // Folding stops at a core's L2 share, or at 2 MiB where it is unknown. On an M5,
    // folding Q17's 2 MiB filter (20K keys) on to 32 KiB passed 4.6M more rows: +4% CPU,
    // +86% peak RSS (SF100).
    auto filter = std::make_shared<TRuntimeFilter>(std::move(runtimeContext),
        NScheduler::L2CacheBytesPerCore().value_or(TRuntimeFilter::DefaultBloomBytes),
        TRuntimeFilter::DefaultMaxKeys, bloomBytes);
    filter->SetProducerCount(producerCount);
    return TRuntimeFilterBinding{.Producer = filter, .Probe = std::move(filter)};
}

} // namespace NQdb
