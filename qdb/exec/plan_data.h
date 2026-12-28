#pragma once

#include <qdb/io/lateness.h>
#include <qdb/io/rowset_ops.h>
#include <qdb/io/value_type.h>
#include <qdb/plan/ops/join_type.h>
#include <qdb/plan/ops/sort_key.h>

#include <algorithm>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <limits>
#include <numeric>
#include <optional>
#include <variant>
#include <vector>

namespace NQdb {

// Plain data that rebuilds operator processes from their kernel slots. The
// graph spec carries it, so this header does not include the kernel compiler.

// What a filter process needs besides its kernel, so it can be rebuilt later.
struct TFilterPlanData {
    // Input columns kept in output order; nullopt keeps all of them.
    std::optional<std::vector<int32_t>> KeptInputColumns;

    void Fields(this auto& self, auto& v)
    {
        v(self.KeptInputColumns);
    }
};

// The words of a filter step (kernel/state/pipeline.oz): the count of kept
// input columns, -1 to keep all of them, then their indices.
inline std::vector<int64_t> FilterStageWords(
    const std::optional<std::vector<int32_t>>& keptInputColumns)
{
    if (!keptInputColumns) {
        return {-1};
    }
    std::vector<int64_t> words{static_cast<int64_t>(keptInputColumns->size())};
    words.insert(words.end(), keptInputColumns->begin(), keptInputColumns->end());
    return words;
}

// One output column: either a zero-copy reference to an input column (ident
// projection) or a computed column filled by the project kernel.
struct TProjectColumn {
    bool Computed = false;
    // Ident: index into the input batch's columns.
    // Computed: index into the flat computed-buffer list.
    int32_t Index = 0;

    void Fields(this auto& self, auto& v)
    {
        v(self.Computed);
        v(self.Index);
    }
};

// What a project stage needs besides its kernel, so it can be rebuilt later.
struct TProjectPlanData {
    std::vector<TProjectColumn> Columns;
    std::vector<size_t> ComputedWidths;
    std::vector<bool> ComputedIsString;
    std::vector<bool> ComputedIsNullable;

    void Fields(this auto& self, auto& v)
    {
        v(self.Columns);
        v(self.ComputedWidths);
        v(self.ComputedIsString);
        v(self.ComputedIsNullable);
    }
};

// The words of a project step (kernel/state/pipeline.oz): the counts of output
// and computed columns, per output column its input index or -(computed index + 1), then per
// computed column its width and flags (1 string, 2 nullable).
inline std::vector<int64_t> ProjectStageWords(const TProjectPlanData& plan)
{
    std::vector<int64_t> words{
        static_cast<int64_t>(plan.Columns.size()),
        static_cast<int64_t>(plan.ComputedWidths.size()),
    };
    for (const auto& column : plan.Columns) {
        words.push_back(column.Computed ? -(static_cast<int64_t>(column.Index) + 1) : column.Index);
    }
    for (size_t k = 0; k < plan.ComputedWidths.size(); ++k) {
        words.push_back(static_cast<int64_t>(plan.ComputedWidths[k]));
        words.push_back((plan.ComputedIsString[k] ? 1 : 0) | (plan.ComputedIsNullable[k] ? 2 : 0));
    }
    return words;
}

struct TSortColumnRef {
    int32_t Index = 0;
    TValueType Value;

    void Fields(this auto& self, auto& v)
    {
        v(self.Index);
        v(self.Value);
    }
};

// What a sort or top-sort needs besides its kernel, so it can be rebuilt later.
struct TSortPlanData {
    // Index of the sort kernel in the sink (0 without a sink).
    uint32_t Kernel = 0;
    // KernelParams.Words of the stage (SortStageWords).
    std::vector<int64_t> Words;

    void Fields(this auto& self, auto& v)
    {
        v(self.Kernel);
        v(self.Words);
    }
};

// What a merge of sorted runs needs; it has no kernel.
struct TSortMergePlanData {
    // One per column of the runs.
    std::vector<TValueLayout> OutputLayouts;
    std::vector<TSortKey> Keys;
    std::vector<TSortColumnRef> KeyColumns;

    void Fields(this auto& self, auto& v)
    {
        v(self.OutputLayouts);
        v(self.Keys);
        v(self.KeyColumns);
    }
};

// What a window process needs besides its kernel, so it can be rebuilt later.
struct TWindowPlanData {
    // Index of the window kernel in the sink (0 without a sink).
    uint32_t Kernel = 0;
    // KernelParams.Words of the stage (WindowStageWords).
    std::vector<int64_t> Words;
    // The columns of the range scheme's carries; empty without its entries.
    std::vector<TValueLayout> CarryLayouts;

    void Fields(this auto& self, auto& v)
    {
        v(self.Kernel);
        v(self.Words);
        v(self.CarryLayouts);
    }
};

// What a HOP task (scheduler/tasks/hop.h) needs besides its kernel. Window n covers
// the times [Offset + n * Slide, Offset + n * Slide + Size), n >= 0.
struct THopPlanData {
    // Index of the HOP kernel in the sink (0 without a sink).
    uint32_t Kernel = 0;
    int64_t TimeColumn = 0;
    // Signed, Unsigned, Date or Timestamp; $window_start has this type, never NULL.
    TValueType Time;
    // One per input column: a fixed-width value or a plain string.
    std::vector<TValueLayout> Layouts;
    // The input columns a window carries, in order; $window_start follows them when
    // WindowStart. The time column is read whether carried or not.
    std::vector<int64_t> Outputs;
    bool WindowStart = false;
    uint64_t Slide = 1;
    uint64_t Size = 1;
    uint64_t Offset = 0;

    void Fields(this auto& self, auto& v)
    {
        v(self.Kernel);
        v(self.TimeColumn);
        v(self.Time);
        v(self.Layouts);
        v(self.Outputs);
        v(self.WindowStart);
        v(self.Slide);
        v(self.Size);
        v(self.Offset);
    }
};

// The plain data of a compiled aggregate kernel: the planner sizes its table
// from it.
struct TAggregateKernelMeta {
    // The i64 state words of a group, one swiss state array each.
    size_t StateWords = 0;
    // Bytes of a group in the row layout, or 0 when the kernel has none: the
    // spec does not ask for it (TOperatorKernelSpec::AggregateRowLayout), or
    // its key or a reducer holds a string.
    int64_t RowBytes = 0;
    std::vector<int64_t> StringMetadataBuffers;
    // Index of the aggregate kernel in the sink (0 without a sink).
    uint32_t Kernel = 0;
};

// The layouts of the aggregate hash table: the swiss table, with one array per
// state word, or the row layout (kernel/aggregation/aggregation_rows.oz),
// which keeps the key and the states of a group in one arena row.
enum class EAggregateTableLayout {
    Swiss,
    Row,
};

// How the table of one aggregate task starts and when it changes layout;
// PlanAggregateTable (planner_helpers.h) chooses it.
struct TAggregateTablePlan {
    EAggregateTableLayout Layout = EAggregateTableLayout::Swiss;
    // Swiss slots, rounded up to a power of two of at least 8.
    int64_t InitialCapacity = 8;
    // The groups a table that starts in the row layout has entries for.
    int64_t InitialGroups = 0;
    // A swiss table that must grow while it holds this many groups or more
    // moves to the row layout instead; 0 keeps it swiss.
    int64_t RowSwitchGroups = 0;
    // The groups that move sizes the row entries for, when that is more than
    // twice the groups it moves; 0 sizes them for twice the groups.
    int64_t RowExpectedGroups = 0;

    void Fields(this auto& self, auto& v)
    {
        v(self.Layout);
        v(self.InitialCapacity);
        v(self.InitialGroups);
        v(self.RowSwitchGroups);
        v(self.RowExpectedGroups);
    }
};

// The words of an aggregate stage (KernelParams.Words, kernel/state/aggregate.oz):
// the layout (0 swiss, 1 rows), the fields of the plan in order, then the count
// and the indices of the string metadata buffers, which the hash instrumentation
// measures. The swiss slots are rounded up to a power of two of at least 8, as
// aht_init requires.
inline std::vector<int64_t> AggregateStageWords(
    const TAggregateTablePlan& plan, const std::vector<int64_t>& stringBuffers)
{
    const auto slots = std::bit_ceil(
        static_cast<uint64_t>(std::max<int64_t>(plan.InitialCapacity, 8)));
    std::vector<int64_t> words{
        plan.Layout == EAggregateTableLayout::Row ? 1 : 0,
        static_cast<int64_t>(slots),
        plan.InitialGroups,
        plan.RowSwitchGroups,
        plan.RowExpectedGroups,
        static_cast<int64_t>(stringBuffers.size()),
    };
    words.insert(words.end(), stringBuffers.begin(), stringBuffers.end());
    return words;
}

// The words of a grouping-sets stage (kernel/state/aggregate.oz) whose sets
// list their columns among the first `keys`. The sets go out by descending
// size; a set folds the groups of its smallest superset that goes out before
// it, the smallest-parent rule, or else the input rows with `plan`.
inline std::vector<int64_t> GroupingSetsStageWords(
    const std::vector<std::vector<size_t>>& sets,
    size_t keys,
    const TAggregateTablePlan& plan,
    const std::vector<int64_t>& stringBuffers,
    const TAggregateTablePlan& mergePlan,
    const std::vector<int64_t>& mergeStringBuffers)
{
    std::vector<size_t> order(sets.size());
    std::iota(order.begin(), order.end(), size_t{0});
    std::ranges::stable_sort(order, std::ranges::greater{}, [&](size_t set) { return sets[set].size(); });
    auto sorted = sets;
    for (auto& columns : sorted) {
        std::ranges::sort(columns);
    }
    const auto input = AggregateStageWords(plan, stringBuffers);
    const auto merge = AggregateStageWords(mergePlan, mergeStringBuffers);
    std::vector<int64_t> words{
        static_cast<int64_t>(sets.size()), static_cast<int64_t>(keys), static_cast<int64_t>(input.size())};
    for (size_t i = 0; i < order.size(); ++i) {
        const size_t set = order[i];
        std::optional<size_t> parent;
        for (size_t j = 0; j < i; ++j) {
            const size_t candidate = order[j];
            if (std::ranges::includes(sorted[candidate], sorted[set])
                && (!parent || sets[candidate].size() < sets[*parent].size()))
            {
                parent = candidate;
            }
        }
        words.push_back(static_cast<int64_t>(set));
        words.push_back(parent ? static_cast<int64_t>(*parent) : -1);
        words.push_back(static_cast<int64_t>(sets[set].size()));
        for (size_t key = 0; key < keys; ++key) {
            words.push_back(std::ranges::find(sets[set], key) != sets[set].end() ? 1 : 0);
        }
    }
    words.insert(words.end(), input.begin(), input.end());
    words.insert(words.end(), merge.begin(), merge.end());
    return words;
}

// When a partial aggregate stops hashing and when it empties its table.
struct TPartialAggregatePolicy {
    // The least rows the reduction of a lane is judged by.
    uint64_t SampleRows = 128 * 1024;
    // Rows per group below which hashing does not pay for itself: the
    // remaining rows pass through as single-row partial states.
    uint64_t MinReduction = 8;
    // Groups at which the table emits its groups and restarts empty.
    int64_t MaxGroups = 1 << 20;

    void Fields(this auto& self, auto& v)
    {
        v(self.SampleRows);
        v(self.MinReduction);
        v(self.MaxGroups);
    }
};

// The words of a partial aggregate (kernel/state/aggregate.oz): the policy,
// 1 when its pipeline can hand rows through, then the words of its aggregate.
inline std::vector<int64_t> PartialAggregateStageWords(
    const TPartialAggregatePolicy& policy,
    const TAggregateTablePlan& plan,
    const std::vector<int64_t>& stringBuffers,
    bool passThrough)
{
    std::vector<int64_t> words{
        static_cast<int64_t>(policy.SampleRows),
        static_cast<int64_t>(policy.MinReduction),
        policy.MaxGroups,
        passThrough ? 1 : 0,
    };
    const auto aggregate = AggregateStageWords(plan, stringBuffers);
    words.insert(words.end(), aggregate.begin(), aggregate.end());
    return words;
}

// The window of a windowed final aggregate: the input column of its first key, which
// holds the HOP window start, and the width of that column in bytes. A start is never
// negative, so the kernel reads a signed column as unsigned. Late is the `late` of the
// stream that HOP's time comes from: what a row of a closed window does. MaxGroups is
// stream:max_window_groups, the groups its open windows may hold together. Time is the kind
// of HOP's time column, by which the error of MaxGroups prints the window bound.
struct TAggregateWindow {
    int64_t Column = 0;
    int64_t Width = 8;
    ELateRows Late = ELateRows::Fail;
    int64_t MaxGroups = std::numeric_limits<int64_t>::max();
    EValueKind Time = EValueKind::Signed;

    void Fields(this auto& self, auto& v)
    {
        v(self.Column);
        v(self.Width);
        v(self.Late);
        v(self.MaxGroups);
        v(self.Time);
    }
};

// The words of a windowed aggregate (kernel/state/aggregate.oz): its window, 1 when it
// drops a late row, its most groups, the kind of its time, then the words of the aggregate
// of a window.
inline std::vector<int64_t> WindowedAggregateStageWords(
    const TAggregateWindow& window,
    const TAggregateTablePlan& plan,
    const std::vector<int64_t>& stringBuffers)
{
    std::vector<int64_t> words{window.Column, window.Width, window.Late == ELateRows::Drop ? 1 : 0,
        window.MaxGroups, static_cast<int64_t>(window.Time)};
    const auto aggregate = AggregateStageWords(plan, stringBuffers);
    words.insert(words.end(), aggregate.begin(), aggregate.end());
    return words;
}

// A step of a pipeline (kernel/state/pipeline.oz).
using TPipelineStep = std::variant<TFilterPlanData, TProjectPlanData>;

// The aggregate a pipeline ends in: its table, for the partial phase of a grouped
// cascade its policy and the project its tail hands rows through with, and for a
// final aggregate per HOP window, which takes watermarks, its window.
struct TPipelineSink {
    std::vector<int64_t> StringMetadataBuffers;
    TAggregateTablePlan Table;
    std::optional<TPartialAggregatePolicy> Partial;
    std::optional<TProjectPlanData> PassThrough;
    std::optional<TAggregateWindow> Window;

    void Fields(this auto& self, auto& v)
    {
        v(self.StringMetadataBuffers);
        v(self.Table);
        v(self.Partial);
        v(self.PassThrough);
        v(self.Window);
    }
};

// What a pipeline needs besides its kernel. It runs a batch in windows of
// WindowRows rows, slicing the input columns by their layout codes: a width in
// bytes, 0 for a bitmap, -1 for a string. The rows no aggregate takes are packed
// into columns of OutputLayouts.
struct TPipelinePlan {
    int64_t WindowRows = 0;
    std::vector<int64_t> InputLayouts;
    std::vector<int64_t> OutputLayouts;
    std::vector<TPipelineStep> Steps;
    std::optional<TPipelineSink> Sink;

    void Fields(this auto& self, auto& v)
    {
        v(self.WindowRows);
        v(self.InputLayouts);
        v(self.OutputLayouts);
        v(self.Steps);
        v(self.Sink);
    }
};

// The words of a pipeline (kernel/state/pipeline.oz): the window rows, the
// count and the layout codes of the input columns, then of the output columns,
// the count of parts, then per part, the steps, the sink and its tail, the
// count of its words and its words.
inline std::vector<int64_t> PipelineStageWords(const TPipelinePlan& plan)
{
    std::vector<std::vector<int64_t>> parts;
    for (const auto& step : plan.Steps) {
        if (const auto* filter = std::get_if<TFilterPlanData>(&step)) {
            parts.push_back(FilterStageWords(filter->KeptInputColumns));
        } else {
            parts.push_back(ProjectStageWords(std::get<TProjectPlanData>(step)));
        }
    }
    if (plan.Sink) {
        const auto& sink = *plan.Sink;
        if (sink.Partial) {
            parts.push_back(PartialAggregateStageWords(
                *sink.Partial, sink.Table, sink.StringMetadataBuffers, sink.PassThrough.has_value()));
        } else if (sink.Window) {
            parts.push_back(WindowedAggregateStageWords(*sink.Window, sink.Table, sink.StringMetadataBuffers));
        } else {
            parts.push_back(AggregateStageWords(sink.Table, sink.StringMetadataBuffers));
        }
        if (sink.PassThrough) {
            parts.push_back(ProjectStageWords(*sink.PassThrough));
        }
    }
    std::vector<int64_t> words{plan.WindowRows, static_cast<int64_t>(plan.InputLayouts.size())};
    words.insert(words.end(), plan.InputLayouts.begin(), plan.InputLayouts.end());
    words.push_back(static_cast<int64_t>(plan.OutputLayouts.size()));
    words.insert(words.end(), plan.OutputLayouts.begin(), plan.OutputLayouts.end());
    words.push_back(static_cast<int64_t>(parts.size()));
    for (const auto& part : parts) {
        words.push_back(static_cast<int64_t>(part.size()));
        words.insert(words.end(), part.begin(), part.end());
    }
    return words;
}

// What an aggregate-hash dispatch needs besides its kernel slot.
struct TAggregateHashPlanData {
    // Index of the hash kernel in the sink (0 without a sink).
    uint32_t Kernel = 0;
    std::vector<int64_t> KeyColumns;

    void Fields(this auto& self, auto& v)
    {
        v(self.Kernel);
        v(self.KeyColumns);
    }
};

// One side of a join hash kernel: entry 0 hashes the left keys, entry 1 the
// right ones.
struct TJoinHashPlanData {
    // Index of the join hash kernel in the sink (0 without a sink).
    uint32_t Kernel = 0;
    uint32_t Entry = 0;
    std::vector<int64_t> KeyColumns;

    void Fields(this auto& self, auto& v)
    {
        v(self.Kernel);
        v(self.Entry);
        v(self.KeyColumns);
    }
};

// The input a join builds its table on; Auto builds both adaptively.
enum class EJoinBuildSide { Auto, Left, Right };

// The plain data of a compiled hash join stage (TJoinKernels without its slot).
struct TJoinKernelMeta {
    std::vector<int64_t> LeftKeyColumns;
    std::vector<int64_t> RightKeyColumns;
    // Index of the join kernel in the sink (0 without a sink).
    uint32_t Kernel = 0;

    void Fields(this auto& self, auto& v)
    {
        v(self.LeftKeyColumns);
        v(self.RightKeyColumns);
        v(self.Kernel);
    }
};

// The words of a hash join stage (KernelParams.Words, kernel/state/join.oz): its
// kind (0 inner, 1 LEFT/RIGHT/FULL, 2 LEFT SEMI/ANTI), its build side (0 none,
// 1 left, 2 right), the key count, then the left and the right key columns. An
// outer join streams only against its preserved side, whose matched marks give
// the unmatched rows: one that builds its null-supplying side, which the row
// join table serves, and FULL take the symmetric build here.
inline std::vector<int64_t> JoinStageWords(
    const TJoinKernelMeta& kernels, EJoinType type, EJoinBuildSide buildSide)
{
    int64_t kind = 0;
    if (type == EJoinType::Left || type == EJoinType::Right || type == EJoinType::Full) {
        kind = 1;
    } else if (type == EJoinType::LeftSemi || type == EJoinType::LeftAnti) {
        kind = 2;
    }
    int64_t build = 0;
    if (buildSide == EJoinBuildSide::Left && type != EJoinType::Right && type != EJoinType::Full) {
        build = 1;
    } else if (buildSide == EJoinBuildSide::Right && type != EJoinType::Left && type != EJoinType::Full) {
        build = 2;
    }
    std::vector<int64_t> words{kind, build, static_cast<int64_t>(kernels.LeftKeyColumns.size())};
    words.insert(words.end(), kernels.LeftKeyColumns.begin(), kernels.LeftKeyColumns.end());
    words.insert(words.end(), kernels.RightKeyColumns.begin(), kernels.RightKeyColumns.end());
    return words;
}

// The words of a nested-loop join stage (KernelParams.Words,
// kernel/state/cross_join.oz): the streamed input, whether a left row without a
// match makes an output row, and the rows of an output batch.
inline std::vector<int64_t> CrossJoinStageWords(EJoinType type, bool streamRight, int64_t batchRows) {
    const bool padsLeft =
        type == EJoinType::Left || type == EJoinType::Full || type == EJoinType::LeftAnti;
    return {streamRight ? 1 : 0, padsLeft ? 1 : 0, batchRows};
}

// The plain data of a compiled row join stage (TRowJoinKernels without its slot).
struct TRowJoinKernelMeta {
    std::vector<int64_t> BuildKeyColumns;
    std::vector<int64_t> ProbeKeyColumns;
    // InstrumentationColumnWidths of the probe input, which size a held batch.
    std::vector<int64_t> ProbeWidths;
    // Index of the row join kernel in the sink (0 without a sink).
    uint32_t Kernel = 0;

    void Fields(this auto& self, auto& v)
    {
        v(self.BuildKeyColumns);
        v(self.ProbeKeyColumns);
        v(self.ProbeWidths);
        v(self.Kernel);
    }
};

// The words of a row join stage (KernelParams.Words, kernel/state/row_join.oz):
// the build port, the probe bytes it may hold while it builds, the key count, the
// build and the probe key columns, then the widths of the probe columns.
inline std::vector<int64_t> RowJoinStageWords(
    const TRowJoinKernelMeta& kernels, EJoinBuildSide buildSide, uint64_t probeHoldBytes)
{
    std::vector<int64_t> words{
        buildSide == EJoinBuildSide::Left ? 0 : 1,
        static_cast<int64_t>(probeHoldBytes),
        static_cast<int64_t>(kernels.BuildKeyColumns.size()),
    };
    words.insert(words.end(), kernels.BuildKeyColumns.begin(), kernels.BuildKeyColumns.end());
    words.insert(words.end(), kernels.ProbeKeyColumns.begin(), kernels.ProbeKeyColumns.end());
    words.insert(words.end(), kernels.ProbeWidths.begin(), kernels.ProbeWidths.end());
    return words;
}

} // namespace NQdb
