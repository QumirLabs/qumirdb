#pragma once

#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <mutex>
#include <span>
#include <vector>

namespace NQdb {

struct TRuntimeContext;

// The runtime-filter kernel (qdb/kernel/join/runtime_filter.oz) implements
// every operation on filter contents; these are its entry points, in
// TKernelSlot::Fns order. C++ provides the storage and calls it once per batch.
inline constexpr std::array<const char*, 4> RuntimeFilterKernelEntrypoints = {
    "rf_build", "rf_publish", "rf_probe", "rf_insert"};

// Mirrors RuntimeFilterBuild in the kernel, which documents the fields.
struct TRuntimeFilterBuildState {
    enum class EMode : int64_t { Collecting, Deduplicating, Overflowing, Bloom };
    enum class EWant : int64_t { Nothing, CompactionStorage, BloomStorage, Insert };

    int64_t MaxKeys = 0;
    EMode Mode = EMode::Collecting;
    EWant Want = EWant::Nothing;
    uint64_t* Keys = nullptr;
    int64_t KeyCount = 0;
    uint8_t* SetCtrl = nullptr;
    uint64_t* SetSlots = nullptr;
    int64_t SetCapacity = 0;
    uint32_t* SortOrder = nullptr;
    uint64_t* SortKeys = nullptr;
    int64_t BloomWords = -1;
    int64_t StripeShift = 0;
    uint64_t* Queues = nullptr;
    int64_t* QueueCounts = nullptr;
    int64_t QueueRows = 0;
    int64_t Stripe = 0;
};

// The Bloom filter that all build lanes of a runtime filter in a process fill.
// The kernel has no atomics: lanes queue hashes per stripe, a range of blocks,
// and insert a full queue under that stripe's lock.
class TRuntimeFilterBloom {
public:
    // bytes rounds down to a power of two, or to 0 below one block.
    TRuntimeFilterBloom(std::shared_ptr<TRuntimeContext> runtimeContext, size_t bytes);

    size_t WordCount() const {
        return WordCount_;
    }
    size_t Stripes() const {
        return Stripes_;
    }
    // The stripe of block b is b >> StripeShift().
    int64_t StripeShift() const {
        return StripeShift_;
    }
    // Zeroes the words on the first call, before any lane inserts.
    void Allocate();
    // hashes all belong to stripe.
    void Insert(size_t stripe, std::span<const uint64_t> hashes);
    // The rest only once no lane inserts any more.
    bool Allocated() const {
        return !Words_.empty();
    }
    std::vector<uint64_t> Copy() const {
        return Words_;
    }
    std::vector<uint64_t> Take() {
        return std::move(Words_);
    }

private:
    struct alignas(64) TStripeLock {
        std::mutex Mutex;
    };

    std::shared_ptr<TRuntimeContext> RuntimeContext_;
    size_t WordCount_ = 0;
    size_t Stripes_ = 0;
    int64_t StripeShift_ = 0;
    std::unique_ptr<TStripeLock[]> Locks_;
    std::once_flag Allocated_;
    std::vector<uint64_t> Words_;
};

// The smallest and largest build value of one integer join key, which scans
// compare with row-group statistics. The join hash kernel's key-range entry
// widens it; Min > Max while no key was seen.
struct TRuntimeFilterKeyRange {
    int64_t Min = std::numeric_limits<int64_t>::max();
    int64_t Max = std::numeric_limits<int64_t>::min();
};

// A producer's contribution. A build lane's keys are in Hashes, or, once the
// exact set overflowed, in Bloom, its filter's shared Bloom in this process.
// For transfer to another fragment, BloomWords hold a copy of those words.
struct TRuntimeFilterPartial {
    std::vector<uint64_t> Hashes;
    std::vector<uint64_t> BloomWords;
    std::shared_ptr<TRuntimeFilterBloom> Bloom;
    // One per join key; empty when the producer did not track them.
    std::vector<TRuntimeFilterKeyRange> KeyRanges;
    bool ExactSetOverflowed = false;
    uint64_t BuildRows = 0;
    // The producers whose contributions this one merges.
    uint32_t Producers = 1;
};

// Filters may return false positives, never false negatives. Builders are
// task-local and share the Bloom filter; consumer tasks wait for the complete
// merged filter. runtimeContext must hold the runtime-filter kernel.
class TRuntimeFilterBuilder {
public:
    TRuntimeFilterBuilder(std::shared_ptr<TRuntimeContext> runtimeContext,
        size_t maxKeys, std::shared_ptr<TRuntimeFilterBloom> bloom);
    // An empty selection selects every row.
    void Add(std::span<const uint64_t> hashes, std::span<const uint8_t> selection = {});
    bool Overflowed() const { return State_.Mode == TRuntimeFilterBuildState::EMode::Bloom; }
    // Empty unless the lane tracks key ranges: then it sizes them, one per key,
    // and its key-range kernel widens them by each batch.
    std::vector<TRuntimeFilterKeyRange>& KeyRanges() {
        return KeyRanges_;
    }
    // Inserts the queued hashes first.
    TRuntimeFilterPartial TakePartial() &&;

private:
    void ProvideStorage(size_t rows);
    void InsertQueue(size_t stripe);

    std::shared_ptr<TRuntimeContext> RuntimeContext_;
    std::shared_ptr<TRuntimeFilterBloom> Bloom_;
    TRuntimeFilterBuildState State_;
    std::vector<uint64_t> Keys_;
    std::vector<uint8_t> SetCtrl_;
    std::vector<uint64_t> SetSlots_;
    std::vector<uint32_t> SortOrder_;
    std::vector<uint64_t> SortKeys_;
    std::vector<uint64_t> Queues_;
    std::vector<int64_t> QueueCounts_;
    std::vector<TRuntimeFilterKeyRange> KeyRanges_;
    uint64_t BuildRows_ = 0;
};

// Owned by a scheduler task, not a worker thread: tasks may migrate.
// Policy and counters have one writer and are read after execution finishes.
struct alignas(64) TRuntimeFilterProbeState {
    // The pause policy counts rows in units of a scan batch, the 2^18 rows its constants were
    // set in: a scan that probes a window at a time pauses as long as one that probes batches.
    static constexpr uint64_t PolicyBatchRows = 1 << 18;

    uint64_t ProbeRows = 0;
    uint64_t RejectedRows = 0;
    uint64_t SkippedProbeRows = 0;
    uint64_t PausedProbeRows = 0;
    // Row groups a scan lane skipped by the filter's key ranges.
    uint64_t SkippedRowGroups = 0;
    uint64_t SampleRows = 0;
    uint64_t SampleAccepted = 0;
    uint64_t PauseRows = 0;
    size_t PauseMultiplier = 0;

    void RecordBloomBatch(size_t rows, size_t accepted);
};

class IRuntimeFilterProducer {
public:
    virtual ~IRuntimeFilterProducer() = default;
    virtual TRuntimeFilterBuilder MakeBuilder() const = 0;
    // Once per lane at input EOF, before waiting for its output to drain, or
    // once per merged partial of several lanes.
    virtual void FinishProducer(TRuntimeFilterPartial&& partial) = 0;
};

// How a consumer takes its next batch.
enum class ERuntimeFilterBatch {
    Probe,
    // The filter is not ready or has no words: the batch passes.
    Skip,
    // The weak-filter policy pauses the probe: the batch passes.
    Pause,
};

class IRuntimeFilterProbe {
public:
    virtual ~IRuntimeFilterProbe() = default;
    // Auxiliary inputs wait for a complete filter or PassAll publication.
    virtual bool Ready() const = 0;
    // Created lazily by each consumer task after the filter is published.
    virtual std::shared_ptr<TRuntimeFilterProbeState> CreateProbeState();
    // How the next batch is taken, checked before allocating masks or computing hashes.
    virtual ERuntimeFilterBatch NextBatch(const TRuntimeFilterProbeState& state) const;
    // Takes the batch as NextBatch said, once its rows reach the filter: a batch dropped
    // before them neither counts nor spends a pause. rows counts its selected rows.
    virtual void CountBatch(TRuntimeFilterProbeState& state, size_t rows, ERuntimeFilterBatch batch) const;
    // Requires a batch taken as Probe, whose rows `selected` are: those `selection`
    // selects, all without one. Returns the number of accepted rows.
    // The hashes of unselected rows may hold any bits: they are read, but they
    // never decide an output.
    virtual size_t MayContainBatch(
        std::span<const uint64_t> hashes,
        std::span<uint8_t> output,
        TRuntimeFilterProbeState& state,
        size_t selected,
        std::span<const uint8_t> selection = {}) const = 0;
    // Once Ready(): one range per join key, or none when a producer did not
    // track them.
    virtual std::span<const TRuntimeFilterKeyRange> KeyRanges() const {
        return {};
    }
};

struct TRuntimeFilterBinding {
    std::shared_ptr<IRuntimeFilterProducer> Producer;
    std::shared_ptr<IRuntimeFilterProbe> Probe;
};

// IDs are query-scoped.
// runtimeContext belongs to the query and holds its runtime-filter kernel.
class IRuntimeFilterBindingFactory {
public:
    virtual ~IRuntimeFilterBindingFactory() = default;
    virtual TRuntimeFilterBinding Create(
        uint32_t id, size_t producerCount, size_t bloomBytes,
        std::shared_ptr<TRuntimeContext> runtimeContext) = 0;
};

struct TRuntimeFilterStats {
    uint64_t BuildRows = 0;
    uint64_t ProbeRows = 0;
    uint64_t RejectedRows = 0;
    uint64_t SkippedProbeRows = 0;
    uint64_t PausedProbeRows = 0;
    uint64_t SkippedRowGroups = 0;
    size_t BloomBytes = 0;
    size_t BloomSetBits = 0;
    size_t ExactKeys = 0;
    double ReadyLatencyMs = 0.0;
    bool Ready = false;
    bool BloomDisabled = false;
};

class TRuntimeFilter final : public IRuntimeFilterProducer, public IRuntimeFilterProbe {
public:
    static constexpr size_t DefaultMaxKeys = 1u << 14;
    static constexpr size_t DefaultBloomBytes = 2u << 20;

    // Publication folds the Bloom down to its keys while it is larger than
    // cacheBytes: a filter that fits the cache probes little faster smaller,
    // and passes more rows.
    explicit TRuntimeFilter(std::shared_ptr<TRuntimeContext> runtimeContext,
        size_t cacheBytes,
        size_t maxKeys = DefaultMaxKeys,
        size_t bloomBytes = DefaultBloomBytes);

    TRuntimeFilterBuilder MakeBuilder() const override {
        return TRuntimeFilterBuilder(RuntimeContext_, MaxKeys_, Bloom_);
    }

    // Configure before execution. A standalone filter defaults to one producer.
    void SetProducerCount(size_t producers);
    void FinishProducer(TRuntimeFilterPartial&& partial) override;
    std::shared_ptr<TRuntimeFilterProbeState> CreateProbeState() override;
    ERuntimeFilterBatch NextBatch(const TRuntimeFilterProbeState& state) const override;
    void CountBatch(TRuntimeFilterProbeState& state, size_t rows, ERuntimeFilterBatch batch) const override;
    size_t MayContainBatch(
        std::span<const uint64_t> hashes,
        std::span<uint8_t> output,
        TRuntimeFilterProbeState& state,
        size_t selected,
        std::span<const uint8_t> selection = {}) const override;
    std::span<const TRuntimeFilterKeyRange> KeyRanges() const override;

    bool Ready() const override { return Ready_.load(std::memory_order_acquire); }
    // Whether the filter came from the shared Bloom words rather than from the distinct hashes.
    bool UsesBloom() const { return Ready() && Data_.FromBloom; }
    void StartExecutionClock();
    // Only while execution is quiescent; probe counters are task-local.
    TRuntimeFilterStats StatsSnapshot() const;

private:
    // Written by the last producer, immutable after Ready_ is published.
    struct TPublishedData {
        // The Bloom words; none passes every key.
        std::vector<uint64_t> Words;
        bool FromBloom = false;
        // Valid even without Words: every producer contributed them.
        std::vector<TRuntimeFilterKeyRange> KeyRanges;
        TRuntimeFilterStats Stats;
    };

    void Publish();
    void BuildPublishedData();

    std::shared_ptr<TRuntimeContext> RuntimeContext_;
    size_t MaxKeys_;
    size_t CacheBytes_;
    std::shared_ptr<TRuntimeFilterBloom> Bloom_;
    std::vector<TRuntimeFilterPartial> Partials_;
    std::atomic<size_t> NextPartial_{0};
    std::atomic<size_t> PendingProducers_{0};
    TPublishedData Data_;
    std::atomic<bool> Ready_{false};
    std::mutex ProbeStatesMutex_;
    std::vector<std::shared_ptr<TRuntimeFilterProbeState>> ProbeStates_;
    std::chrono::steady_clock::time_point ExecutionStart_;
};

// The producer of a fragment's `producers` build lanes when other fragments
// probe the filter: merges their partials, copying the Bloom they share in
// `filter`, for the sinks and, if `forward`, also hands each partial to `filter`.
class TRuntimeFilterExport final : public IRuntimeFilterProducer {
public:
    TRuntimeFilterExport(std::shared_ptr<IRuntimeFilterProducer> filter, bool forward, size_t producers);

    TRuntimeFilterBuilder MakeBuilder() const override {
        return Filter_->MakeBuilder();
    }

    void FinishProducer(TRuntimeFilterPartial&& partial) override;
    // Every producer has finished its partial, at its input end.
    bool Complete() const {
        return Complete_.load(std::memory_order_acquire);
    }
    // A copy of the merge, from which a filter publishes what it would from
    // the merged partials.
    TRuntimeFilterPartial Merged() const;
    // In place of the merge when a producer may never deliver: a filter that
    // gets it passes every key.
    TRuntimeFilterPartial PassAll() const;

private:
    std::shared_ptr<IRuntimeFilterProducer> Filter_;
    bool Forward_;
    size_t Producers_;
    mutable std::mutex Mutex_;
    TRuntimeFilterPartial Merged_{.Producers = 0};
    std::atomic<bool> Complete_;
};

class TLocalRuntimeFilterBindingFactory final : public IRuntimeFilterBindingFactory {
public:
    TRuntimeFilterBinding Create(
        uint32_t id, size_t producerCount, size_t bloomBytes,
        std::shared_ptr<TRuntimeContext> runtimeContext) override;
};

} // namespace NQdb
