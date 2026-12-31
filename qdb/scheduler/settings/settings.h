#pragma once

#include <qdb/kernel/allocator.h>
#include <qdb/kernel/backend.h>
#include <qdb/scheduler/settings/settings_fwd.h>

#include <algorithm>
#include <cstddef>
#include <iosfwd>
#include <optional>
#include <string>
#include <string_view>
#include <thread>

namespace NQdb {
namespace NScheduler {

enum class EExecutionMode {
    SingleThreadedScheduler = 0,
    ThreadedScheduler = 1,
};

// The names the command lines and the config accept, next to each enum.
inline constexpr std::string_view ExecutionModeNames = "single, threaded";

inline std::optional<EExecutionMode> ParseExecutionMode(std::string_view name) {
    if (name == "single") return EExecutionMode::SingleThreadedScheduler;
    if (name == "threaded") return EExecutionMode::ThreadedScheduler;
    return std::nullopt;
}

enum class EScanSplitStrategy {
    Auto = 0,
    SerialRead = 1,
};

inline constexpr std::string_view ScanSplitStrategyNames = "auto, serial_read";

inline std::optional<EScanSplitStrategy> ParseScanSplitStrategy(std::string_view name) {
    if (name == "auto") return EScanSplitStrategy::Auto;
    if (name == "serial_read") return EScanSplitStrategy::SerialRead;
    return std::nullopt;
}

struct TSchedulerSettings {
    EExecutionMode Mode = EExecutionMode::ThreadedScheduler;
    // hardware_concurrency may be unknown (zero); always keep one worker.
    size_t WorkerCount = std::max(1u, std::thread::hardware_concurrency());
    // The width that lowering and scan splitting cut a plan for; 0 means WorkerCount.
    size_t PlanWidth = 0;
    size_t EffectivePlanWidth() const {
        return std::max<size_t>(PlanWidth != 0 ? PlanWidth : WorkerCount, 1);
    }
    // Period of the compute actor's TComputeStatus to the query actor. A query actor on another
    // node that answers none of 10 in a row is lost: the compute actor stops its graph.
    size_t StatusPeriodMs = 1000;
    // Process-wide: qdb and qdbd also pass it to SetArrowMemoryPool at startup. Extent keeps
    // freed batch buffers mapped, where glibc malloc gives them back and faults them in again.
    // Outside Linux it is the system allocator.
    EMemoryAllocator MemoryAllocator = EMemoryAllocator::Extent;
};

// Flow control of one remote stream between qdbd nodes, in serialized bytes;
// see TRemoteStreamLimits. WindowChunks also sizes the receiving inbox, so keep
// these equal on every node.
struct TTransportSettings {
    size_t OutboxRowSets = 64;
    size_t OutboxBytes = 32 << 20;
    size_t ChunkBytes = 256 << 10;
    size_t WindowBytes = 2 << 20;
    size_t WindowChunks = 16;
};

struct TQueueSettings {
    // Rowset slots per connection lane. Depth 1 ping-pongs producer/consumer on
    // every batch; a small buffer lets a producer run ahead, cutting
    // handoff/scheduling overhead with negligible memory cost. Override with
    // [queue] depth.
    size_t RowsetCapacityPerLane = 4;
    bool EnableDebugCounters = false;
};

struct TScanSplitSettings {
    EScanSplitStrategy Strategy = EScanSplitStrategy::Auto;
    // Zero selects a per-source limit from scan size, workers and consumers.
    // A positive value is an explicit cap, including 1 for a serial scan.
    size_t MaxScanTasks = 0;
    size_t TargetRowsPerTask = 1024 * 1024;
    // Lanes of a split scan take morsels of whole row groups with at least this
    // many rows from a queue of their node; 0 pins every split to its lane.
    // One parquet reader batch: a smaller morsel would cut batches short.
    size_t MorselRows = 1 << 18;
};

struct TScanSettings {
    // Read the string columns whose chunks are all dictionary-encoded as codes into their
    // dictionaries (DictString); filters, projections and aggregates read the codes, and a
    // stage before the first other reader decodes them.
    bool DictionaryStrings = true;
};

// Which hash table an inner equi-join with a fixed build side uses. Row is the
// arena of build rows behind a salted pointer table (kernel/join/join_rows.oz);
// Symmetric is the symmetric Robin Hood table with per-key row-id buckets.
enum class EJoinTableKind {
    Row = 0,
    Symmetric = 1,
};

// The names the config accepts.
inline constexpr std::string_view JoinTableKindNames = "row, symmetric";

inline std::optional<EJoinTableKind> ParseJoinTableKind(std::string_view name) {
    if (name == "row") return EJoinTableKind::Row;
    if (name == "symmetric") return EJoinTableKind::Symmetric;
    return std::nullopt;
}

struct TJoinSettings {
    EJoinTableKind Table = EJoinTableKind::Row;
};

struct THashShuffleSettings {
    size_t PartitionCount = 0;
    size_t MaxPartitionCount = 0;
    size_t TargetOutputBatchRows = 16 * 1024;
    size_t MaxOutputBatchRows = 64 * 1024;
};

// Which layout the hash table of a grouped aggregate task has. Swiss is the
// swiss table, with one array per state word. Row keeps the key and the
// states of a group in one arena row behind salted entries
// (kernel/aggregation/aggregation_rows.oz). Auto starts every task swiss and
// moves its table to rows when it must grow past the size from which rows are
// faster. Aggregates with string keys or states, and those with groups over
// an empty input, have only the swiss table.
enum class EAggregateTableKind {
    Auto = 0,
    Swiss = 1,
    Row = 2,
};

// The names the config accepts.
inline constexpr std::string_view AggregateTableKindNames = "auto, swiss, row";

inline std::optional<EAggregateTableKind> ParseAggregateTableKind(std::string_view name) {
    if (name == "auto") {
        return EAggregateTableKind::Auto;
    }
    if (name == "swiss") {
        return EAggregateTableKind::Swiss;
    }
    if (name == "row") {
        return EAggregateTableKind::Row;
    }
    return std::nullopt;
}

inline std::string_view AggregateTableKindName(EAggregateTableKind kind) {
    switch (kind) {
        case EAggregateTableKind::Auto:
            return "auto";
        case EAggregateTableKind::Swiss:
            return "swiss";
        case EAggregateTableKind::Row:
            return "row";
    }
    return "unknown";
}

// Lowering of an ungrouped or global aggregate over a parallel input: the
// partial->gather->combine cascade, one gathered aggregate, or a choice per
// aggregate from the estimated input size (ShouldCascadeGlobalAggregate).
enum class EGlobalCascadeMode {
    Auto = 0,
    On = 1,
    Off = 2,
};

// `true` and `false` keep the spelling of the former boolean key.
inline constexpr std::string_view GlobalCascadeModeNames = "auto, true, false";

inline std::optional<EGlobalCascadeMode> ParseGlobalCascadeMode(std::string_view name) {
    if (name == "auto") {
        return EGlobalCascadeMode::Auto;
    }
    if (name == "true") {
        return EGlobalCascadeMode::On;
    }
    if (name == "false") {
        return EGlobalCascadeMode::Off;
    }
    return std::nullopt;
}

inline std::string_view GlobalCascadeModeName(EGlobalCascadeMode mode) {
    switch (mode) {
        case EGlobalCascadeMode::Auto:
            return "auto";
        case EGlobalCascadeMode::On:
            return "true";
        case EGlobalCascadeMode::Off:
            return "false";
    }
    return "unknown";
}

struct TAggregateSettings {
    // Auto cascades when the estimated input is at least PartialMinInputRows.
    EGlobalCascadeMode CascadeGlobal = EGlobalCascadeMode::Auto;

    // Insert a partition-local partial aggregate before a repartition exchange
    // when statistics predict enough row reduction. Partial and final stages
    // are explicit so the same plan can later be placed on different workers.
    bool EnablePartial = true;
    size_t PartialMinInputRows = 1024 * 1024;
    size_t PartialMinReductionFactor = 8;

    // Every partial aggregate judges its own reduction at run time, per lane,
    // whatever statistics the planner had: once a lane has more groups than
    // max(its rows so far, PartialSampleRows) / PartialMinReductionFactor, it
    // stops hashing and hands its rows through as single-row partial states.
    // Statistics only decide whether the planner inserts the partial stage. Its
    // table emits its groups and restarts empty at PartialMaxGroups groups, so
    // one lane's table stays bounded whatever the input.
    size_t PartialSampleRows = 1 << 20;
    size_t PartialMaxGroups = 1 << 20;

    EAggregateTableKind Table = EAggregateTableKind::Auto;
};

// Lowering of a window: hash partitions by its PARTITION BY keys, or key ranges
// of its sort key (wiki Window-parallelism).
enum class EWindowRangeMode {
    Auto = 0,
    On = 1,
    Off = 2,
};

inline constexpr std::string_view WindowRangeModeNames = "auto, true, false";

inline std::optional<EWindowRangeMode> ParseWindowRangeMode(std::string_view name) {
    if (name == "auto") {
        return EWindowRangeMode::Auto;
    }
    if (name == "true") {
        return EWindowRangeMode::On;
    }
    if (name == "false") {
        return EWindowRangeMode::Off;
    }
    return std::nullopt;
}

inline std::string_view WindowRangeModeName(EWindowRangeMode mode) {
    switch (mode) {
        case EWindowRangeMode::Auto:
            return "auto";
        case EWindowRangeMode::On:
            return "true";
        case EWindowRangeMode::Off:
            return "false";
    }
    return "unknown";
}

struct TWindowSettings {
    // Auto takes key ranges for an input of at least RangeMinRows estimated
    // rows whose partitions are too few to spread over the window tasks.
    EWindowRangeMode RangePartition = EWindowRangeMode::Auto;
    size_t RangeMinRows = 1024 * 1024;
};

// Caps on the state a stream query keeps, in entries per task; past one the query
// fails (wiki Stream-correctness-plan, stage 7). Event time that stalls while new
// groups or keys arrive would grow them without bound.
struct TStreamSettings {
    // Groups in all open windows of one windowed aggregate task.
    size_t MaxWindowGroups = 1 << 24;
    // Dedup keys of one scan lane (TPartitionWatermark).
    size_t MaxDedupKeys = 1 << 22;
};

struct TJitSettings {
    // Persistent cache of compiled kernel dependencies; empty disables it.
    std::string CacheDir;
    // Write perf jitdump records of the linked kernels (Linux).
    bool Perf = false;
};

struct TKernelSettings {
    EKernelBackend Backend = EKernelBackend::Llvm;
};

struct TInstrumentationSettings {
    // Disabled by default. Applications may opt in and provide the destination
    // explicitly; the execution library never reads process environment state.
    bool RowGroupPredicate = false;
    bool Operators = false;
    std::ostream* Output = nullptr;
};

struct TSettings {
    TSchedulerSettings Scheduler;
    TTransportSettings Transport;
    TQueueSettings Queue;
    TScanSplitSettings ScanSplit;
    TScanSettings Scan;
    THashShuffleSettings HashShuffle;
    TJoinSettings Join;
    TAggregateSettings Aggregate;
    TWindowSettings Window;
    TStreamSettings Stream;
    TJitSettings Jit;
    TKernelSettings Kernel;
    TInstrumentationSettings Instrumentation;
};

} // namespace NScheduler
} // namespace NQdb
