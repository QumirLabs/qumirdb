#pragma once

#include <qdb/exec/join_exec.h>
#include <qdb/exec/sort_exec.h>
#include <qdb/exec/window_exec.h>
#include <qdb/kernel/compiler.h>
#include <qdb/plan/ops/aggregate.h>
#include <qdb/plan/ops/filter.h>
#include <qdb/plan/ops/join.h>
#include <qdb/plan/ops/project.h>
#include <qdb/plan/ops/source.h>
#include <qdb/plan/ops/sort.h>
#include <qdb/plan/ops/window.h>
#include <qdb/scheduler/settings/settings.h>

#include <cstdint>
#include <iosfwd>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_set>
#include <vector>

namespace NQdb {


struct TFilterColumnPlan {
    NQumir::NAst::TTypePtr OutputType = nullptr;
    std::optional<std::vector<int32_t>> KeptInputColumns;
};

// Compilation-free filter output layout shared by native execution and the
// typed exec-plan builder.
TFilterColumnPlan BuildFilterColumnPlan(
    NQumir::NAst::TTypeFactory& types,
    const TFilterOperator& filter,
    const NQumir::NAst::TTypePtr& inputType);

// Estimate a power-of-two Robin Hood table capacity from group-key NDVs.
// partitionCount is the number of disjoint tables that will share the groups;
// use one for a semantic/browser aggregate that owns the complete input.
int64_t EstimateAggregateInitialCapacity(
    const TAggregateOperator& aggregate,
    size_t partitionCount = 1);

// Estimate the number of output groups from input row count and group-key
// NDVs. Returns nullopt when any key lacks usable statistics.
std::optional<uint64_t> EstimateAggregateGroupCount(
    const TAggregateOperator& aggregate);

// The groups the tables of an aggregate are sized for: the estimate above, or
// the optimizer's row estimate of the aggregate when a key has no statistics.
std::optional<uint64_t> EstimateAggregateGroupsForSizing(
    const TAggregateOperator& aggregate);

// What the table of one aggregate task is sized and laid out for when the
// groups of `aggregate` are split among partitionCount tasks.
struct TAggregateTaskEstimate {
    // EstimateAggregateInitialCapacity: the swiss slots for the task's groups
    // within a byte budget.
    int64_t InitialCapacity = 8;
    // The estimated groups of one task, at most its input rows; nullopt
    // without statistics.
    std::optional<uint64_t> Groups;
};

TAggregateTaskEstimate EstimateAggregateTask(
    const TAggregateOperator& aggregate,
    size_t partitionCount);

// The groups from which the table of a task is faster in the row layout
// (kernel/aggregation/aggregation_rows.oz) than in the swiss table, for rows
// of rowBytes bytes and stateWords state words, at least one.
int64_t AggregateRowLayoutMinGroups(int64_t rowBytes, size_t stateWords);

// Whether the kernels of `aggregate` are built with the row layout under
// `table`: always under Row, never under Swiss, and under Auto when the
// aggregate has state words, which a grouping without aggregates (DISTINCT,
// the dedup of COUNT(DISTINCT x) or of an IN subquery) has not.
bool AggregateMayUseRowLayout(NScheduler::EAggregateTableKind table, const TAggregateOperator& aggregate);

// The table of one aggregate task. Under EAggregateTableKind::Auto every task
// with state words starts swiss, with at most the slots that hold
// AggregateRowLayoutMinGroups groups, and moves to the row layout when it must
// grow past them; one without stays swiss. The move sizes the row entries for
// the estimated groups, capped by the groups that the byte budget of the swiss
// slots holds.
TAggregateTablePlan PlanAggregateTable(
    const TAggregateTaskEstimate& estimate,
    const TAggregateKernelMeta& kernels,
    NScheduler::EAggregateTableKind table);

// Build the final-phase operator that merges rows emitted by a partial
// aggregate. This is scheduler-neutral physical planning shared by local and
// future distributed lowerers.
NQumir::TIntrusivePtr<TAggregateOperator> BuildAggregateCombineOperator(
    NQumir::NAst::TTypeFactory& types,
    const TAggregateOperator& aggregate,
    std::vector<std::string> groupKeys);

// The projection that turns one input row of `aggregate` into the partial state
// its combine operator merges: the group keys, 1 or 0 for a count, and the
// argument of sum, min and max widened to the state type. It lets a partial
// aggregate hand rows through once hashing them stops paying off. nullptr when
// an aggregate function has no single-row state.
NQumir::TIntrusivePtr<TProjectOperator> BuildAggregatePassThroughOperator(
    NQumir::NAst::TTypeFactory& types,
    const TAggregateOperator& aggregate);

// Compilation-free projection layout: column plan, computed-expression types
// and the output struct. Shared by the runtime process builder and the plan
// exporter so output typing has one source.
struct TProjectColumnPlan {
    std::vector<TProjectColumn> Columns;
    // Grouped one-to-one: one expression may have a struct JIT type.
    std::vector<NQumir::NAst::TExprPtr> ComputedExprs;
    std::vector<NQumir::NAst::TTypePtr> ComputedJitTypes;
    // Flat physical outputs: struct fields occupy separate entries.
    std::vector<size_t> ComputedWidths;
    std::vector<bool> ComputedIsString;
    std::vector<bool> ComputedIsNullable;
    NQumir::NAst::TTypePtr OutputType = nullptr;
};

// With decodeCodes a DictString column the project would pass through becomes a string.
TProjectColumnPlan BuildProjectColumnPlan(
    NQumir::NAst::TTypeFactory& types,
    TProjectOperator& project,
    const NQumir::NAst::TStructType& inputStruct,
    const NKernel::TAnnotationContext& annotation,
    bool decodeCodes = false);

// Print a human-readable runtime-plan tree for diagnostics (--verbose).
void PrintRuntimePlan(
    std::ostream& out,
    const TOperatorPtr& root,
    NScheduler::EJoinTableKind table);

NQumir::NAst::TTypePtr BuildSourceRuntimeType(NQumir::NAst::TTypeFactory& types, TSourceOperator& src);

// The row a scan emits when it reads `dictionaryColumns` (file column names) as codes:
// DictString in place of their VARCHAR, nullability kept.
NQumir::NAst::TTypePtr DictionaryScanType(
    NQumir::NAst::TTypeFactory& types,
    const NQumir::NAst::TTypePtr& rowType,
    std::span<const std::string> dictionaryColumns);

// The row with every DictString column decoded to its VARCHAR.
NQumir::NAst::TTypePtr DecodedRowType(
    NQumir::NAst::TTypeFactory& types,
    const NQumir::NAst::TTypePtr& rowType);

// Build-side selection for a join. Shared by native lowering and the browser
// plan export so the JoinAsymmetryRatio threshold has one home (C++). An
// inner join on the symmetric table, which the browser runtime drives, fixes
// its build side only at that ratio; an inner or SEMI/ANTI equi-join on the
// row join table builds the smaller side whenever both inputs have estimates.
EJoinBuildSide ChooseJoinBuildSide(
    const TJoinOperator& join,
    NScheduler::EJoinTableKind table);

// One input of a keyless inner join, as the optimizer estimated it.
struct TKeylessJoinSide {
    double Rows = 0;
    size_t Columns = 0;
    size_t Lanes = 0;
};

// How a keyless inner join places its inputs: the right input is broadcast to
// the lanes of the left one (the default), or the left one to the lanes of the
// right one.
enum class EKeylessJoinStrategy {
    BroadcastRight,
    BroadcastLeft,
};

// Cost of replicating one cell to one receiving lane, in materialized cells:
// a copy crosses a connection and, in a cluster, a node, so it counts twice.
inline constexpr double KeylessBroadcastCellCost = 2.0;

// An alternative replaces the default only when its cost is below this
// fraction of the default's: estimates are rough, so a close call keeps it.
inline constexpr double KeylessMaxCostRatio = 0.8;

// Picks the strategy of an inner join without keys by modelled cost (formulas
// on the wiki page "Join-implementation"). Lanes count as parallelism and as
// receivers of a broadcast, whatever the workers and nodes behind them. Without
// an estimate for either input the default is kept.
EKeylessJoinStrategy ChooseKeylessInnerJoin(
    const TKeylessJoinSide& left,
    const TKeylessJoinSide& right);

// Whether the row join table (kernel/join/join_rows.oz) serves a join under
// this table setting and build side: an equi-join that is inner, SEMI/ANTI,
// or outer with a null-supplying build side (a preserved outer build side
// needs matched marks). The table has no adaptive mode, so the build side is
// fixed.
bool RowJoinTableServes(
    const TJoinOperator& join,
    NScheduler::EJoinTableKind table,
    EJoinBuildSide buildSide);
std::string_view JoinBuildSideName(EJoinBuildSide side);

// A step of a pipeline (kernel/state/pipeline.oz) before its compilation: its
// output type, its plan data and the spec of its entry point.
struct TFilterStagePlan {
    NQumir::NAst::TTypePtr OutputType = nullptr;
    TFilterPlanData Plan;
    NKernel::TOperatorKernelSpec Spec;
};

struct TProjectStagePlan {
    NQumir::NAst::TTypePtr OutputType = nullptr;
    TProjectPlanData Plan;
    NKernel::TOperatorKernelSpec Spec;
};

TFilterStagePlan PlanFilterStage(
    NQumir::NAst::TTypeFactory& types,
    TFilterOperator& filter,
    const NQumir::NAst::TStructType& inputType,
    const NKernel::TAnnotationContext& annotation,
    TRuntimeContext* runtimeContext);

// The output columns of `summed` are ones the consumer only sums, in the same kernel.
TProjectStagePlan PlanProjectStage(
    NQumir::NAst::TTypeFactory& types,
    TProjectOperator& project,
    const NQumir::NAst::TStructType& inputType,
    const NKernel::TAnnotationContext& annotation,
    TRuntimeContext* runtimeContext,
    bool decodeCodes,
    const std::unordered_set<std::string>& summed = {});

// The project that decodes the DictString columns of `inputType` into dense strings,
// views of their entries that the project copies, and passes the other columns through.
TProjectStagePlan PlanDictDecodeStage(
    NQumir::NAst::TTypeFactory& types,
    const NQumir::NAst::TStructType& inputType,
    const NKernel::TAnnotationContext& annotation,
    TRuntimeContext* runtimeContext);

// The layout codes of the columns of a pipeline's input rows (TPipelinePlan).
std::vector<int64_t> PipelineInputLayouts(const NQumir::NAst::TTypePtr& rowType);

// Compiles the sort kernel and returns the plan data the task binds it from.
// topLimit makes it a top-sort that keeps that many rows.
TSortPlanData BuildSortPlanData(
    NQumir::NAst::TTypeFactory& types,
    const NQumir::NAst::TTypePtr& inputType,
    const std::vector<TSortKey>& keys,
    std::string_view kernelName,
    std::optional<int64_t> topLimit,
    TKernelCompilerOptions options);

// The sort key of a window: its partition keys ascending, then its order keys.
std::vector<TSortKey> WindowSortKeys(const TWindowOperator& window);

// The words of a window stage (KernelParams.Words, kernel/state/window.oz): the
// key count, each key's DESC flag, each key's NULLS FIRST flag, the radix work
// slots per row, the partial window's bound (-1 for none), and 1 when the stage
// reads the carries of a key range on input 1.
std::vector<int64_t> WindowStageWords(
    const TWindowOperator& window,
    const NQumir::NAst::TTypePtr& inputType,
    bool readsCarries);

// The words of that sort stage (KernelParams.Words, kernel/state/sort.oz): the
// rows a top-sort keeps, -1 for a full sort; the rows of an output batch; the
// radix work slots per row; 1 with a nullable key; the key count, then each
// key's descending and nulls-first flags.
std::vector<int64_t> SortStageWords(
    NQumir::NAst::TTypeFactory& types,
    const NQumir::NAst::TTypePtr& inputType,
    const std::vector<TSortKey>& keys,
    std::optional<int64_t> topLimit);

// The key columns of that sort, which the merge of its runs compares.
std::vector<TSortColumnRef> SortKeyColumns(
    NQumir::NAst::TTypeFactory& types,
    const NQumir::NAst::TTypePtr& inputType,
    const std::vector<TSortKey>& keys);

// Compiles the window kernel and returns the plan data the task binds it from.
// rangeEntries adds the entries of the range scheme (wiki Window-parallelism).
TWindowPlanData BuildWindowPlanData(
    NQumir::NAst::TTypeFactory& types,
    TWindowOperator& window,
    const NQumir::NAst::TTypePtr& inputType,
    TKernelCompilerOptions options,
    bool rangeEntries = false);

// The partitions of a window from the NDVs of its PARTITION BY keys, as
// EstimateAggregateGroupCount; 1 without PARTITION BY.
std::optional<uint64_t> EstimateWindowPartitionCount(const TWindowOperator& window);

// Whether the range scheme has carries for every function of the window.
bool WindowSupportsRanges(const TWindowOperator& window);

} // namespace NQdb
