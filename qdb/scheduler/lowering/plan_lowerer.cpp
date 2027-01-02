#include <qdb/scheduler/lowering/plan_lowerer.h>
#include <qdb/scheduler/instrumentation/task.h>
#include <qdb/exec/join_exec.h>
#include <qdb/exec/late_materialize_exec.h>
#include <qdb/exec/planner_helpers.h>
#include <qdb/exec/runtime_filter.h>
#include <qdb/exec/runtime_context.h>
#include <qdb/exec/sort_exec.h>
#include <qdb/exec/window_exec.h>
#include <qdb/io/row_layouts.h>
#include <qdb/kernel/aggregate_key.h>
#include <qdb/kernel/annotate_type.h>
#include <qdb/kernel/column_value.h>
#include <qdb/kernel/compiler.h>
#include <qdb/kernel/finalize.h>
#include <qdb/kernel/join_key.h>
#include <qdb/kernel/spec.h>
#include <qdb/plan/ops/aggregate.h>
#include <qdb/plan/ops/filter.h>
#include <qdb/plan/ops/hop.h>
#include <qdb/plan/ops/join.h>
#include <qdb/plan/ops/late_materialize.h>
#include <qdb/plan/ops/limit.h>
#include <qdb/plan/ops/one_row.h>
#include <qdb/plan/ops/project.h>
#include <qdb/plan/ops/sort.h>
#include <qdb/plan/ops/union.h>
#include <qdb/plan/ops/source.h>
#include <qdb/plan/ops/window.h>
#include <qdb/plan/passes/estimate_stats.h>
#include <qdb/plan/passes/hop_windows.h>
#include <qdb/plan/passes/runtime_filters.h>
#include <qdb/plan/plan_print.h>
#include <qdb/plan/ops/cte_consumer.h>
#include <qdb/plan/types/decimal.h>
#include <qdb/plan/types/dict_string.h>
#include <qdb/plan/types/nullable.h>
#include <qdb/scheduler/connection.h>
#include <qdb/scheduler/connections/local.h>
#include <qdb/scheduler/impl/executor.h>
#include <qdb/scheduler/graph.h>
#include <qdb/scheduler/tasks/hop.h>
#include <qdb/scheduler/tasks/runtime_adapter.h>
#include <qdb/scheduler/lowering/scan_split.h>
#include <qdb/scheduler/lowering/task_factory.h>
#include <qdb/scheduler/pipeline_window.h>
#include <qdb/scheduler/settings/settings.h>
#include <qdb/scheduler/spec/graph_spec.h>

#include <algorithm>
#include <array>
#include <bit>
#include <cstdint>
#include <format>
#include <functional>
#include <limits>
#include <map>
#include <numeric>
#include <optional>
#include <ostream>
#include <ranges>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <variant>
#include <vector>

namespace NQdb {
namespace {

using namespace NScheduler::NLowering;

using TNodeSpecs = std::vector<std::optional<NScheduler::TNodeSpec>>;

NScheduler::TPortSpec PortSpec(
    const NScheduler::TTaskGraph& graph,
    const NScheduler::IConnection* connection,
    size_t lane)
{
    auto maybeId = connection->Id();
    auto&& connections = graph.Connections();
    if (!maybeId || *maybeId >= connections.size() || connections[*maybeId].get() != connection) {
        throw std::logic_error("a task port uses a connection outside the graph");
    }
    return {
        .Connection = *maybeId,
        .Lane = static_cast<uint32_t>(lane),
    };
}

// Moves the ports of node records off connection `removed`, which the graph dropped: the ids
// of the connections after it go down by one.
class TConnectionRemoval {
public:
    explicit TConnectionRemoval(uint32_t removed)
        : Removed_(removed)
    {}

    void operator()(NScheduler::TPortSpec& port) const
    {
        if (port.Connection == Removed_) {
            throw std::logic_error("a task port uses a removed connection");
        }
        if (port.Connection > Removed_) {
            --port.Connection;
        }
    }

    template <class T>
    void operator()(std::vector<T>& values) const
    {
        for (auto& value : values) {
            (*this)(value);
        }
    }

    template <class T>
    void operator()(std::optional<T>& value) const
    {
        if (value) {
            (*this)(*value);
        }
    }

    template <class... Ts>
    void operator()(std::variant<Ts...>& value) const
    {
        std::visit(*this, value);
    }

    template <class T>
    void operator()(T& value) const
    {
        if constexpr (requires { value.Fields(*this); }) {
            value.Fields(*this);
        }
    }

private:
    const uint32_t Removed_;
};

std::vector<NScheduler::IConnection*> GraphConnections(const NScheduler::TTaskGraph& graph)
{
    std::vector<NScheduler::IConnection*> connections;
    for (const auto& connection : graph.Connections()) {
        connections.push_back(connection.get());
    }
    return connections;
}

// Builds the task through the graph spec factory, adds the node and keeps the
// record at the node's index.
NScheduler::TTaskNode& AddTask(
    NScheduler::TTaskGraph& graph,
    TNodeSpecs& records,
    NScheduler::TNodeSpec record,
    NScheduler::TNodeTaskContext& context)
{
    auto& node = graph.AddOwnedNode(
        NScheduler::MakeNodeTask(record.Body, GraphConnections(graph), context));
    node.ExecStageId = record.ExecStageId;
    node.TaskGroupId = record.TaskGroupId;
    node.DebugKind = record.DebugKind;
    node.DebugLabel = record.DebugLabel;
    node.FusedStages = record.FusedStages;
    records.resize(graph.Nodes().size());
    records.back() = std::move(record);
    return node;
}

// The record of a stage's nodes; the lowerer sets In and Out per lane.
template <class TNode>
struct TUnaryNodeStage {
    TNode Node;
    NQumir::NAst::TTypePtr OutputType = nullptr;
    // Appended to the label of the tasks, e.g. an aggregate's table.
    std::string LabelDetail;
};

class TStageDiagnosticsScope {
public:
    TStageDiagnosticsScope(std::ostream* out, const std::string& stage)
        : Out_(out)
    {
        if (Out_) {
            *Out_ << "\n========== RUNTIME STAGE: " << stage << " ==========\n";
        }
    }

    ~TStageDiagnosticsScope() {
        if (Out_) {
            *Out_ << "========== END RUNTIME STAGE ==========\n";
        }
    }

private:
    std::ostream* Out_;
};

struct TLoweredOutput {
    std::vector<NScheduler::TTaskNode*> Producers;
    NQumir::NAst::TTypePtr OutputType = nullptr;
};

// How the consumer of an operator's rows takes the dictionary code (DictString) columns.
struct TCodeUse {
    // Whether it reads them; otherwise a dict-decode stage turns them into strings first.
    bool Accept = false;
    // The columns it groups by: their scans intern the dictionary entries (TStringCodes).
    std::unordered_set<std::string> Interned;
    // The columns decoded before any row is dropped: their scans read them as strings,
    // which is cheaper than codes decoded in full. A filter or a limit clears it.
    std::unordered_set<std::string> Dense;
};

bool HasDictString(const NQumir::NAst::TTypePtr& type) {
    const auto* row = static_cast<const NQumir::NAst::TStructType*>(type);
    return row && std::ranges::any_of(row->Fields, [](const auto& field) {
        return IsDictStringType(field.second);
    });
}

// The code use a project passes to its input, the projections it computes read codes:
// the named columns are the input columns its pass-through projections copy.
TCodeUse CodeUseThrough(const TProjectOperator& project, const TCodeUse& use) {
    TCodeUse input{.Accept = true};
    const auto output = project.OutputColumns();
    const auto& projections = project.Projections();
    const bool annotated = output && output->Fields.size() == projections.size();
    for (size_t i = 0; i < projections.size(); ++i) {
        auto ident = NQumir::NAst::TMaybeNode<NQumir::NAst::TIdentExpr>(projections[i].Expression);
        if (!ident) {
            continue;
        }
        const auto& name = annotated ? output->Fields[i].first : projections[i].Name;
        if (use.Interned.contains(name)) {
            input.Interned.insert(ident.Cast()->Name);
        }
        if (!use.Accept || use.Dense.contains(name)) {
            input.Dense.insert(ident.Cast()->Name);
        }
    }
    return input;
}

// Whether `names` holds the file column `column`, under its own or a qualified name.
bool NamesColumn(const std::unordered_set<std::string>& names, const std::string& column) {
    return std::ranges::any_of(names, [&](const std::string& name) {
        const auto dot = name.rfind('.');
        return (dot == std::string::npos ? name : name.substr(dot + 1)) == column;
    });
}

std::unordered_set<const TSourceOperator*> SourcesFeedingJoins(
    const TOperatorPtr& root)
{
    std::unordered_set<const TSourceOperator*> sources;
    // A shared subtree can be reached both with and without a downstream join.
    std::unordered_map<const IOperator*, unsigned> visited;
    std::function<void(const TOperatorPtr&, bool)> visit =
        [&](const TOperatorPtr& op, bool feedsJoin) {
            if (!op) {
                return;
            }
            feedsJoin = feedsJoin || static_cast<bool>(TMaybeOp<TJoinOperator>(op));
            const unsigned state = feedsJoin ? 2 : 1;
            auto& seen = visited[op.Get()];
            if (seen & state) {
                return;
            }
            seen |= state;
            if (auto source = TMaybeOp<TSourceOperator>(op); source && feedsJoin) {
                sources.insert(source.Cast().Get());
            }
            if (auto consumer = TMaybeOp<TCteConsumer>(op)) {
                visit(consumer.Cast()->Materialization()->Plan, feedsJoin);
            }
            for (const auto& input : op->Inputs()) {
                visit(input, feedsJoin);
            }
        };
    visit(root, false);
    return sources;
}

// Twelve bits per key keep false positives of the register-blocked Bloom near 1%;
// rounding up to a power of two gives 12 to 24 bits, 1% to 0.1%.
constexpr size_t RuntimeBloomBitsPerRow = 12;
// A process keeps one filter for all its build lanes and sends it to every
// other process that probes it. 64 MiB keeps 12 bits per row up to 44M rows.
constexpr size_t MaxRuntimeBloomBytes = 64u << 20;

size_t ChooseRuntimeBloomBytes(const TJoinOperator& join, EJoinFilterSide buildSide) {
    const auto& build = buildSide == EJoinFilterSide::Left
        ? join.Left() : join.Right();
    if (!build->Stats_) {
        return TRuntimeFilter::DefaultBloomBytes;
    }
    // The lanes need a fixed size before they begin. A saturated filter is
    // disabled at publication.
    const auto estimatedBytes = static_cast<size_t>(std::min<long double>(
        static_cast<long double>(MaxRuntimeBloomBytes),
        static_cast<long double>(build->Stats_->RowCount) * RuntimeBloomBitsPerRow / 8));
    return std::bit_ceil(std::clamp(estimatedBytes, TRuntimeFilter::DefaultBloomBytes, MaxRuntimeBloomBytes));
}

// Whether a join whose probe side is `probe` can take the hashes of its filter from the rows:
// then `operators` gets the ones whose filters they come from, the nearest below the join.
bool CanReuseRuntimeFilterHash(
    const TOperatorPtr& probe, uint32_t filterId, std::vector<const IOperator*>& operators)
{
    if (!probe->RuntimeFilterUses.empty()) {
        operators.push_back(probe.Get());
        return std::ranges::contains(probe->RuntimeFilterUses, filterId, &TRuntimeFilterUseSpec::Id);
    }
    if (TMaybeOp<TJoinOperator>(probe)) {
        return false;
    }
    return std::ranges::all_of(probe->Inputs(), [&](const auto& child) {
        return CanReuseRuntimeFilterHash(child, filterId, operators);
    });
}

// The hash partitioning of an operator's lanes: a row lies on lane
// rh_hash(key) mod Partitions, where the key takes one column of each class
// of Keys, in order. The columns of a class hold one value, as both keys of an
// inner join do. rh_hash is generated from the key type that Hash names
// (NKernel::PhysicalKeyTypeName), so equal names hash equal keys alike.
struct THashPartitioning {
    std::vector<std::vector<std::string>> Keys;
    size_t Partitions = 0;
    std::string Hash;
};

// For each key class, the position in `columns` of one of its columns; none if
// a class has no column there. Rows with equal `columns` then share a lane.
std::optional<std::vector<size_t>> MatchKeys(
    const THashPartitioning& partitioning, const std::vector<std::string>& columns)
{
    std::vector<size_t> positions;
    for (const auto& key : partitioning.Keys) {
        const auto found = std::ranges::find_if(columns, [&](const std::string& column) {
            return std::ranges::find(key, column) != key.end();
        });
        if (found == columns.end()) {
            return std::nullopt;
        }
        positions.push_back(static_cast<size_t>(found - columns.begin()));
    }
    return positions;
}

// The partitioning with only the key columns that `keep` accepts; none once a
// class has no column left.
template <class TKeep>
std::optional<THashPartitioning> KeepKeyColumns(THashPartitioning partitioning, TKeep&& keep) {
    for (auto& key : partitioning.Keys) {
        std::erase_if(key, [&](const std::string& column) { return !keep(column); });
        if (key.empty()) {
            return std::nullopt;
        }
    }
    return partitioning;
}

// A projection renames the key columns it passes through as plain columns.
std::optional<THashPartitioning> ProjectPartitioning(
    const TProjectOperator& project, THashPartitioning partitioning)
{
    for (auto& key : partitioning.Keys) {
        std::vector<std::string> renamed;
        for (const auto& projection : project.Projections()) {
            const auto column = NQumir::NAst::TMaybeNode<NQumir::NAst::TIdentExpr>(projection.Expression);
            if (column && projection.ColumnAliases.empty()
                && std::ranges::find(key, column.Cast()->Name) != key.end())
            {
                renamed.push_back(projection.Name);
            }
        }
        if (renamed.empty()) {
            return std::nullopt;
        }
        key = std::move(renamed);
    }
    return partitioning;
}

// The key type the aggregate hash of `columns` hashes.
std::string KeyHashName(
    NQumir::NAst::TTypeFactory& types, const NQumir::NAst::TStructType& schema,
    const std::vector<std::string>& columns)
{
    return NKernel::BuildAggregateKeyDescriptor(types, schema, columns).TypeName;
}

// The key type of a join's own hash: nullable where either side's key is.
std::string JoinKeyHashName(
    NQumir::NAst::TTypeFactory& types, const NQumir::NAst::TStructType& left,
    const NQumir::NAst::TStructType& right, const std::vector<TJoinKey>& keys)
{
    std::vector<std::pair<std::string, std::string>> pairs;
    for (const auto& key : keys) {
        pairs.emplace_back(key.Left, key.Right);
    }
    return NKernel::BuildJoinKeyDescriptor(types, left, right, pairs).TypeName;
}

// How a keyed join brings matching rows onto one lane. A kept side is already
// partitioned for the join and connects lane to lane; the other side shuffles
// into Partitions by the hash of its keys at KeyOrder (positions in the join
// keys, in hash order).
struct TJoinExchange {
    bool KeepLeft = false;
    bool KeepRight = false;
    std::vector<size_t> KeyOrder;
    size_t Partitions = 1;
    std::string Hash;
};

bool ShouldUseSumRuns(
    NQumir::NAst::TTypeFactory& types, const TAggregateOperator& aggregate,
    const NScheduler::TSettings& settings)
{
    using namespace NQumir::NAst;
    if (!settings.Aggregate.EnablePartial || aggregate.IsGlobal() ||
        !aggregate.GroupingSets().empty() || aggregate.GroupKeys().size() != 1 ||
        aggregate.Aggs().size() != 1 || aggregate.Aggs().front().Func != "sum")
    {
        return false;
    }
    const auto source = TMaybeOp<TSourceOperator>(aggregate.Input());
    if (!source) {
        return false;
    }
    const auto stats = aggregate.Input()->Stats_;
    if (!stats || stats->RowCount < settings.Aggregate.PartialMinInputRows) {
        return false;
    }
    const auto groups = EstimateAggregateGroupCount(aggregate);
    if (!groups || *groups > stats->RowCount / 2) {
        return false;
    }

    const auto& key = aggregate.GroupKeys().front();
    const auto schema = aggregate.Input()->OutputColumns();
    auto keyType = FieldType(schema, key);
    const auto integer = TMaybeType<TIntegerType>(keyType);
    if (!integer || integer.Cast()->BitWidth() > 64) {
        return false;
    }
    const auto arg = TMaybeNode<TIdentExpr>(aggregate.Aggs().front().Arg);
    if (!arg) {
        return false;
    }
    const auto argType = FieldType(schema, arg.Cast()->Name);
    if (!argType || IsNullableType(argType)) {
        return false;
    }
    const auto argInteger = TMaybeType<TIntegerType>(PhysicalValueType(types, argType));
    if (!argInteger || argInteger.Cast()->BitWidth() > 64) {
        return false;
    }
    const auto keyWidth = NKernel::FixedValueWidth(keyType);
    const auto rawWidth = keyWidth + (key == arg.Cast()->Name ? 0 : NKernel::FixedValueWidth(argType));
    const auto sumWidth = keyWidth + NKernel::FixedValueWidth(AggregateResultType(types, "sum", argType));
    if (static_cast<double>(*groups) * sumWidth >= static_cast<double>(stats->RowCount) * rawWidth) {
        return false;
    }
    return source.Cast()->GetTable()->HasOrderedIntegerRanges(
        BareColumnName(key), integer.Cast()->IsSigned());
}

// A bound on the rows a grouping-sets partial emits: a set has at most one
// group per input row.
std::optional<uint64_t> GroupingSetsRows(const TAggregateOperator& aggregate)
{
    const auto stats = aggregate.Input()->Stats_;
    if (!stats) {
        return std::nullopt;
    }
    // Saturates: a CUBE has 2^keys sets.
    const uint64_t sets = aggregate.GroupingSets().size();
    if (sets != 0 && stats->RowCount > std::numeric_limits<uint64_t>::max() / sets) {
        return std::numeric_limits<uint64_t>::max();
    }
    return stats->RowCount * sets;
}

// The keyed joins whose lanes also run the partial of a grouping-sets aggregate
// above them (through filters and projects), with the rows that partial emits.
std::unordered_map<const IOperator*, uint64_t> RowsOnJoinLanes(const TOperatorPtr& root)
{
    std::unordered_map<const IOperator*, uint64_t> joins;
    std::unordered_set<const IOperator*> visited;
    std::function<void(const TOperatorPtr&)> visit = [&](const TOperatorPtr& op) {
        if (!op || !visited.insert(op.Get()).second) {
            return;
        }
        const auto aggregate = TMaybeOp<TAggregateOperator>(op);
        const auto rows = aggregate && !aggregate.Cast()->GroupingSets().empty()
            ? GroupingSetsRows(*aggregate.Cast())
            : std::nullopt;
        if (rows) {
            auto below = aggregate.Cast()->Input();
            while (TMaybeOp<TFilterOperator>(below) || TMaybeOp<TProjectOperator>(below)) {
                below = below->Inputs().front();
            }
            if (auto join = TMaybeOp<TJoinOperator>(below); join && !join.Cast()->Keys().empty()) {
                joins[join.Cast().Get()] = *rows;
            }
        }
        if (auto consumer = TMaybeOp<TCteConsumer>(op)) {
            visit(consumer.Cast()->Materialization()->Plan);
        }
        for (const auto& child : op->Inputs()) {
            visit(child);
        }
    };
    visit(root);
    return joins;
}

// The event time of HOP over a stream; the plan checked that it traces.
const TEventTime& EventTimeOf(const TStreamProperty& stream) {
    if (!stream.EventTime) {
        throw std::logic_error(std::string("scheduler lowering: ") + stream.EventTime.error().what());
    }
    return *stream.EventTime;
}

// The event time of a plan over a windowed aggregate of a stream, of which a plan has one scan at
// most: the windowed aggregate closes its windows on the watermark of that scan.
std::optional<TEventTime> PlanEventTime(const TOperatorPtr& root) {
    const auto& stream = Windowing(root);
    if (!stream.Unbounded || stream.Windows != TStreamProperty::EWindows::Aggregated) {
        return std::nullopt;
    }
    return EventTimeOf(stream);
}

class TSchedulerGraphLowerer {
public:
    // A scan whose morsels may skip the row groups that a filter's key range
    // rules out in Column, the column of key Key.
    struct TFilterScan {
        size_t Scan = 0;
        uint32_t Key = 0;
        std::string Column;
    };

    struct TFilterConsumerTasks {
        const IOperator* Operator = nullptr;
        std::vector<NScheduler::TTaskNode*> Nodes;
        std::vector<std::string> ProbeKeys;
        NQumir::NAst::TTypePtr OutputType = nullptr;
        // Indexes MorselScans_.
        std::vector<TFilterScan> Scans;
        // Set when Nodes are scan lanes, which probe the filter as their probe ScanProbe.
        std::optional<size_t> ScanProbe;
    };

    struct TMorselScan {
        const TSourceOperator* Source = nullptr;
        std::vector<NScheduler::TTaskNode*> Lanes;
    };

    struct TFilterProducerTasks {
        uint32_t Id;
        NKernel::TOperatorKernelSpec KernelSpec;
        TJoinHashKernels HashKernels;
        // Index in the runtime filter table.
        uint32_t Filter = 0;
        std::vector<NScheduler::TTaskNode*> Nodes;
        EJoinFilterSide BuildSide;
        TExecStageId ExecStageId;
        std::string Group;
        bool KeyRanges = false;
    };

    TSchedulerGraphLowerer(
        std::shared_ptr<NQumir::NAst::TTypeFactory> types,
        NScheduler::TTaskGraph& graph,
        const TOperatorPtr& root,
        NScheduler::TSettings settings,
        std::ostream* diagnostics,
        std::vector<TGeneratedKernel>* kernelSink,
        const NKernel::TAnnotationContext* annotation,
        std::shared_ptr<IRuntimeFilterBindingFactory> filterBindings)
        : Types_(std::move(types))
        , Graph_(graph)
        , Settings_(std::move(settings))
        , Diagnostics_(diagnostics)
        , KernelSink_(kernelSink)
        , Annotation_(annotation)
        , RuntimeFilterBindings_(std::move(filterBindings))
        , RuntimeContext_(std::make_shared<TRuntimeContext>())
        , TaskContext_{.Runtime = RuntimeContext_}
        , SourcesFeedingJoins_(Settings_.ScanSplit.MaxScanTasks == 0
            ? SourcesFeedingJoins(root)
            : std::unordered_set<const TSourceOperator*>{})
        , RowsOnJoinLanes_(RowsOnJoinLanes(root))
        , EventTime_(PlanEventTime(root))
    {}

    // Kernel options for one stage: generation only (deferred finalization),
    // kernels collected into the lowered plan.
    TKernelCompilerOptions KernelOptions(
        std::string stage,
        TExecStageId execStageId) const
    {
        return TKernelCompilerOptions{
            .Types = Types_,
            .Annotation = *Annotation_,
            .Diagnostics = Diagnostics_,
            .Stage = std::move(stage),
            .ExecStageId = execStageId,
            .Sink = KernelSink_,
            .BindNow = false,
            .RuntimeContext = RuntimeContext_,
        };
    }

    size_t OutputLanes(const TOperatorPtr& op) const {
        if (auto n = TMaybeOp<TSourceOperator>(op)) {
            auto splits = ScanSplits(*n.Cast());
            return std::max<size_t>(splits ? splits->size() : 0, 1);
        }
        if (TMaybeOp<TOneRowOperator>(op)) {
            return 1;
        }
        if (auto n = TMaybeOp<TCteConsumer>(op)) {
            // Every reference reads the spool on as many lanes as the
            // definition writes it, like an inlined copy would.
            return OutputLanes(n.Cast()->Materialization()->Plan);
        }
        if (auto n = TMaybeOp<TFilterOperator>(op)) {
            return OutputLanes(n.Cast()->Input());
        }
        if (auto n = TMaybeOp<TProjectOperator>(op)) {
            return OutputLanes(n.Cast()->Input());
        }
        if (auto n = TMaybeOp<THopOperator>(op)) {
            return OutputLanes(n.Cast()->Input());
        }
        if (auto n = TMaybeOp<TAggregateOperator>(op)) {
            const size_t childLanes = OutputLanes(n.Cast()->Input());
            if (childLanes == 0) {
                return 0;
            }
            if (KeptInputPartitioning(*n.Cast())) {
                return childLanes;
            }
            // Grouped aggregates keep their shuffle width. Global aggregates
            // stay single, except for grouping sets that exchange by set and key.
            if (!n.Cast()->IsGlobal() &&
                !n.Cast()->GroupKeys().empty() && childLanes > 1)
            {
                return n.Cast()->GroupingSets().empty()
                    ? AggregatePartitions(*n.Cast(), childLanes)
                    : GroupingSetsPartitions(*n.Cast(), childLanes);
            }
            return 1;
        }
        if (auto n = TMaybeOp<TWindowOperator>(op)) {
            auto window = n.Cast();
            const size_t childLanes = OutputLanes(window->Input());
            if (childLanes == 0 || KeepsInputPartitions(*window)) {
                return childLanes;
            }
            if (childLanes > 1 &&
                (!window->PartitionKeys().empty() || UsesWindowRanges(*window, childLanes)))
            {
                return WindowPartitions(*window, childLanes);
            }
            return 1;
        }
        if (TMaybeOp<TLimitOperator>(op) ||
            TMaybeOp<TSkipOperator>(op) ||
            TMaybeOp<TSortOperator>(op) ||
            TMaybeOp<TTopSortOperator>(op) ||
            TMaybeOp<TLateMaterializeOperator>(op))
        {
            return SupportedChild(op) ? 1 : 0;
        }
        if (auto n = TMaybeOp<TJoinOperator>(op)) {
            auto join = n.Cast();
            if (join->Keys().empty()) {
                return KeylessJoinLanes(*join);
            }
            // Inner, left/right/full outer, and left semi/anti equi-joins are
            // hash-partitionable (matches co-locate by key).
            const bool supportedType =
                join->JoinType() == EJoinType::Inner ||
                join->JoinType() == EJoinType::Left ||
                join->JoinType() == EJoinType::Right ||
                join->JoinType() == EJoinType::Full ||
                join->JoinType() == EJoinType::LeftSemi ||
                join->JoinType() == EJoinType::LeftAnti;
            if (!supportedType) {
                return 0;
            }
            if (OutputLanes(join->Left()) == 0 || OutputLanes(join->Right()) == 0) {
                return 0;
            }
            return JoinExchange(*join).Partitions;
        }
        if (auto n = TMaybeOp<TUnionAllOperator>(op)) {
            size_t total = 0;
            for (const auto& branch : n.Cast()->Inputs()) {
                size_t branchLanes = OutputLanes(branch);
                if (branchLanes == 0) {
                    return 0;
                }
                total += branchLanes;
            }
            return total;
        }
        return 0;
    }

    struct TKeylessJoinPlan {
        // The right input is streamed on its lanes and the left one is broadcast.
        bool StreamRight = false;
        size_t Lanes = 0;
    };

    // Left outer/semi/anti keep the left lanes; RIGHT / FULL need the whole left
    // input, so one lane; an inner join streams a stream, else picks by cost
    // (ChooseKeylessInnerJoin).
    TKeylessJoinPlan KeylessJoinPlan(const TJoinOperator& join) const {
        // The broadcast input is stored until it ends, which a stream never does;
        // only an inner join can broadcast its left input instead.
        const auto build = StreamJoinBuildSide(join);
        if (build == EJoinFilterSide::Left && join.JoinType() != EJoinType::Inner) {
            throw NQumir::TError(
                "a stream on the right of an outer, SEMI or ANTI join without equality keys is not supported");
        }
        const size_t leftLanes = OutputLanes(join.Left());
        const size_t rightLanes = OutputLanes(join.Right());
        if (leftLanes == 0 || rightLanes == 0) {
            return {};
        }
        switch (join.JoinType()) {
            case EJoinType::Inner:
                if (build) {
                    return *build == EJoinFilterSide::Left
                        ? TKeylessJoinPlan{.StreamRight = true, .Lanes = rightLanes}
                        : TKeylessJoinPlan{.Lanes = leftLanes};
                }
                return InnerKeylessJoinPlan(join, leftLanes, rightLanes);
            case EJoinType::Left:
            case EJoinType::LeftSemi:
            case EJoinType::LeftAnti:
                return {.Lanes = leftLanes};
            case EJoinType::Right:
            case EJoinType::Full:
                return {.Lanes = 1};
            case EJoinType::RightSemi:
            case EJoinType::RightAnti:
            case EJoinType::LeftMark:
                return {};
        }
        return {};
    }

    static TKeylessJoinPlan InnerKeylessJoinPlan(
        const TJoinOperator& join, size_t leftLanes, size_t rightLanes)
    {
        const auto& leftStats = join.Left()->Stats_;
        const auto& rightStats = join.Right()->Stats_;
        if (!leftStats || !rightStats) {
            return {.Lanes = leftLanes};
        }
        const TKeylessJoinSide left{
            static_cast<double>(leftStats->RowCount),
            join.Left()->OutputColumns()->Fields.size(), leftLanes};
        const TKeylessJoinSide right{
            static_cast<double>(rightStats->RowCount),
            join.Right()->OutputColumns()->Fields.size(), rightLanes};
        switch (ChooseKeylessInnerJoin(left, right)) {
            case EKeylessJoinStrategy::BroadcastRight:
                return {.Lanes = leftLanes};
            case EKeylessJoinStrategy::BroadcastLeft:
                return {.StreamRight = true, .Lanes = rightLanes};
        }
        return {.Lanes = leftLanes};
    }

    size_t KeylessJoinLanes(const TJoinOperator& join) const {
        return KeylessJoinPlan(join).Lanes;
    }

    // outLaneOffset shifts this operator's producer lanes within outConn, so a
    // UNION ALL can fan several branches into one gather without lane collisions.
    TLoweredOutput Lower(
        const TOperatorPtr& op,
        NScheduler::IConnection& outConn,
        size_t outLaneOffset = 0,
        const TCodeUse& codes = {})
    {
        auto lowered = LowerWithRuntimeFilters(op, outConn, outLaneOffset, codes);
        SetRowType(outConn, lowered.OutputType);
        if (!codes.Accept && HasDictString(lowered.OutputType)) {
            throw std::logic_error("scheduler lowering: dictionary codes reach a consumer that reads strings");
        }
        return lowered;
    }

    TLoweredOutput LowerWithRuntimeFilters(
        const TOperatorPtr& op,
        NScheduler::IConnection& outConn,
        size_t outLaneOffset,
        const TCodeUse& codes)
    {
        if (op->RuntimeFilterUses.empty()) {
            return LowerRaw(op, outConn, outLaneOffset, codes);
        }
        if (auto source = TMaybeOp<TSourceOperator>(op)) {
            return LowerScanWithProbes(*source.Cast(), op, outConn, outLaneOffset, codes);
        }
        const size_t lanes = OutputLanes(op);
        // The filters hash their keys as the join does, so the keys come as strings.
        TCodeUse inputCodes{.Accept = true, .Interned = codes.Interned, .Dense = codes.Dense};
        for (const auto& use : op->RuntimeFilterUses) {
            inputCodes.Dense.insert(use.ProbeKeys.begin(), use.ProbeKeys.end());
        }
        auto& firstInput = AddConn<NScheduler::TOneToOneConnection>(
            lanes, lanes, "runtime-filter-input");
        const size_t firstScan = MorselScans_.size();
        auto lowered = LowerRaw(op, firstInput, 0, inputCodes);
        SetRowType(firstInput, lowered.OutputType);
        NScheduler::IConnection* input = &firstInput;
        const auto* row = static_cast<const NQumir::NAst::TStructType*>(lowered.OutputType);
        const bool codedKey = std::ranges::any_of(op->RuntimeFilterUses, [&](const auto& use) {
            return std::ranges::any_of(use.ProbeKeys, [&](const auto& key) {
                return IsDictStringType(FieldType(row, key));
            });
        });
        if (codedKey) {
            auto& decoded = AddConn<NScheduler::TOneToOneConnection>(lanes, lanes, "dict-decode-output");
            AppendDecode(op.Get(), lowered, firstInput, decoded, 0);
            SetRowType(decoded, lowered.OutputType);
            input = &decoded;
        }
        const auto chainOut = StageOutput(lowered.OutputType, codes, lanes, outConn, outLaneOffset);
        for (size_t index = 0; index < op->RuntimeFilterUses.size(); ++index) {
            const auto& use = op->RuntimeFilterUses[index];
            NScheduler::IConnection* output = chainOut.Conn;
            if (index + 1 != op->RuntimeFilterUses.size()) {
                output = &AddConn<NScheduler::TOneToOneConnection>(
                    lanes, lanes, "runtime-filter-chain");
            }
            SetRowType(*output, lowered.OutputType);
            const auto execStageId = NewExecStage(
                op.Get(), EExecPlanNodeKind::RuntimeFilter);
            ExecStages_.back().RuntimeFilterUse = use;
            TFilterConsumerTasks consumer{
                .Operator = op.Get(),
                .ProbeKeys = use.ProbeKeys,
                .OutputType = lowered.OutputType,
                .Scans = FilterScans(op, use.ProbeKeys, firstScan),
            };
            consumer.Nodes.reserve(lanes);
            const auto group = NewTaskGroup();
            for (size_t lane = 0; lane < lanes; ++lane) {
                // WireRuntimeFilters fills in the filter once its join is lowered.
                auto& node = AddNode({
                    .ExecStageId = execStageId,
                    .TaskGroupId = group,
                    .DebugKind = "runtime-filter",
                    .DebugLabel = "runtime-filter " + std::to_string(use.Id),
                    .Body = NScheduler::TRuntimeFilterNode{
                        .In = PortSpec(Graph_, input, lane),
                        .Out = PortSpec(Graph_, output, lane + (output == chainOut.Conn ? chainOut.LaneOffset : 0)),
                    },
                });
                Graph_.AddEdge(*lowered.Producers[lane], node, *input, lane, lane);
                consumer.Nodes.push_back(&node);
            }
            lowered.Producers = consumer.Nodes;
            FilterConsumers_[use.Id].push_back(std::move(consumer));
            input = output;
        }
        FinishStageOutput(op.Get(), lowered, chainOut, outConn, outLaneOffset);
        return lowered;
    }

    // A scan that probes the filters of `op` as it decodes their keys, while they
    // are in cache, so the filters need no tasks of their own.
    TLoweredOutput LowerScanWithProbes(
        TSourceOperator& src,
        const TOperatorPtr& op,
        NScheduler::IConnection& outConn,
        size_t outLaneOffset,
        const TCodeUse& codes)
    {
        const size_t firstScan = MorselScans_.size();
        TScanLanes scan;
        auto lowered = LowerSource(src, outConn, outLaneOffset, codes, &scan);
        for (size_t index = 0; index < op->RuntimeFilterUses.size(); ++index) {
            const auto& use = op->RuntimeFilterUses[index];
            FilterConsumers_[use.Id].push_back({
                .Operator = op.Get(),
                .Nodes = scan.Nodes,
                .ProbeKeys = use.ProbeKeys,
                .OutputType = scan.OutputType,
                .Scans = FilterScans(op, use.ProbeKeys, firstScan),
                .ScanProbe = index,
            });
        }
        return lowered;
    }

    // The morsel scans lowered with `op`, from firstScan on, that may skip the
    // rows a filter of these probe keys at `op` rejects.
    std::vector<TFilterScan> FilterScans(
        const TOperatorPtr& op, const std::vector<std::string>& probeKeys, size_t firstScan) const
    {
        std::vector<TFilterScan> scans;
        for (const auto& key : RuntimeFilterScanKeys(op, probeKeys)) {
            for (size_t scan = firstScan; scan < MorselScans_.size(); ++scan) {
                if (MorselScans_[scan].Source == key.Source) {
                    scans.push_back({.Scan = scan, .Key = static_cast<uint32_t>(key.Key), .Column = key.Column});
                }
            }
        }
        return scans;
    }

    // A consumer lowered so far has a scan for the key ranges of filter `id`.
    bool HasFilterScans(uint32_t id) const {
        const auto found = FilterConsumers_.find(id);
        return found != FilterConsumers_.end()
            && std::ranges::any_of(found->second, [](const auto& consumer) {
                return !consumer.Scans.empty();
            });
    }

    // Where a stage of `lanes` tasks writes its rows of `type`: outConn, or a connection
    // that a dict-decode stage reads when they carry codes the consumer does not take.
    struct TStageOutput {
        NScheduler::IConnection* Conn = nullptr;
        size_t LaneOffset = 0;
    };

    TStageOutput StageOutput(
        const NQumir::NAst::TTypePtr& type,
        const TCodeUse& codes,
        size_t lanes,
        NScheduler::IConnection& outConn,
        size_t outLaneOffset)
    {
        if (codes.Accept || !HasDictString(type)) {
            return {&outConn, outLaneOffset};
        }
        auto& conn = AddConn<NScheduler::TOneToOneConnection>(lanes, lanes, "dict-decode-input");
        SetRowType(conn, type);
        return {&conn, 0};
    }

    void FinishStageOutput(
        const IOperator* op,
        TLoweredOutput& lowered,
        const TStageOutput& output,
        NScheduler::IConnection& outConn,
        size_t outLaneOffset)
    {
        if (output.Conn != &outConn) {
            AppendDecode(op, lowered, *output.Conn, outConn, outLaneOffset);
        }
    }

    // Decodes every DictString column of `lowered`'s rows, which its producers write
    // into `input`, into `output`; the decode tasks become the producers.
    void AppendDecode(
        const IOperator* op,
        TLoweredOutput& lowered,
        NScheduler::IConnection& input,
        NScheduler::IConnection& output,
        size_t outLaneOffset)
    {
        TOpenPipeline pipeline{
            .Inputs = LaneInputs(lowered.Producers, input),
            .InputType = lowered.OutputType,
            .OutputType = lowered.OutputType,
        };
        AppendDecodeStep(op, pipeline);
        lowered.Producers = AddPipelineTasks(pipeline, nullptr, output, outLaneOffset);
        lowered.OutputType = pipeline.OutputType;
    }

    // A step of an open pipeline: its plan, the spec of its entry point and its stage.
    struct TOpenStep {
        EPipelineStepKind Kind = EPipelineStepKind::Filter;
        TPipelineStep Plan;
        NKernel::TOperatorKernelSpec Spec;
        TExecStageId StageId = InvalidExecStageId;
        std::string Label;
        NQumir::NAst::TTypePtr OutputType = nullptr;
    };

    // The port a pipeline task reads, and the tasks and lanes that write it.
    struct TPipelineInput {
        NScheduler::IConnection* Connection = nullptr;
        size_t Lane = 0;
        std::vector<std::pair<NScheduler::TTaskNode*, size_t>> Producers;
    };

    // Filters and projects lowered as the steps of their consumer's tasks
    // (kernel/state/pipeline.oz), a task per input.
    struct TOpenPipeline {
        std::vector<TPipelineInput> Inputs;
        NQumir::NAst::TTypePtr InputType = nullptr;
        NQumir::NAst::TTypePtr OutputType = nullptr;
        std::vector<TOpenStep> Steps;
    };

    // The inputs of tasks that read lane m of `connection`, which producers[m] writes.
    static std::vector<TPipelineInput> LaneInputs(
        const std::vector<NScheduler::TTaskNode*>& producers,
        NScheduler::IConnection& connection)
    {
        std::vector<TPipelineInput> inputs;
        for (size_t lane = 0; lane < producers.size(); ++lane) {
            inputs.push_back({.Connection = &connection, .Lane = lane, .Producers = {{producers[lane], lane}}});
        }
        return inputs;
    }

    // The aggregate a pipeline ends in.
    struct TPipelineSinkStage {
        TExecStageId StageId = InvalidExecStageId;
        EPipelineSinkKind Kind = EPipelineSinkKind::Aggregate;
        NKernel::TOperatorKernelSpec Spec;
        std::optional<TProjectStagePlan> PassThrough;
        TAggregateTaskEstimate Estimate;
        std::optional<TPartialAggregatePolicy> Policy;
        std::optional<TAggregateWindow> Window;
        std::string Label;
    };

    static const NQumir::NAst::TStructType& RowStruct(const NQumir::NAst::TTypePtr& type)
    {
        auto* row = static_cast<const NQumir::NAst::TStructType*>(type);
        if (!row) {
            throw std::logic_error("pipeline rows must have TStructType");
        }
        return *row;
    }

    // The rows of `op` for a consumer that reads codes as `codes` says, as a pipeline:
    // the steps of `op` when it is a filter or a project, else none.
    TOpenPipeline OpenPipeline(const TOperatorPtr& op, const TCodeUse& codes)
    {
        if (op->RuntimeFilterUses.empty()
            && (TMaybeOp<TFilterOperator>(op) || TMaybeOp<TProjectOperator>(op)))
        {
            return OpenSteps(op, codes);
        }
        const size_t lanes = OutputLanes(op);
        auto& input = AddConn<NScheduler::TOneToOneConnection>(lanes, lanes, "pipeline-input");
        auto lowered = Lower(op, input, 0, codes);
        return {
            .Inputs = LaneInputs(lowered.Producers, input),
            .InputType = lowered.OutputType,
            .OutputType = lowered.OutputType,
        };
    }

    // The steps of the filter or project `op` and of the ones it reads.
    TOpenPipeline OpenSteps(const TOperatorPtr& op, const TCodeUse& codes)
    {
        TOpenPipeline pipeline;
        if (auto n = TMaybeOp<TFilterOperator>(op)) {
            auto filter = n.Cast();
            const auto stageId = NewExecStage(filter.Get(), EExecPlanNodeKind::Filter);
            pipeline = OpenPipeline(filter->Input(), TCodeUse{.Accept = true, .Interned = codes.Interned});
            TStageDiagnosticsScope diagnosticsScope(Diagnostics_, StageLabel("filter", stageId));
            auto planned = PlanFilterStage(
                *Types_, *filter, RowStruct(pipeline.OutputType), *Annotation_, RuntimeContext_.get());
            pipeline.OutputType = planned.OutputType;
            pipeline.Steps.push_back({
                .Kind = EPipelineStepKind::Filter,
                .Plan = std::move(planned.Plan),
                .Spec = std::move(planned.Spec),
                .StageId = stageId,
                .Label = "filter",
                .OutputType = planned.OutputType,
            });
        } else {
            auto project = TMaybeOp<TProjectOperator>(op).Cast();
            const auto stageId = NewExecStage(project.Get(), EExecPlanNodeKind::Project);
            pipeline = OpenPipeline(project->Input(), CodeUseThrough(*project, codes));
            TStageDiagnosticsScope diagnosticsScope(Diagnostics_, StageLabel("project", stageId));
            auto planned = PlanProjectStage(
                *Types_, *project, RowStruct(pipeline.OutputType), *Annotation_, RuntimeContext_.get(),
                /*decodeCodes=*/false);
            pipeline.OutputType = planned.OutputType;
            pipeline.Steps.push_back({
                .Kind = EPipelineStepKind::Project,
                .Plan = std::move(planned.Plan),
                .Spec = std::move(planned.Spec),
                .StageId = stageId,
                .Label = "project",
                .OutputType = planned.OutputType,
            });
        }
        if (!codes.Accept && HasDictString(pipeline.OutputType)) {
            AppendDecodeStep(op.Get(), pipeline);
        }
        return pipeline;
    }

    void AppendDecodeStep(const IOperator* op, TOpenPipeline& pipeline)
    {
        const auto stageId = NewExecStage(op, EExecPlanNodeKind::DictDecode);
        TStageDiagnosticsScope diagnosticsScope(Diagnostics_, StageLabel("dict-decode", stageId));
        auto planned = PlanDictDecodeStage(
            *Types_, RowStruct(pipeline.OutputType), *Annotation_, RuntimeContext_.get());
        pipeline.OutputType = planned.OutputType;
        pipeline.Steps.push_back({
            .Kind = EPipelineStepKind::Project,
            .Plan = std::move(planned.Plan),
            .Spec = std::move(planned.Spec),
            .StageId = stageId,
            .Label = "dict-decode",
            .OutputType = planned.OutputType,
        });
    }

    // The bytes of a row in a window: its slices of the input columns, the
    // buffers of the steps and a selection. A string counts 16 bytes of data.
    static double PipelineRowBytes(const TPipelinePlan& plan)
    {
        constexpr double StringBytes = 16;
        double bytes = 1;
        for (const auto code : plan.InputLayouts) {
            bytes += code > 0 ? static_cast<double>(code) : code == 0 ? 1.0 / 8 : 8 + StringBytes;
        }
        for (const auto& step : plan.Steps) {
            const auto* project = std::get_if<TProjectPlanData>(&step);
            if (!project) {
                bytes += 1;
                continue;
            }
            for (size_t k = 0; k < project->ComputedWidths.size(); ++k) {
                bytes += static_cast<double>(project->ComputedWidths[k]);
                bytes += project->ComputedIsString[k] ? 8 + StringBytes : 0;
                bytes += project->ComputedIsNullable[k] ? 1.0 / 8 : 0;
            }
        }
        return bytes;
    }

    // The tasks of `pipeline`, task i writing lane outputLane + i of output: its
    // steps, then `sink` when not null, in one kernel of the stage of the sink,
    // else of the last step. The stages before it run in its tasks.
    std::vector<NScheduler::TTaskNode*> AddPipelineTasks(
        TOpenPipeline& pipeline,
        const TPipelineSinkStage* sink,
        NScheduler::IConnection& output,
        size_t outputLane)
    {
        if (pipeline.Steps.empty() && !sink) {
            throw std::logic_error("scheduler lowering: a pipeline without steps or a sink");
        }
        const auto stageId = sink ? sink->StageId : pipeline.Steps.back().StageId;
        std::string label;
        std::vector<TPipelineStepSpec> steps;
        std::vector<NScheduler::TFusedStage> fused;
        for (size_t i = 0; i < pipeline.Steps.size(); ++i) {
            const auto& step = pipeline.Steps[i];
            auto& stage = ExecStages_[step.StageId - 1];
            if (step.StageId != stageId) {
                stage.FusedInto = stageId;
                fused.push_back({
                    .ExecStageId = step.StageId,
                    .DebugKind = step.Label,
                    .Widths = InstrumentationColumnWidths(step.OutputType),
                });
            }
            if (i > 0) {
                stage.FusedInput = pipeline.Steps[i - 1].StageId;
            }
            label += (i ? " -> " : "") + step.Label;
            steps.push_back({.Kind = step.Kind, .Spec = &step.Spec});
        }
        TPipelineSinkSpec sinkSpec;
        if (sink) {
            if (!pipeline.Steps.empty()) {
                ExecStages_[stageId - 1].FusedInput = pipeline.Steps.back().StageId;
                label += " -> ";
            }
            label += sink->Label;
            sinkSpec = {
                .Kind = sink->Kind,
                .Spec = &sink->Spec,
                .PassThrough = sink->PassThrough ? &sink->PassThrough->Spec : nullptr,
            };
        }
        const auto group = StageLabel("pipeline", stageId);
        TStageDiagnosticsScope diagnosticsScope(Diagnostics_, group);
        const auto kernel = TKernelCompiler(KernelOptions(group, stageId))
            .CompilePipeline(steps, sink ? &sinkSpec : nullptr);

        TPipelinePlan plan{.InputLayouts = PipelineLayoutCodes(pipeline.InputType)};
        for (const auto& step : pipeline.Steps) {
            plan.Steps.push_back(step.Plan);
        }
        auto outputType = pipeline.OutputType;
        if (sink) {
            const auto table = PlanAggregateTable(sink->Estimate, *kernel.Sink, Settings_.Aggregate.Table);
            plan.Sink = TPipelineSink{
                .StringMetadataBuffers = kernel.Sink->StringMetadataBuffers,
                .Table = table,
                .Partial = sink->Policy,
                .PassThrough = sink->PassThrough ? std::optional(sink->PassThrough->Plan) : std::nullopt,
                .Window = sink->Window,
            };
            label += AggregateTableLabel(table);
            outputType = sink->Spec.OutputSchema;
        }
        plan.OutputLayouts = PipelineLayoutCodes(outputType);
        plan.WindowRows = NScheduler::PipelineWindowRows(PipelineRowBytes(plan));
        const TStageKernel stageKernel{.Index = kernel.Kernel.Index, .Words = PipelineStageWords(plan)};
        ExecStages_[stageId - 1].Pipeline = std::move(plan);
        SetRowType(output, outputType);
        std::vector<NScheduler::TTaskNode*> nodes;
        // A scan whose lanes the pipeline reads one-to-one runs in its tasks, first of their stages:
        // the pipeline decodes the batches of a lane a window at a time, which stays in cache.
        if (const auto scanStage = FusableScan(pipeline); scanStage != InvalidExecStageId) {
            ExecStages_[scanStage - 1].FusedInto = stageId;
            ExecStages_[(pipeline.Steps.empty() ? stageId : pipeline.Steps.front().StageId) - 1].FusedInput = scanStage;
            fused.insert(fused.begin(), {
                .ExecStageId = scanStage,
                .DebugKind = "source",
                .Widths = InstrumentationColumnWidths(pipeline.InputType),
            });
            AppendKernelSlots();
            for (size_t task = 0; task < pipeline.Inputs.size(); ++task) {
                auto& node = *pipeline.Inputs[task].Producers.front().first;
                RunPipelineInScanLane(node, pipeline.Inputs[task], {
                    .ExecStageId = stageId,
                    .TaskGroupId = stageId,
                    .DebugKind = sink ? "aggregate" : pipeline.Steps.back().Label,
                    .DebugLabel = node.DebugLabel + " -> " + label,
                    .FusedStages = fused,
                }, stageKernel, output, outputLane + task);
                nodes.push_back(&node);
            }
            RemoveConnection(*pipeline.Inputs.front().Connection);
            return nodes;
        }
        for (size_t task = 0; task < pipeline.Inputs.size(); ++task) {
            const auto& input = pipeline.Inputs[task];
            auto& node = AddNode({
                .ExecStageId = stageId,
                .TaskGroupId = stageId,
                .DebugKind = sink ? "aggregate" : pipeline.Steps.back().Label,
                .DebugLabel = label,
                .FusedStages = fused,
                .Body = NScheduler::TKernelNode{
                    .In = {PortSpec(Graph_, input.Connection, input.Lane)},
                    .Out = PortSpec(Graph_, &output, outputLane + task),
                    .Kernel = stageKernel,
                },
            });
            for (const auto& [producer, lane] : input.Producers) {
                Graph_.AddEdge(*producer, node, *input.Connection, lane, input.Lane);
            }
            nodes.push_back(&node);
        }
        return nodes;
    }

    // The exec stage of the scan whose lanes write the inputs of `pipeline` one-to-one over one
    // connection, else InvalidExecStageId.
    TExecStageId FusableScan(const TOpenPipeline& pipeline) const
    {
        TExecStageId stage = InvalidExecStageId;
        for (const auto& input : pipeline.Inputs) {
            if (input.Producers.size() != 1 || input.Connection != pipeline.Inputs.front().Connection
                || input.Connection->Kind() != NScheduler::EConnectionKind::OneToOne)
            {
                return InvalidExecStageId;
            }
            const auto* node = input.Producers.front().first;
            const auto& record = NodeSpecs_[node->ExecutionSlot];
            const auto* scan = record ? std::get_if<NScheduler::TParquetScanNode>(&record->Body) : nullptr;
            if (!scan || scan->Pipeline || (stage != InvalidExecStageId && node->ExecStageId != stage)) {
                return InvalidExecStageId;
            }
            stage = node->ExecStageId;
        }
        return stage;
    }

    // Turns scan lane `node`, which wrote `input`, into a task of a pipeline, which `stage`
    // describes: the lane runs `pipeline` over its batches and writes the rows to lane `lane`
    // of `output`.
    void RunPipelineInScanLane(
        NScheduler::TTaskNode& node,
        const TPipelineInput& input,
        NScheduler::TNodeSpec stage,
        TStageKernel pipeline,
        NScheduler::IConnection& output,
        size_t lane)
    {
        auto& record = *NodeSpecs_[node.ExecutionSlot];
        auto& scan = std::get<NScheduler::TParquetScanNode>(record.Body);
        scan.Out = PortSpec(Graph_, &output, lane);
        scan.Pipeline = std::move(pipeline);
        stage.Body = std::move(record.Body);
        record = std::move(stage);
        node.ExecStageId = record.ExecStageId;
        node.TaskGroupId = record.TaskGroupId;
        node.DebugKind = record.DebugKind;
        node.DebugLabel = record.DebugLabel;
        node.FusedStages = record.FusedStages;
        const NScheduler::TOutputPort port{.Connection = &output, .Lane = lane};
        const auto& spec = *std::get<NScheduler::TParquetScanNode>(record.Body).Pipeline;
        Graph_.WrapTask(node, [&](std::unique_ptr<NScheduler::ITask> task) {
            std::unique_ptr<NScheduler::TSourceTask> source(static_cast<NScheduler::TSourceTask*>(task.release()));
            // The pipeline task writes the rows; the scan has no port, as in MakeNodeTask.
            source->RebindPort({.Kind = NScheduler::EPortKind::Output, .From = input.Connection,
                .FromLane = input.Producers.front().second});
            return NScheduler::MakeScanPipelineTask(spec, std::move(source), port, TaskContext_);
        });
    }

    // Drops `connection`, which no task uses any more, from the graph and the node records.
    void RemoveConnection(NScheduler::IConnection& connection)
    {
        const auto id = connection.Id().value();
        Graph_.RemoveConnection(connection);
        TConnectionRemoval{id}(NodeSpecs_);
    }

    // `aggregate` over rows of inputType in stage stageId, as the sink of a
    // pipeline; the partial phase of a grouped cascade with `policy`.
    TPipelineSinkStage AggregateSink(
        TAggregateOperator& aggregate,
        TExecStageId stageId,
        std::string label,
        const NQumir::NAst::TTypePtr& inputType,
        const TAggregateTaskEstimate& estimate,
        std::optional<TPartialAggregatePolicy> policy = std::nullopt,
        bool hasPrecomputedHash = false)
    {
        TStageDiagnosticsScope diagnosticsScope(Diagnostics_, StageLabel("aggregate", stageId));
        const auto& input = AggregateInputType(inputType);
        TPipelineSinkStage sink{
            .StageId = stageId,
            .Kind = policy ? EPipelineSinkKind::PartialAggregate : EPipelineSinkKind::Aggregate,
            .Spec = NKernel::BuildAggregateKernelSpec(
                *Types_, *Annotation_, input, aggregate.GroupKeys(), aggregate.Aggs(),
                aggregate.EmptyInputGroups()),
            .Estimate = estimate,
            .Policy = policy,
            .Label = std::move(label),
        };
        sink.Spec.HasPrecomputedHash[0] = hasPrecomputedHash;
        // Only a table that may take the row layout needs its kernels.
        sink.Spec.AggregateRowLayout = AggregateMayUseRowLayout(Settings_.Aggregate.Table, aggregate);
        if (policy) {
            sink.PassThrough = PartialAggregatePassThrough(aggregate, input, sink.Spec);
        }
        // Over HOP over a stream it closes the windows that the event time passes (wiki
        // Watermarks-plan). A window holds a slice of the groups: its tables start small and grow.
        if (const auto& stream = Windowing(aggregate.Input());
            stream.Unbounded && stream.Windows == TStreamProperty::EWindows::Windowed)
        {
            const auto start = std::ranges::find(
                input.Fields, THopOperator::WindowStartColumn, &std::pair<std::string, NQumir::NAst::TTypePtr>::first);
            if (policy || start == input.Fields.end()) {
                throw std::logic_error("scheduler lowering: a windowed aggregate without its window start");
            }
            sink.Kind = EPipelineSinkKind::WindowedAggregate;
            sink.Window = TAggregateWindow{
                .Column = start - input.Fields.begin(),
                .Width = NKernel::FixedValueWidth(start->second),
                .Late = EventTimeOf(stream).Table->Lateness().Late,
                .MaxGroups = static_cast<int64_t>(Settings_.Stream.MaxWindowGroups),
                .Time = ValueTypeOf(start->second)->Kind,
            };
            sink.Estimate = {};
        }
        return sink;
    }

    // The tasks of `pipeline` ending in `sink`; their rows are decoded for the
    // consumer when `decode`.
    TLoweredOutput AddSinkTasks(
        TOpenPipeline& pipeline,
        const TPipelineSinkStage& sink,
        NScheduler::IConnection& output,
        size_t outputLane,
        bool decode = false)
    {
        const auto& type = sink.Spec.OutputSchema;
        const auto stageOutput = decode
            ? StageOutput(type, {}, pipeline.Inputs.size(), output, outputLane)
            : TStageOutput{&output, outputLane};
        TLoweredOutput result{
            .Producers = AddPipelineTasks(pipeline, &sink, *stageOutput.Conn, stageOutput.LaneOffset),
            .OutputType = type,
        };
        if (decode) {
            FinishStageOutput(ExecStages_[sink.StageId - 1].Operator, result, stageOutput, output, outputLane);
        }
        return result;
    }

    // `aggregate` as the sink of a pipeline over its input lane to lane.
    TLoweredOutput LowerAggregateSink(
        TAggregateOperator& aggregate,
        TExecStageId stageId,
        std::string label,
        const TAggregateTaskEstimate& estimate,
        std::optional<TPartialAggregatePolicy> policy,
        NScheduler::IConnection& output,
        size_t outputLane,
        bool decode)
    {
        auto pipeline = OpenPipeline(aggregate.Input(), AggregateInputCodes(aggregate));
        const auto sink = AggregateSink(
            aggregate, stageId, std::move(label), pipeline.OutputType, estimate, policy);
        return AddSinkTasks(pipeline, sink, output, outputLane, decode);
    }

    // Whether the rows of a shuffle bring their hashes to the aggregate behind it. To carry a hash
    // costs the same for every key, to compute it again costs more with every column.
    bool AggregateReadsHashes(const NQumir::NAst::TStructType& rows, const TAggregateOperator& aggregate)
    {
        const auto key = NKernel::BuildAggregateKeyDescriptor(*Types_, rows, aggregate.GroupKeys());
        return key.Fields.size() > 2 || key.HasDistinctLookupType();
    }

    // An aggregate of no steps over the rows of `inputs`.
    TLoweredOutput LowerInputAggregate(
        std::vector<TPipelineInput> inputs,
        const NQumir::NAst::TTypePtr& inputType,
        const TPipelineSinkStage& sink,
        NScheduler::IConnection& output,
        size_t outputLane)
    {
        TOpenPipeline pipeline{.Inputs = std::move(inputs), .InputType = inputType, .OutputType = inputType};
        return AddSinkTasks(pipeline, sink, output, outputLane);
    }

    TLoweredOutput LowerRaw(
        const TOperatorPtr& op,
        NScheduler::IConnection& outConn,
        size_t outLaneOffset,
        const TCodeUse& codes)
    {
        if (auto n = TMaybeOp<TSourceOperator>(op)) {
            return LowerSource(*n.Cast(), outConn, outLaneOffset, codes);
        }
        if (auto n = TMaybeOp<TOneRowOperator>(op)) {
            return LowerOneRow(*n.Cast(), outConn, outLaneOffset);
        }
        if (auto n = TMaybeOp<TCteConsumer>(op)) {
            return LowerCteConsumer(*n.Cast(), outConn, outLaneOffset);
        }
        if (TMaybeOp<TFilterOperator>(op) || TMaybeOp<TProjectOperator>(op)) {
            auto pipeline = OpenSteps(op, codes);
            return {
                .Producers = AddPipelineTasks(pipeline, nullptr, outConn, outLaneOffset),
                .OutputType = pipeline.OutputType,
            };
        }
        if (auto n = TMaybeOp<TAggregateOperator>(op)) {
            return LowerAggregate(*n.Cast(), outConn, outLaneOffset);
        }
        if (auto n = TMaybeOp<TWindowOperator>(op)) {
            return LowerWindow(*n.Cast(), outConn, outLaneOffset);
        }
        if (auto n = TMaybeOp<THopOperator>(op)) {
            return LowerHop(*n.Cast(), outConn, outLaneOffset);
        }
        if (auto n = TMaybeOp<TLimitOperator>(op)) {
            return LowerLimit(*op, {.Limit = n.Cast()->Limit()}, outConn, outLaneOffset, codes);
        }
        if (auto n = TMaybeOp<TSkipOperator>(op)) {
            return LowerLimit(*op, {.Offset = n.Cast()->Rows()}, outConn, outLaneOffset, codes);
        }
        if (auto n = TMaybeOp<TSortOperator>(op)) {
            return LowerSort(*n.Cast(), outConn, outLaneOffset);
        }
        if (auto n = TMaybeOp<TTopSortOperator>(op)) {
            return LowerTopSort(*n.Cast(), outConn, outLaneOffset);
        }
        if (auto n = TMaybeOp<TLateMaterializeOperator>(op)) {
            return LowerLateMaterialize(*n.Cast(), outConn, outLaneOffset);
        }
        if (auto n = TMaybeOp<TJoinOperator>(op)) {
            // No join kernel implements a mark join yet.
            if (n.Cast()->JoinType() == EJoinType::LeftMark) {
                throw NQumir::TError("left_mark join is not supported by execution yet");
            }
            if (n.Cast()->Keys().empty()) {
                return LowerCrossJoin(*n.Cast(), outConn, outLaneOffset);
            }
            return LowerJoin(*n.Cast(), outConn, outLaneOffset);
        }
        if (auto n = TMaybeOp<TUnionAllOperator>(op)) {
            return LowerUnionAll(*n.Cast(), outConn, outLaneOffset);
        }
        throw std::logic_error("scheduler lowering: unsupported operator");
    }

    // UNION ALL is a no-op at runtime: lower every branch straight into outConn,
    // giving each branch a contiguous lane range so the gather sees all rows.
    TLoweredOutput LowerUnionAll(
        TUnionAllOperator& un,
        NScheduler::IConnection& outConn,
        size_t outLaneOffset)
    {
        TLoweredOutput result;
        size_t offset = outLaneOffset;
        for (const auto& branch : un.Inputs()) {
            auto branchOut = Lower(branch, outConn, offset);
            if (result.Producers.empty()) {
                result.OutputType = branchOut.OutputType;
            }
            for (auto* producer : branchOut.Producers) {
                result.Producers.push_back(producer);
            }
            offset += branchOut.Producers.size();
        }
        return result;
    }

    size_t QueueCapacity() const {
        return std::max<size_t>(Settings_.Queue.RowsetCapacityPerLane, 1);
    }

    void CheckMaterializationsWired() const {
        for (const auto& entry : Materialized_) {
            if (entry.second.NextConsumer != entry.first->RefCount) {
                throw std::logic_error(
                    "cte materialization: completion fan-out does not match RefCount");
            }
        }
    }

    void WireRuntimeFilters() {
        std::unordered_set<uint32_t> seenIds;
        for (const auto& producer : FilterProducers_) {
            if (!seenIds.insert(producer.Id).second) {
                throw std::logic_error(
                    "runtime filter id is produced by more than one join");
            }
            auto found = FilterConsumers_.find(producer.Id);
            if (found == FilterConsumers_.end() || found->second.empty()) {
                throw std::logic_error(
                    "runtime filter has no planned consumer");
            }
            auto& consumers = found->second;
            const bool buildIsLeft =
                producer.BuildSide == EJoinFilterSide::Left;
            const auto& spec = producer.KernelSpec;
            auto probeSchema = NQumir::NAst::TMaybeType<
                NQumir::NAst::TStructType>(
                    spec.InputSchemas[buildIsLeft ? 1 : 0]);
            if (!probeSchema) {
                throw std::logic_error(
                    "runtime filter producer has invalid probe schema");
            }
            TKernelCompiler compiler(
                KernelOptions(producer.Group, producer.ExecStageId));
            // The probe side of a join hash kernel.
            auto probeHash = [buildIsLeft](const TJoinHashKernels& kernels) {
                return TJoinHashPlanData{
                    .Kernel = kernels.Kernel,
                    .Entry = buildIsLeft ? 1u : 0u,
                    .KeyColumns = buildIsLeft ? kernels.RightKeyColumns : kernels.LeftKeyColumns,
                };
            };
            for (auto& consumer : consumers) {
                auto consumerSchema = NQumir::NAst::TMaybeType<
                    NQumir::NAst::TStructType>(consumer.OutputType);
                if (!consumerSchema
                    || consumer.ProbeKeys.size() != spec.JoinKeys.size()) {
                    throw std::logic_error(
                        "runtime filter consumer has invalid probe schema or keys");
                }
                auto consumerHashSpec = spec;
                consumerHashSpec.InputSchemas[buildIsLeft ? 1 : 0] =
                    consumer.OutputType;
                for (size_t i = 0; i < spec.JoinKeys.size(); ++i) {
                    const auto& originalKey = buildIsLeft
                        ? spec.JoinKeys[i].Right.Name
                        : spec.JoinKeys[i].Left.Name;
                    const auto originalType = FieldType(
                        probeSchema.Cast(), originalKey);
                    const auto consumerType = FieldType(
                        consumerSchema.Cast(), consumer.ProbeKeys[i]);
                    const auto& fields = consumerSchema.Cast()->Fields;
                    const auto field = std::find_if(fields.begin(), fields.end(),
                        [&](const auto& item) {
                            return item.first == consumer.ProbeKeys[i];
                        });
                    if (!originalType || field == fields.end() || originalType != consumerType) {
                        throw std::logic_error(
                            "runtime filter consumer key type differs from join probe key");
                    }
                    auto& ref = buildIsLeft
                        ? consumerHashSpec.JoinKeys[i].Right
                        : consumerHashSpec.JoinKeys[i].Left;
                    ref.Name = consumer.ProbeKeys[i];
                    ref.Index = static_cast<int32_t>(
                        std::distance(fields.begin(), field));
                    ref.Type = consumerType;
                }
                const bool sameAsJoin = consumer.OutputType == spec.InputSchemas[buildIsLeft ? 1 : 0]
                    && std::equal(consumer.ProbeKeys.begin(),
                        consumer.ProbeKeys.end(), spec.JoinKeys.begin(),
                        [buildIsLeft](const auto& name, const auto& key) {
                            return name == (buildIsLeft
                                ? key.Right.Name : key.Left.Name);
                        });
                const auto hash = sameAsJoin
                    ? probeHash(producer.HashKernels)
                    : probeHash(compiler.CompileJoinHash(consumerHashSpec));
                AppendKernelSlots();
                const auto kept = KeptHashes_.find(consumer.Operator);
                const bool keepHash = kept != KeptHashes_.end() && kept->second == producer.Id;
                for (auto* probeNode : consumer.Nodes) {
                    if (consumer.ScanProbe) {
                        auto& scan = std::get<NScheduler::TParquetScanNode>(
                            NodeSpecs_[probeNode->ExecutionSlot]->Body);
                        scan.Probes[*consumer.ScanProbe] = {
                            .Hash = hash, .Filter = producer.Filter, .KeepHash = keepHash};
                        NScheduler::BindScanProbe(scan, *consumer.ScanProbe, *probeNode, TaskContext_);
                        continue;
                    }
                    auto& record = std::get<NScheduler::TRuntimeFilterNode>(
                        NodeSpecs_[probeNode->ExecutionSlot]->Body);
                    record.Hash = hash;
                    record.Filter = producer.Filter;
                    record.KeepHash = keepHash;
                    NScheduler::BindRuntimeFilterTask(record, *probeNode, TaskContext_);
                }
                for (auto* buildNode : producer.Nodes) {
                    for (auto* probeNode : consumer.Nodes) {
                        Graph_.AddDependencyEdge(*buildNode, *probeNode);
                    }
                }
                if (producer.KeyRanges) {
                    BindFilterScans(producer.Filter, consumer.Scans);
                }
            }
            RuntimeFilters_.push_back({
                .Id = producer.Id,
                .Probe = TaskContext_.RuntimeFilterBindings[producer.Filter].Probe,
                .AtSource = std::all_of(consumers.begin(), consumers.end(),
                    [](const auto& consumer) { return consumer.ScanProbe.has_value(); }),
            });
        }
    }

    // No dependency edge: only a scan that probes the filter waits for it.
    void BindFilterScans(uint32_t filterIndex, const std::vector<TFilterScan>& scans) {
        for (const auto& scan : scans) {
            for (auto* lane : MorselScans_[scan.Scan].Lanes) {
                auto& record = std::get<NScheduler::TParquetScanNode>(NodeSpecs_[lane->ExecutionSlot]->Body);
                auto& filters = record.Morsels->RuntimeFilters;
                const NScheduler::TScanRuntimeFilterSpec filter{
                    .Filter = filterIndex, .Key = scan.Key, .Column = scan.Column};
                if (std::ranges::find(filters, filter) == filters.end()) {
                    filters.push_back(filter);
                }
                NScheduler::BindScanRuntimeFilters(record, TaskContext_);
            }
        }
    }

    void CheckExecStagesConsistent() const {
        for (const auto& [id, consumers] : FilterConsumers_) {
            if (std::ranges::none_of(FilterProducers_, [id](const auto& producer) {
                    return producer.Id == id;
                })) {
                throw std::logic_error(
                    "runtime filter consumer " + std::to_string(id)
                    + " has no producer binding");
            }
        }
        std::vector<size_t> taskCounts(ExecStages_.size() + 1, 0);
        for (const auto& node : Graph_.Nodes()) {
            if (node->TaskGroupId == NScheduler::InvalidTaskGroupId) {
                throw std::logic_error(
                    "scheduler lowering: task has no stable task group");
            }
            const auto id = node->ExecStageId;
            if (id == InvalidExecStageId) {
                continue; // scheduler-only plumbing
            }
            if (id >= taskCounts.size()) {
                throw std::logic_error(
                    "scheduler lowering: task references an unknown exec stage");
            }
            ++taskCounts[id];
        }
        for (const auto& stage : ExecStages_) {
            // A fused stage runs in the tasks of the pipeline it is fused into.
            const auto owner = stage.FusedInto == InvalidExecStageId ? stage.Id : stage.FusedInto;
            if (stage.Id == InvalidExecStageId ||
                owner >= taskCounts.size() || taskCounts[owner] == 0)
            {
                throw std::logic_error(
                    "scheduler lowering: exec stage has no physical tasks");
            }
        }
        if (KernelSink_) {
            for (const auto& kernel : *KernelSink_) {
                if (kernel.ExecStageId == InvalidExecStageId ||
                    kernel.ExecStageId >= taskCounts.size())
                {
                    throw std::logic_error(
                        "scheduler lowering: kernel references an unknown exec stage");
                }
            }
        }
    }

private:
    static std::string StageLabel(
        std::string_view kind,
        TExecStageId execStageId)
    {
        return "exec:" + std::to_string(execStageId) + ":" +
            std::string(kind);
    }

    static void MarkNode(
        NScheduler::TTaskNode& node,
        std::string kind,
        NScheduler::TTaskGroupId taskGroupId,
        std::string label,
        TExecStageId execStageId = InvalidExecStageId)
    {
        node.ExecStageId = execStageId;
        node.TaskGroupId = taskGroupId;
        node.DebugKind = std::move(kind);
        node.DebugLabel = std::move(label);
    }

    static std::string JoinDebugLabel(const TJoinOperator& join) {
        if (join.Keys().empty()) {
            return "cross-join " + std::string(JoinTypeName(join.JoinType()));
        }
        std::string label = "join " + std::string(JoinTypeName(join.JoinType())) + JoinKeysLabel(join);
        if (join.Filter()) {
            label += " residual";
        }
        return label;
    }

    // The table an aggregate task starts with, its move to rows and the
    // groups that move sizes the row entries for.
    static std::string AggregateTableLabel(const TAggregateTablePlan& plan) {
        if (plan.Layout == EAggregateTableLayout::Row) {
            return " [row table]";
        }
        if (plan.RowSwitchGroups == 0) {
            return " [swiss table]";
        }
        std::string label = " [swiss table, rows from " + std::to_string(plan.RowSwitchGroups) + " groups";
        if (plan.RowExpectedGroups != 0) {
            label += ", sized for " + std::to_string(plan.RowExpectedGroups);
        }
        return label + "]";
    }

    // Destination partition m reads lane 0 of Partitions[m], a gather over
    // the shuffle tasks in Nodes.
    struct TRepartitionExchange {
        std::vector<NScheduler::IConnection*> Partitions;
        std::vector<NScheduler::TTaskNode*> Nodes;
    };

    // The inputs of a task per partition of `exchange`, which reads it from every lane.
    static std::vector<TPipelineInput> PartitionInputs(const TRepartitionExchange& exchange)
    {
        std::vector<TPipelineInput> inputs;
        for (auto* partition : exchange.Partitions) {
            auto& input = inputs.emplace_back(TPipelineInput{.Connection = partition});
            for (size_t lane = 0; lane < exchange.Nodes.size(); ++lane) {
                input.Producers.emplace_back(exchange.Nodes[lane], lane);
            }
        }
        return inputs;
    }

    bool SupportedChild(const TOperatorPtr& op) const {
        if (auto n = TMaybeOp<TAggregateOperator>(op)) {
            return OutputLanes(n.Cast()->Input()) != 0;
        }
        if (auto n = TMaybeOp<TLimitOperator>(op)) {
            return OutputLanes(n.Cast()->Input()) != 0;
        }
        if (auto n = TMaybeOp<TSkipOperator>(op)) {
            return OutputLanes(n.Cast()->Input()) != 0;
        }
        if (auto n = TMaybeOp<TSortOperator>(op)) {
            return OutputLanes(n.Cast()->Input()) != 0;
        }
        if (auto n = TMaybeOp<TTopSortOperator>(op)) {
            return OutputLanes(n.Cast()->Input()) != 0;
        }
        if (auto n = TMaybeOp<TLateMaterializeOperator>(op)) {
            return OutputLanes(n.Cast()->Input()) != 0;
        }
        if (auto n = TMaybeOp<TWindowOperator>(op)) {
            return OutputLanes(n.Cast()->Input()) != 0;
        }
        return false;
    }

    using TSourceSplits =
        std::optional<std::vector<NScheduler::TScanSplit>>;

    TSourceSplits ScanSplits(TSourceOperator& src) const {
        if (auto found = ScanSplitCache_.find(&src);
            found != ScanSplitCache_.end())
        {
            return found->second;
        }
        // OutputLanes runs before BuildSourceRuntimeType restricts the
        // operator's columns, so estimate the projection from the required ones.
        std::optional<std::unordered_set<std::string>> columns;
        if (auto required = src.RequiredColumns();
            required && Settings_.ScanSplit.MaxScanTasks == 0)
        {
            columns.emplace();
            for (const auto& [name, _] : required->Fields) {
                const auto dot = name.rfind('.');
                columns->insert(dot == std::string::npos
                    ? name : name.substr(dot + 1));
            }
        }
        auto rowGroups = src.GetTable()->PruneRowGroups(
            *Types_,
            src.RowGroupPredicate(),
            src.GetAlias(),
            *Annotation_,
            Settings_.Instrumentation.RowGroupPredicate
                ? Settings_.Instrumentation.Output
                : nullptr,
            columns ? &*columns : nullptr);
        if (rowGroups.empty()) {
            TSourceSplits empty = std::vector<NScheduler::TScanSplit>{};
            ScanSplitCache_.emplace(&src, empty);
            return empty;
        }
        auto splitSettings = Settings_.ScanSplit;
        if (src.GetTable()->IsStream()) {
            // A row group of a stream may never end: each one gets a lane of its own.
            splitSettings = {.MaxScanTasks = rowGroups.size(), .MorselRows = 0};
        } else {
            splitSettings.MaxScanTasks = NScheduler::ChooseScanTaskCount(
                rowGroups, Settings_, SourcesFeedingJoins_.contains(&src));
        }
        auto splits = NScheduler::BuildScanSplits(rowGroups, splitSettings);
        if (Diagnostics_ && Settings_.ScanSplit.MaxScanTasks == 0) {
            int64_t rows = 0;
            int64_t bytes = 0;
            for (const auto& group : rowGroups) {
                rows += group.RowCount;
                bytes += group.ByteSize;
            }
            size_t morsels = 0;
            for (const auto& split : splits) {
                morsels += split.MorselEnds.size();
            }
            *Diagnostics_ << "scan split: source="
                << (src.GetAlias().empty() ? src.SourcePath() : src.GetAlias())
                << " scan_tasks=auto max_tasks=" << splitSettings.MaxScanTasks
                << " tasks=" << splits.size()
                << " row_groups=" << rowGroups.size()
                << " rows=" << rows << " bytes=" << bytes
                << " morsels=" << morsels << '\n';
        }
        // An engaged empty value is reserved for a proven empty scan. If a
        // future strategy declines a non-empty input by returning {}, use the
        // original source rather than silently dropping all rows.
        TSourceSplits result = splits.empty()
            ? TSourceSplits{std::nullopt}
            : TSourceSplits{std::move(splits)};
        ScanSplitCache_.emplace(&src, result);
        return result;
    }

    // The row join table (kernel/join/join_rows.oz) serves a join that
    // RowJoinTableServes accepts once lowering has fixed its build side, by
    // estimates or by a runtime filter. A join without estimates keeps the
    // symmetric Robin Hood join.
    bool UsesRowJoinTable(const TJoinOperator& join, EJoinBuildSide buildSide) const {
        // The symmetric table builds only the preserved side of an outer join, and runs an outer,
        // SEMI or ANTI residual only with it built; a stream there is never built, and a symmetric
        // join holds the stream's watermarks to its end (wiki Watermarks-plan).
        const auto type = join.JoinType();
        const bool outer = type == EJoinType::Left || type == EJoinType::Right;
        const bool rowOnly = StreamJoinBuildSide(join)
            && (outer || (join.Filter() && type != EJoinType::Inner));
        const auto table = rowOnly ? NScheduler::EJoinTableKind::Row : Settings_.Join.Table;
        return RowJoinTableServes(join, table, buildSide);
    }

    size_t WindowPartitions(const TWindowOperator& window, size_t inputLanes) const {
        const auto stats = window.Input()->Stats_;
        return NScheduler::ChooseShufflePartitionCount(
            inputLanes, stats ? std::optional<uint64_t>(stats->RowCount) : std::nullopt, Settings_);
    }

    size_t GroupingSetsPartitions(const TAggregateOperator& aggregate, size_t inputLanes) const {
        return NScheduler::ChooseShufflePartitionCount(inputLanes, GroupingSetsRows(aggregate), Settings_);
    }

    // A join, or a plain partial aggregate on its lanes, does too little work
    // per row to repay more output rowsets per producer lane: only a
    // grouping-sets partial, which fills a table per set, widens it.
    size_t JoinPartitions(const TJoinOperator& join) const {
        const auto rows = RowsOnJoinLanes_.find(&join);
        return NScheduler::ChooseShufflePartitionCount(
            std::max(OutputLanes(join.Left()), OutputLanes(join.Right())),
            rows == RowsOnJoinLanes_.end() ? std::nullopt : std::optional<uint64_t>(rows->second),
            Settings_);
    }

    size_t AggregatePartitions(
        const TAggregateOperator& aggregate,
        size_t inputLanes) const
    {
        return NScheduler::ChooseAggregatePartitionCount(
            aggregate, inputLanes, Settings_);
    }

    // The hash partitioning of an operator's lanes, from the logical plan: it
    // decides lane counts before the operator is lowered.
    const std::optional<THashPartitioning>& OutputPartitioning(const TOperatorPtr& op) const {
        if (auto found = Partitionings_.find(op.Get()); found != Partitionings_.end()) {
            return found->second;
        }
        auto partitioning = OutputLanes(op) > 1 ? DerivePartitioning(op) : std::nullopt;
        return Partitionings_.insert_or_assign(op.Get(), std::move(partitioning)).first->second;
    }

    std::optional<THashPartitioning> DerivePartitioning(const TOperatorPtr& op) const {
        // A HOP lane repeats the rows of its input lane.
        if (TMaybeOp<TFilterOperator>(op) || TMaybeOp<THopOperator>(op)) {
            return OutputPartitioning(op->Inputs().front());
        }
        if (auto n = TMaybeOp<TProjectOperator>(op)) {
            const auto& input = OutputPartitioning(n.Cast()->Input());
            return input ? ProjectPartitioning(*n.Cast(), *input) : std::nullopt;
        }
        if (auto n = TMaybeOp<TAggregateOperator>(op)) {
            const auto& aggregate = *n.Cast();
            if (const auto* input = KeptInputPartitioning(aggregate)) {
                return KeepKeyColumns(*input, [&](const std::string& column) {
                    return std::ranges::find(aggregate.GroupKeys(), column) != aggregate.GroupKeys().end();
                });
            }
            // Grouping sets shuffle by their set id, which the output drops.
            if (aggregate.IsGlobal() || !aggregate.GroupingSets().empty()) {
                return std::nullopt;
            }
            return ShuffledPartitioning(*aggregate.Input()->OutputColumns(), aggregate.GroupKeys(),
                AggregatePartitions(aggregate, OutputLanes(aggregate.Input())));
        }
        if (auto n = TMaybeOp<TWindowOperator>(op)) {
            const auto& window = *n.Cast();
            if (KeepsInputPartitions(window)) {
                return OutputPartitioning(window.Input());
            }
            const size_t childLanes = OutputLanes(window.Input());
            if (window.PartitionKeys().empty() || UsesWindowRanges(window, childLanes)) {
                return std::nullopt;
            }
            return ShuffledPartitioning(*window.Input()->OutputColumns(), window.PartitionKeys(),
                WindowPartitions(window, childLanes));
        }
        if (auto n = TMaybeOp<TJoinOperator>(op); n && !n.Cast()->Keys().empty()) {
            return JoinPartitioning(*n.Cast());
        }
        // Sources, unions, keyless joins, and CTE references: a spool cut
        // between nodes deals its batches over every segment.
        return std::nullopt;
    }

    // The partitioning a shuffle of `schema` rows by the aggregate hash of
    // `keys` makes.
    THashPartitioning ShuffledPartitioning(
        const NQumir::NAst::TStructType& schema, const std::vector<std::string>& keys,
        size_t partitions) const
    {
        THashPartitioning result{.Partitions = partitions, .Hash = KeyHashName(*Types_, schema, keys)};
        for (const auto& key : keys) {
            result.Keys.push_back({key});
        }
        return result;
    }

    // The input partitioning a grouped aggregate runs on, without an exchange,
    // when each group lies on one lane.
    const THashPartitioning* KeptInputPartitioning(const TAggregateOperator& aggregate) const {
        if (aggregate.IsGlobal() || aggregate.GroupKeys().empty() || !aggregate.GroupingSets().empty()) {
            return nullptr;
        }
        const auto& input = OutputPartitioning(aggregate.Input());
        return input && MatchKeys(*input, aggregate.GroupKeys()) ? &*input : nullptr;
    }

    // A hash-partitioned window runs on its input lanes when each window
    // partition lies on one lane.
    bool KeepsInputPartitions(const TWindowOperator& window) const {
        const size_t childLanes = OutputLanes(window.Input());
        if (window.PartitionKeys().empty() || childLanes <= 1
            || UsesWindowRanges(window, childLanes))
        {
            return false;
        }
        const auto& input = OutputPartitioning(window.Input());
        return input && MatchKeys(*input, window.PartitionKeys());
    }

    const TJoinExchange& JoinExchange(const TJoinOperator& join) const {
        if (auto found = JoinExchanges_.find(&join); found != JoinExchanges_.end()) {
            return found->second;
        }
        const size_t parts = JoinPartitions(join);
        auto exchange = KeptJoinExchange(join, parts);
        if (!exchange) {
            exchange.emplace(TJoinExchange{
                .Partitions = parts,
                .Hash = JoinKeyHashName(
                    *Types_, *join.Left()->OutputColumns(), *join.Right()->OutputColumns(), join.Keys()),
            });
            exchange->KeyOrder.resize(join.Keys().size());
            std::iota(exchange->KeyOrder.begin(), exchange->KeyOrder.end(), size_t{0});
        }
        return JoinExchanges_.insert_or_assign(&join, std::move(*exchange)).first->second;
    }

    // Keeps the partitions of both sides when they agree, else of one side
    // when the other side's keys hash to its key type: the larger side by
    // estimate if both can. Kept partitions are never fewer than `parts`.
    std::optional<TJoinExchange> KeptJoinExchange(const TJoinOperator& join, size_t parts) const {
        std::vector<std::string> leftKeys;
        std::vector<std::string> rightKeys;
        for (const auto& key : join.Keys()) {
            leftKeys.push_back(key.Left);
            rightKeys.push_back(key.Right);
        }
        auto match = [&](const std::optional<THashPartitioning>& side, const std::vector<std::string>& keys) {
            return side && side->Partitions >= parts ? MatchKeys(*side, keys) : std::nullopt;
        };
        const auto& left = OutputPartitioning(join.Left());
        const auto& right = OutputPartitioning(join.Right());
        const auto leftOrder = match(left, leftKeys);
        const auto rightOrder = match(right, rightKeys);
        if (leftOrder && rightOrder && *leftOrder == *rightOrder
            && left->Partitions == right->Partitions && left->Hash == right->Hash)
        {
            return TJoinExchange{
                .KeepLeft = true, .KeepRight = true, .KeyOrder = *leftOrder,
                .Partitions = left->Partitions, .Hash = left->Hash};
        }
        auto hashesAlike = [&](const THashPartitioning& kept, const std::vector<size_t>& order,
            const TOperatorPtr& other, const std::vector<std::string>& otherKeys)
        {
            std::vector<std::string> columns;
            for (const auto position : order) {
                columns.push_back(otherKeys[position]);
            }
            return KeyHashName(*Types_, *other->OutputColumns(), columns) == kept.Hash;
        };
        const bool keepLeft = leftOrder && hashesAlike(*left, *leftOrder, join.Right(), rightKeys);
        const bool keepRight = rightOrder && hashesAlike(*right, *rightOrder, join.Left(), leftKeys);
        auto rows = [](const TOperatorPtr& op) {
            return op->Stats_ ? op->Stats_->RowCount : 0;
        };
        if (keepLeft && (!keepRight || rows(join.Left()) >= rows(join.Right()))) {
            return TJoinExchange{
                .KeepLeft = true, .KeyOrder = *leftOrder, .Partitions = left->Partitions, .Hash = left->Hash};
        }
        if (keepRight) {
            return TJoinExchange{
                .KeepRight = true, .KeyOrder = *rightOrder, .Partitions = right->Partitions, .Hash = right->Hash};
        }
        return std::nullopt;
    }

    // Both keys of a pair hold one value in a matched row. Null extension
    // leaves only the preserved side's keys; a FULL join has none.
    std::optional<THashPartitioning> JoinPartitioning(const TJoinOperator& join) const {
        const auto& exchange = JoinExchange(join);
        const auto& left = OutputPartitioning(join.Left());
        const auto& right = OutputPartitioning(join.Right());
        const bool keepsLeft = PreservesLeftInput(join.JoinType());
        const bool keepsRight = PreservesRightInput(join.JoinType());
        if (!keepsLeft && !keepsRight) {
            return std::nullopt;
        }
        THashPartitioning result{.Partitions = exchange.Partitions, .Hash = exchange.Hash};
        for (size_t i = 0; i < exchange.KeyOrder.size(); ++i) {
            const auto& pair = join.Keys()[exchange.KeyOrder[i]];
            std::vector<std::string> key;
            auto add = [&](const std::string& column) {
                if (std::ranges::find(key, column) == key.end()) {
                    key.push_back(column);
                }
            };
            if (keepsLeft) {
                add(pair.Left);
                if (exchange.KeepLeft) {
                    std::ranges::for_each(left->Keys[i], add);
                }
            }
            if (keepsRight) {
                add(pair.Right);
                if (exchange.KeepRight) {
                    std::ranges::for_each(right->Keys[i], add);
                }
            }
            result.Keys.push_back(std::move(key));
        }
        return result;
    }

    // Create a connection of the given type, size it, name it for diagnostics,
    // register it in the graph, and return a reference to the stored object.
    template <class TConn, class... TArgs>
    TConn& AddConn(
        size_t srcLanes,
        size_t dstLanes,
        std::string name,
        size_t capacity,
        TArgs&&... args)
    {
        auto conn = std::make_unique<TConn>(
            capacity, std::forward<TArgs>(args)...);
        conn->Resize(srcLanes, dstLanes);
        conn->SetDebugName(std::move(name));
        return static_cast<TConn&>(Graph_.AddConnection(std::move(conn)));
    }

    template <class TConn>
    TConn& AddConn(size_t srcLanes, size_t dstLanes, std::string name) {
        return AddConn<TConn>(
            srcLanes, dstLanes, std::move(name), QueueCapacity());
    }

    // The type of the rows a connection carries: a remote sink that replaces
    // its consumer serializes them by these layouts.
    static void SetRowType(
        NScheduler::IConnection& connection,
        const NQumir::NAst::TTypePtr& type)
    {
        connection.SetRowLayouts(RowLayouts(type));
    }

    // The string columns of a scan's row that it reads as dictionary codes, chosen from the
    // footer of the row groups it reads.
    std::vector<TDictionaryColumn> ChooseDictionaryColumns(
        const TSourceOperator& src,
        const NQumir::NAst::TTypePtr& rowType,
        const TSourceSplits& splitPlan,
        const TCodeUse& codes) const
    {
        // Codes that the next stage would decode at once are slower than strings read so.
        if (!Settings_.Scan.DictionaryStrings || !codes.Accept) {
            return {};
        }
        std::vector<std::string> strings;
        for (const auto& [name, type] : static_cast<const NQumir::NAst::TStructType*>(rowType)->Fields) {
            if (NQumir::NAst::TMaybeType<NQumir::NAst::TStringType>(UnwrapNullableType(type))
                && !NamesColumn(codes.Dense, BareColumnName(name)))
            {
                strings.push_back(BareColumnName(name));
            }
        }
        std::optional<std::vector<int>> rowGroups;
        if (splitPlan) {
            rowGroups.emplace();
            for (const auto& split : *splitPlan) {
                if (split.RowGroups.empty()) {
                    rowGroups.reset();
                    break;
                }
                rowGroups->insert(rowGroups->end(), split.RowGroups.begin(), split.RowGroups.end());
            }
        }
        std::vector<TDictionaryColumn> chosen;
        for (auto& name : src.GetTable()->DictionaryColumns(strings, rowGroups)) {
            const bool interned = NamesColumn(codes.Interned, name);
            chosen.push_back({.Name = std::move(name), .Interned = interned});
        }
        return chosen;
    }

    // The lanes of a scan and the type of their rows, before any dict-decode stage.
    struct TScanLanes {
        std::vector<NScheduler::TTaskNode*> Nodes;
        NQumir::NAst::TTypePtr OutputType = nullptr;
    };

    // With `scan`, which receives the lanes, they probe the runtime filters of `src`,
    // which WireRuntimeFilters binds.
    TLoweredOutput LowerSource(
        TSourceOperator& src,
        NScheduler::IConnection& outConn,
        size_t outLaneOffset,
        const TCodeUse& codes,
        TScanLanes* scan = nullptr)
    {
        const size_t probes = scan ? src.RuntimeFilterUses.size() : 0;
        // Probing scans drop rows before a dict-decode stage, which then decodes only the
        // rows kept; the filters hash their keys as the join does, so the keys come as strings.
        TCodeUse scanCodes = codes;
        if (probes) {
            scanCodes.Accept = true;
            for (const auto& use : src.RuntimeFilterUses) {
                scanCodes.Dense.insert(use.ProbeKeys.begin(), use.ProbeKeys.end());
            }
        }
        auto outputType = BuildSourceRuntimeType(*Types_, src);
        const auto execStageId = NewExecStage(
            &src, EExecPlanNodeKind::Source);
        auto splitPlan = ScanSplits(src);
        const auto& table = src.GetTable();
        const auto label = src.GetAlias().empty() ? "source" : "source " + src.GetAlias();
        TaskContext_.Tables.try_emplace(table->Path(), table);
        const auto columns = src.RestrictedColumns();

        const size_t lanes = std::max<size_t>(
            splitPlan ? splitPlan->size() : 0, 1);
        const auto dictionaryColumns = ChooseDictionaryColumns(src, outputType, splitPlan, scanCodes);
        if (!dictionaryColumns.empty()) {
            auto& stage = ExecStages_[execStageId - 1];
            for (const auto& column : dictionaryColumns) {
                stage.DictionaryColumns.push_back(column.Name);
            }
            outputType = DictionaryScanType(*Types_, outputType, stage.DictionaryColumns);
        }
        const auto scanOut = StageOutput(outputType, codes, lanes, outConn, outLaneOffset);
        const auto morselQueue = ScanMorselQueues_++;
        const auto eventTime = EventTime_ && EventTime_->Table == table.get()
            ? std::optional(EventTime_->Column)
            : std::nullopt;
        // W evicts the keys, and only the scan of a windowed aggregate tracks it.
        if (!eventTime && table->Dedup()) {
            throw NQumir::TError(std::format("{}: dedup_key needs the event time of an aggregate over HOP of "
                "the table, whose watermark evicts the keys", table->Path()));
        }
        std::vector<NScheduler::TTaskNode*> morselLanes;
        TLoweredOutput result;
        result.OutputType = std::move(outputType);
        result.Producers.reserve(lanes);
        for (size_t p = 0; p < lanes; ++p) {
            const auto* split = splitPlan && !splitPlan->empty()
                ? &(*splitPlan)[p]
                : nullptr;
            std::optional<std::vector<int32_t>> rowGroups;
            if (split && !split->RowGroups.empty()) {
                rowGroups.emplace(split->RowGroups.begin(), split->RowGroups.end());
            } else if (splitPlan && splitPlan->empty()) {
                rowGroups.emplace();
            }
            std::optional<NScheduler::TScanMorselsSpec> morsels;
            if (split && !split->MorselEnds.empty()) {
                morsels.emplace(NScheduler::TScanMorselsSpec{
                    .Queue = morselQueue,
                    .Ends = {split->MorselEnds.begin(), split->MorselEnds.end()},
                });
            }
            auto& node = AddNode({
                .ExecStageId = execStageId,
                .TaskGroupId = execStageId,
                .DebugKind = "source",
                .DebugLabel = label,
                .Body = NScheduler::TParquetScanNode{
                    .Out = PortSpec(Graph_, scanOut.Conn, p + scanOut.LaneOffset),
                    .Path = table->Path(),
                    .Columns = columns,
                    .RowGroups = std::move(rowGroups),
                    .Morsels = std::move(morsels),
                    .DictionaryColumns = dictionaryColumns,
                    .Probes = std::vector<NScheduler::TScanProbeSpec>(probes),
                    .EventTimeColumn = eventTime,
                    .MaxDedupKeys = Settings_.Stream.MaxDedupKeys,
                },
            });
            result.Producers.push_back(&node);
            if (split && !split->MorselEnds.empty()) {
                morselLanes.push_back(&node);
            }
        }
        if (!morselLanes.empty()) {
            MorselScans_.push_back({.Source = &src, .Lanes = std::move(morselLanes)});
        }
        if (scan) {
            *scan = {.Nodes = result.Producers, .OutputType = result.OutputType};
        }
        FinishStageOutput(&src, result, scanOut, outConn, outLaneOffset);
        return result;
    }

    TLoweredOutput LowerOneRow(
        TOneRowOperator& oneRow,
        NScheduler::IConnection& outConn,
        size_t outLaneOffset)
    {
        const auto execStageId = NewExecStage(&oneRow, EExecPlanNodeKind::OneRow);
        auto& node = AddNode({
            .ExecStageId = execStageId,
            .TaskGroupId = execStageId,
            .DebugKind = "one-row",
            .DebugLabel = "one-row",
            .Body = NScheduler::TOneRowNode{
                .Out = PortSpec(Graph_, &outConn, outLaneOffset),
            },
        });
        return {.Producers = {&node}, .OutputType = oneRow.OutputColumns()};
    }

    // A materialized CTE: its producer lanes write a shared spool, and the
    // publish task wakes the lanes of every reference once the spool is
    // complete. The completion connection has one lane per consumer lane.
    struct TMaterializedProducer {
        uint32_t Spool = 0;
        NScheduler::TTaskNode* Publish = nullptr;
        NScheduler::IConnection* Completion = nullptr;
        size_t Lanes = 0;
        size_t NextConsumer = 0;
        NQumir::NAst::TTypePtr OutputType = nullptr;
    };

    TLoweredOutput LowerCteConsumer(
        TCteConsumer& consumer,
        NScheduler::IConnection& outConn,
        size_t outLaneOffset)
    {
        const auto* mat = consumer.Materialization().get();
        auto it = Materialized_.find(mat);
        if (it == Materialized_.end()) {
            it = Materialized_.emplace(
                mat, BuildMaterializedProducer(consumer)).first;
        }
        auto& producer = it->second;

        const size_t reference = producer.NextConsumer++;
        if (reference >= consumer.Materialization()->RefCount) {
            throw std::logic_error(
                "cte materialization: more consumers lowered than RefCount");
        }
        const auto state = static_cast<uint32_t>(CteConsumerStates_.size());
        CteConsumerStates_.push_back({.Spool = producer.Spool});
        const auto execStageId = NewExecStage(
            &consumer, EExecPlanNodeKind::CteConsumer);
        const auto label = "cte-consumer " + std::to_string(consumer.Def()->Id);
        TLoweredOutput result{.OutputType = producer.OutputType};
        result.Producers.reserve(producer.Lanes);
        for (size_t lane = 0; lane < producer.Lanes; ++lane) {
            const size_t completionLane = reference * producer.Lanes + lane;
            auto& node = AddNode({
                .ExecStageId = execStageId,
                .TaskGroupId = execStageId,
                .DebugKind = "cte-consumer",
                .DebugLabel = label,
                .Body = NScheduler::TCteConsumerNode{
                    .In = PortSpec(Graph_, producer.Completion, completionLane),
                    .Out = PortSpec(Graph_, &outConn, lane + outLaneOffset),
                    .State = state,
                    .Lane = static_cast<uint32_t>(lane),
                },
            });
            Graph_.AddEdge(*producer.Publish, node, *producer.Completion,
                0, completionLane);
            result.Producers.push_back(&node);
        }
        return result;
    }

    // Each lane of the definition appends to its own spool segment; there is
    // no gather. Writes finish into a completion gather, so the publish task
    // runs once all lanes are done and fans the publication out.
    TMaterializedProducer BuildMaterializedProducer(TCteConsumer& consumer) {
        const auto& materialization = consumer.Materialization();
        if (materialization->RefCount == 0) {
            throw std::logic_error(
                "cte materialization: lowered a producer with no consumers");
        }
        const size_t lanes = OutputLanes(materialization->Plan);
        auto& input = AddConn<NScheduler::TOneToOneConnection>(
            lanes, lanes, "cte-producer-input");
        auto planOut = Lower(materialization->Plan, input);

        const auto spool = static_cast<uint32_t>(CteSpools_.size());
        CteSpools_.push_back({.Segments = static_cast<uint32_t>(lanes), .RowLayouts = RowLayouts(planOut.OutputType)});
        // No row type: the rows go through the spool, these only finish lanes.
        auto& written = AddConn<NScheduler::TGatherConnection>(
            lanes, 1, "cte-written");
        auto& completion = AddConn<NScheduler::TBroadcastConnection>(
            1, materialization->RefCount * lanes, "cte-completion");
        const auto execStageId = NewExecStage(
            &consumer, EExecPlanNodeKind::CteProducer);
        const auto id = std::to_string(consumer.Def()->Id);

        auto& publish = AddNode({
            .ExecStageId = execStageId,
            .TaskGroupId = NewTaskGroup(),
            .DebugKind = "cte-publish",
            .DebugLabel = "cte-publish " + id,
            .Body = NScheduler::TCtePublishNode{
                .In = PortSpec(Graph_, &written, 0),
                .Out = PortSpec(Graph_, &completion, 0),
                .Spool = spool,
            },
        });
        for (size_t lane = 0; lane < lanes; ++lane) {
            auto& node = AddNode({
                .ExecStageId = execStageId,
                .TaskGroupId = execStageId,
                .DebugKind = "cte-producer",
                .DebugLabel = "cte-producer " + id,
                .Body = NScheduler::TCteProducerNode{
                    .In = PortSpec(Graph_, &input, lane),
                    .Out = PortSpec(Graph_, &written, lane),
                    .Spool = spool,
                    .Segment = static_cast<uint32_t>(lane),
                },
            });
            Graph_.AddEdge(*planOut.Producers[lane], node, input, lane, lane);
            Graph_.AddEdge(node, publish, written, lane, 0);
        }
        return TMaterializedProducer{
            .Spool = spool,
            .Publish = &publish,
            .Completion = &completion,
            .Lanes = lanes,
            .NextConsumer = 0,
            .OutputType = std::move(planOut.OutputType),
        };
    }

    // `codes` is the use of the stage's rows, `childCodes` the stage's use of its input.
    template <typename TStageBuilder>
    TLoweredOutput LowerUnary(
        const TOperatorPtr& child,
        std::string stageKind,
        std::string stageGroup,
        TExecStageId execStageId,
        TStageBuilder buildStage,
        NScheduler::IConnection& outConn,
        size_t outLaneOffset,
        const TCodeUse& codes = {},
        const TCodeUse& childCodes = {})
    {
        const size_t lanes = OutputLanes(child);
        auto& childConnRef = AddConn<NScheduler::TOneToOneConnection>(
            lanes, lanes, "unary-input");
        auto childOut = Lower(child, childConnRef, 0, childCodes);

        TStageDiagnosticsScope diagnosticsScope(Diagnostics_, stageGroup);
        auto stage = buildStage(childOut.OutputType);
        const auto output = StageOutput(stage.OutputType, codes, lanes, outConn, outLaneOffset);
        TLoweredOutput result;
        result.OutputType = std::move(stage.OutputType);
        result.Producers.reserve(lanes);
        for (size_t p = 0; p < lanes; ++p) {
            auto body = stage.Node;
            body.In = {PortSpec(Graph_, &childConnRef, p)};
            body.Out = PortSpec(Graph_, output.Conn, p + output.LaneOffset);
            auto& node = AddNode({
                .ExecStageId = execStageId,
                .TaskGroupId = execStageId,
                .DebugKind = stageKind,
                .DebugLabel = stageKind,
                .Body = std::move(body),
            });
            Graph_.AddEdge(*childOut.Producers[p], node, childConnRef, p, p);
            result.Producers.push_back(&node);
        }
        FinishStageOutput(ExecStages_[execStageId - 1].Operator, result, output, outConn, outLaneOffset);
        return result;
    }

    // Gathers the lanes of `child` into one task of the stage. Codes reach the stage
    // only from a single lane: a gather takes strings.
    template <typename TStageBuilder>
    TLoweredOutput LowerBlocking(
        const TOperatorPtr& child,
        std::string stageKind,
        std::string stageGroup,
        TExecStageId execStageId,
        TStageBuilder buildStage,
        NScheduler::IConnection& outConn,
        size_t outLaneOffset,
        const TCodeUse& codes = {},
        const TCodeUse& childCodes = {})
    {
        const size_t lanes = OutputLanes(child);
        NScheduler::IConnection* inputConn = nullptr;
        if (lanes == 1) {
            inputConn = &AddConn<NScheduler::TOneToOneConnection>(
                1, 1, "blocking-input");
        } else {
            inputConn = &AddConn<NScheduler::TGatherConnection>(
                lanes, 1, "blocking-input-gather");
        }
        return AddBlockingStage(
            Lower(child, *inputConn, 0, lanes == 1 ? childCodes : TCodeUse{}), *inputConn,
            std::move(stageKind), std::move(stageGroup), execStageId, std::move(buildStage),
            outConn, outLaneOffset, codes);
    }

    // One task of the stage over the lowered lanes childOut, which inputConn gathers.
    template <typename TStageBuilder>
    TLoweredOutput AddBlockingStage(
        const TLoweredOutput& childOut,
        NScheduler::IConnection& inputConn,
        std::string stageKind,
        std::string stageGroup,
        TExecStageId execStageId,
        TStageBuilder buildStage,
        NScheduler::IConnection& outConn,
        size_t outLaneOffset,
        const TCodeUse& codes = {})
    {
        TStageDiagnosticsScope diagnosticsScope(Diagnostics_, stageGroup);
        auto stage = buildStage(childOut.OutputType);
        const auto output = StageOutput(stage.OutputType, codes, 1, outConn, outLaneOffset);
        auto& node = AddStageNode(
            stage, stageKind, stageKind, execStageId, inputConn, 0, *output.Conn, output.LaneOffset);
        for (size_t p = 0; p < childOut.Producers.size(); ++p) {
            Graph_.AddEdge(*childOut.Producers[p], node, inputConn, p, 0);
        }
        TLoweredOutput result{
            .Producers = {&node},
            .OutputType = std::move(stage.OutputType),
        };
        FinishStageOutput(ExecStages_[execStageId - 1].Operator, result, output, outConn, outLaneOffset);
        return result;
    }

    // Adds one task of `stage` from its record, reading `input` and writing `output`.
    template <class TNode>
    NScheduler::TTaskNode& AddStageNode(
        const TUnaryNodeStage<TNode>& stage,
        std::string kind,
        const std::string& label,
        TExecStageId execStageId,
        NScheduler::IConnection& input,
        size_t inputLane,
        NScheduler::IConnection& output,
        size_t outputLane)
    {
        auto body = stage.Node;
        body.In = {PortSpec(Graph_, &input, inputLane)};
        body.Out = PortSpec(Graph_, &output, outputLane);
        SetRowType(output, stage.OutputType);
        return AddNode({
            .ExecStageId = execStageId,
            .TaskGroupId = execStageId,
            .DebugKind = std::move(kind),
            .DebugLabel = label + stage.LabelDetail,
            .Body = std::move(body),
        });
    }

    // A grouping-sets aggregate stage for a given (already-lowered) input type.
    TUnaryNodeStage<NScheduler::TKernelNode> BuildGroupingSetsAggregateStage(
        const NQumir::NAst::TTypePtr& childType,
        TAggregateOperator& aggregate,
        std::string stage,
        TExecStageId execStageId)
    {
        using namespace NQumir::NAst;
        const auto& inputType = AggregateInputType(childType);
        const size_t numKeys = aggregate.GroupKeys().size();

        // Kernel input = leading i32 grouping id ++ nullable keys ++ args; the
        // masked batches the driver feeds match this layout column-for-column.
        std::vector<std::pair<std::string, TTypePtr>> extFields;
        extFields.emplace_back(TAggregateOperator::GroupingIdColumn, Types_->MakeInteger(TIntegerType::I32));
        for (size_t i = 0; i < inputType.Fields.size(); ++i) {
            auto [name, type] = inputType.Fields[i];
            if (i < numKeys && !IsNullableType(type)) {
                type = MakeNullableType(*Types_, type);
            }
            extFields.emplace_back(name, std::move(type));
        }
        auto extInput = Types_->MakeStruct(std::move(extFields));

        std::vector<std::string> extKeys;
        extKeys.reserve(numKeys + 1);
        extKeys.push_back(TAggregateOperator::GroupingIdColumn);
        for (const auto& key : aggregate.GroupKeys()) {
            extKeys.push_back(key);
        }

        auto spec = NKernel::BuildAggregateKernelSpec(
            *Types_, *Annotation_, *extInput, extKeys, aggregate.Aggs(),
            aggregate.EmptyInputGroups());
        spec.AggregateRowLayout = AggregateMayUseRowLayout(Settings_.Aggregate.Table, aggregate);
        auto outputType = ComputeAggregateOutputType(
            *Types_, childType, aggregate.GroupKeys(), aggregate.Aggs(), true,
            !aggregate.EmptyInputGroups().empty());

        // A set aggregated from a superset folds that set's output rows like
        // the combine phase, and seeds its group when it is an empty set.
        auto merge = BuildGroupingSetsCombineAggregate(aggregate);
        auto mergeSpec = NKernel::BuildAggregateKernelSpec(
            *Types_, *Annotation_, AggregateInputType(outputType), merge->GroupKeys(), merge->Aggs(),
            aggregate.EmptyInputGroups());
        mergeSpec.AggregateRowLayout = AggregateMayUseRowLayout(Settings_.Aggregate.Table, *merge);
        if (!SameFields(mergeSpec.OutputSchema, outputType)) {
            throw std::logic_error("grouping-sets merge must emit the rows it folds");
        }
        auto kernels = TKernelCompiler(KernelOptions(std::move(stage), execStageId))
            .CompileGroupingSetsAggregate(spec, mergeSpec);
        // The sets have no group estimates.
        const auto plan = PlanAggregateTable({}, kernels.Sets, Settings_.Aggregate.Table);
        const auto mergePlan = PlanAggregateTable({}, kernels.Merge, Settings_.Aggregate.Table);
        return {
            .Node = {.Kernel = {
                .Index = kernels.Sets.Kernel,
                .Words = GroupingSetsStageWords(
                    aggregate.GroupingSets(), numKeys, plan, kernels.Sets.StringMetadataBuffers,
                    mergePlan, kernels.Merge.StringMetadataBuffers),
            }},
            .OutputType = outputType,
            .LabelDetail = AggregateTableLabel(plan),
        };
    }

    // The compiled kernels of one aggregate stage and the table plan of its tasks.
    static const NQumir::NAst::TStructType& AggregateInputType(const NQumir::NAst::TTypePtr& type)
    {
        auto* inputType = static_cast<const NQumir::NAst::TStructType*>(type);
        if (!inputType) {
            throw std::logic_error("aggregate input must have TStructType");
        }
        return *inputType;
    }

    // Whether two row schemas have the same column names and types.
    static bool SameFields(
        const NQumir::NAst::TTypePtr& left, const NQumir::NAst::TTypePtr& right)
    {
        auto* a = static_cast<const NQumir::NAst::TStructType*>(left);
        auto* b = static_cast<const NQumir::NAst::TStructType*>(right);
        if (!a || !b || a->Fields.size() != b->Fields.size()) {
            return false;
        }
        for (size_t i = 0; i < a->Fields.size(); ++i) {
            const auto& [aName, aType] = a->Fields[i];
            const auto& [bName, bType] = b->Fields[i];
            if (aName != bName || !aType || aType != bType) {
                return false;
            }
        }
        return true;
    }

    // The project a partial aggregate's pipeline hands rows through with once
    // hashing stops paying off (kernel/state/aggregate.oz). It must produce
    // exactly the rows the table emits; without it the table is only bounded.
    std::optional<TProjectStagePlan> PartialAggregatePassThrough(
        TAggregateOperator& aggregate,
        const NQumir::NAst::TStructType& inputType,
        const NKernel::TOperatorKernelSpec& spec)
    {
        auto project = BuildAggregatePassThroughOperator(*Types_, aggregate);
        if (!project) {
            return std::nullopt;
        }
        auto planned = PlanProjectStage(
            *Types_, *project, inputType, *Annotation_, RuntimeContext_.get(), /*decodeCodes=*/true);
        if (SameFields(planned.OutputType, spec.OutputSchema)) {
            return planned;
        }
        if (Diagnostics_) {
            *Diagnostics_ << "partial aggregate pass-through schema differs from the table's\n";
        }
        return std::nullopt;
    }

    TPartialAggregatePolicy PartialAggregatePolicy() const
    {
        return {
            .SampleRows = Settings_.Aggregate.PartialSampleRows,
            .MinReduction = std::max<size_t>(Settings_.Aggregate.PartialMinReductionFactor, 1),
            .MaxGroups = static_cast<int64_t>(std::max<size_t>(Settings_.Aggregate.PartialMaxGroups, 1)),
        };
    }

    TUnaryNodeStage<NScheduler::TKernelNode> BuildSumRunsStage(
        const NQumir::NAst::TTypePtr& childType,
        const TAggregateOperator& aggregate,
        const std::string& group,
        TExecStageId stageId)
    {
        const auto spec = NKernel::BuildAggregateKernelSpec(
            *Types_, *Annotation_, AggregateInputType(childType), aggregate.GroupKeys(), aggregate.Aggs());
        const auto* schema = static_cast<const NQumir::NAst::TStructType*>(spec.OutputSchema);
        TKernelCompiler compiler(KernelOptions(group, stageId));
        const auto kernel = compiler.CompileSumRuns(spec);
        return {
            .Node = {.Kernel = {
                .Index = kernel.Index,
                .Words = {
                    NKernel::FixedValueWidth(schema->Fields[0].second),
                    NKernel::FixedValueWidth(schema->Fields[1].second),
                },
            }},
            .OutputType = spec.OutputSchema,
            .LabelDetail = " [adjacent keys]",
        };
    }

    // A plain aggregate stage; grouping sets take BuildGroupingSetsAggregateStage.
    // Combine phase for a parallelized grouping-sets aggregate: a plain grouped
    // aggregate over the partials, keyed by the grouping id
    // (leading key that keeps masked-NULL sets distinct) plus the original keys.
    NQumir::TIntrusivePtr<TAggregateOperator> BuildGroupingSetsCombineAggregate(
        TAggregateOperator& aggregate)
    {
        std::vector<std::string> keys;
        keys.reserve(aggregate.GroupKeys().size() + 1);
        keys.push_back(TAggregateOperator::GroupingIdColumn);
        for (const auto& key : aggregate.GroupKeys()) {
            keys.push_back(key);
        }
        return BuildAggregateCombineOperator(*Types_, aggregate, std::move(keys));
    }

    // child[N] -> partial-aggregate[N] -> gather(N->1) -> final-combine[1].
    TLoweredOutput LowerAggregateCascade(
        TAggregateOperator& aggregate,
        size_t lanes,
        NScheduler::IConnection& outConn,
        size_t outLaneOffset)
    {
        const auto partialStageId = NewAggregateStage(
            &aggregate, EAggregatePhase::Partial);
        auto& gatherRef = AddConn<NScheduler::TGatherConnection>(
            lanes, 1, "aggregate-cascade-gather");
        auto partial = LowerAggregateSink(
            aggregate, partialStageId, "aggregate partial", {}, std::nullopt, gatherRef, 0, false);
        auto partialType = partial.OutputType;
        const auto& partialNodes = partial.Producers;

        auto combineAgg = BuildAggregateCombineOperator(
            *Types_, aggregate, aggregate.GroupKeys());
        const auto combineStageId = NewAggregateStage(
            combineAgg.Get(), EAggregatePhase::Final, combineAgg);
        TPipelineInput gather{.Connection = &gatherRef};
        for (size_t m = 0; m < lanes; ++m) {
            gather.Producers.emplace_back(partialNodes[m], m);
        }
        return LowerInputAggregate(
            {std::move(gather)}, partialType,
            AggregateSink(*combineAgg, combineStageId, "aggregate combine", partialType, {}),
            outConn, outLaneOffset);
    }

    // child[N] -> partial grouping-sets aggregate[N] -> hash-shuffle by
    // (grouping id + keys) into `parts` -> grouped combine[parts]. Raw input
    // cannot be shuffled (coarse rollup sets group by a key prefix, scattering a
    // group across partitions); the partial materializes the masked keys and set
    // id first, so the (already small) partials shuffle into disjoint groups.
    TLoweredOutput LowerGroupingSetsCascade(
        TAggregateOperator& aggregate,
        size_t childLanes,
        NScheduler::IConnection& outConn,
        size_t outLaneOffset)
    {
        // Must match OutputLanes: with no group keys (only the empty set) there is
        // nothing to shuffle by, so the partials gather (N->1) into one global
        // group and the aggregate stays single-lane.
        const size_t parts =
            aggregate.GroupKeys().empty() ? 1 : GroupingSetsPartitions(aggregate, childLanes);

        auto& childRef = AddConn<NScheduler::TOneToOneConnection>(
            childLanes, childLanes, "grouping-sets-partial-input");
        auto childOut = Lower(aggregate.Input(), childRef);

        const auto partialStageId = NewAggregateStage(
            &aggregate, EAggregatePhase::Partial);
        const auto partialGroup = StageLabel(
            "aggregate-partial", partialStageId);
        auto partialStage =
            [&]() {
                TStageDiagnosticsScope diagnosticsScope(Diagnostics_, partialGroup);
                return BuildGroupingSetsAggregateStage(
                    childOut.OutputType, aggregate, partialGroup, partialStageId);
            }();
        auto partialType = partialStage.OutputType;
        auto* partialStruct =
            static_cast<const NQumir::NAst::TStructType*>(partialType);
        if (!partialStruct) {
            throw std::logic_error("grouping-sets partial output must have TStructType");
        }

        auto& partialRef = AddConn<NScheduler::TOneToOneConnection>(
            childLanes, childLanes, "grouping-sets-partial");
        std::vector<NScheduler::TTaskNode*> partialNodes;
        partialNodes.reserve(childLanes);
        for (size_t i = 0; i < childLanes; ++i) {
            auto& node = AddStageNode(
                partialStage, "aggregate", "aggregate partial", partialStageId,
                childRef, i, partialRef, i);
            Graph_.AddEdge(*childOut.Producers[i], node, childRef, i, i);
            partialNodes.push_back(&node);
        }

        auto combineAgg = BuildGroupingSetsCombineAggregate(aggregate);
        TKernelCompiler hashCompiler(KernelOptions(partialGroup, partialStageId));
        auto groupHash = hashCompiler.CompileAggregateHash(*partialStruct, combineAgg->GroupKeys());
        TLoweredOutput partialOut{
            .Producers = partialNodes,
            .OutputType = partialType,
        };
        auto exchange = BuildRepartitionExchange(
            partialOut,
            partialRef,
            childLanes,
            parts,
            AggregateHashPlan(groupHash),
            "grouping-sets-repartition",
            AggregateReadsHashes(*partialStruct, *combineAgg));

        const auto combineStageId = NewAggregateStage(
            combineAgg.Get(), EAggregatePhase::Final, combineAgg);
        return LowerInputAggregate(
            PartitionInputs(exchange), partialType,
            AggregateSink(
                *combineAgg, combineStageId, "aggregate combine", partialType, {}, std::nullopt,
                /*hasPrecomputedHash=*/true),
            outConn, outLaneOffset);
    }

    // child[N] -> local partial aggregate[N] -> hash repartition exchange
    // (N->parts) -> final combine aggregate[parts]. The two aggregate phases
    // have independent executable-stage identities; the shuffle records
    // carry the partitioning hash so a distributed scheduler can replace
    // only the transport between them.
    TLoweredOutput LowerGroupedAggregateCascade(
        TAggregateOperator& aggregate,
        size_t childLanes,
        NScheduler::IConnection& outConn,
        size_t outLaneOffset,
        bool sumRuns)
    {
        const size_t parts = AggregatePartitions(aggregate, childLanes);
        const auto partialStageId = NewAggregateStage(
            &aggregate, EAggregatePhase::Partial);
        const auto partialGroup = StageLabel(
            "aggregate-partial", partialStageId);
        auto& partialRef = AddConn<NScheduler::TOneToOneConnection>(
            childLanes, childLanes, "aggregate-partial-output");
        TLoweredOutput partialOut;
        if (sumRuns) {
            auto& childRef = AddConn<NScheduler::TOneToOneConnection>(
                childLanes, childLanes, "aggregate-partial-input");
            auto childOut = Lower(aggregate.Input(), childRef, 0, TCodeUse{});
            auto partialStage =
                [&]() {
                    TStageDiagnosticsScope diagnosticsScope(Diagnostics_, partialGroup);
                    return BuildSumRunsStage(childOut.OutputType, aggregate, partialGroup, partialStageId);
                }();
            partialOut.OutputType = partialStage.OutputType;
            for (size_t lane = 0; lane < childLanes; ++lane) {
                auto& node = AddStageNode(partialStage, "aggregate", "aggregate partial", partialStageId,
                    childRef, lane, partialRef, lane);
                Graph_.AddEdge(*childOut.Producers[lane], node, childRef, lane, lane);
                partialOut.Producers.push_back(&node);
            }
        } else {
            partialOut = LowerAggregateSink(
                aggregate, partialStageId, "aggregate partial", EstimateAggregateTask(aggregate, childLanes),
                PartialAggregatePolicy(), partialRef, 0, false);
        }
        auto partialType = partialOut.OutputType;
        auto* partialStruct = static_cast<const NQumir::NAst::TStructType*>(
            partialType);
        if (!partialStruct) {
            throw std::logic_error(
                "partial aggregate output must have TStructType");
        }

        auto combineAgg = BuildAggregateCombineOperator(
            *Types_, aggregate, aggregate.GroupKeys());
        const auto finalStageId = NewAggregateStage(
            combineAgg.Get(), EAggregatePhase::Final, combineAgg);

        TKernelCompiler hashCompiler(
            KernelOptions(partialGroup, partialStageId));
        auto groupHash = hashCompiler.CompileAggregateHash(
            *partialStruct, combineAgg->GroupKeys());
        auto exchange = BuildRepartitionExchange(
            partialOut,
            partialRef,
            childLanes,
            parts,
            AggregateHashPlan(groupHash),
            "aggregate-repartition",
            AggregateReadsHashes(*partialStruct, *combineAgg));
        return LowerInputAggregate(
            PartitionInputs(exchange), partialType,
            AggregateSink(
                *combineAgg, finalStageId, "aggregate final", partialType,
                EstimateAggregateTask(aggregate, parts), std::nullopt, /*hasPrecomputedHash=*/true),
            outConn, outLaneOffset);
    }

    // An aggregate reads codes on a one-to-one input; it hashes its keys.
    static TCodeUse AggregateInputCodes(const TAggregateOperator& aggregate) {
        return {
            .Accept = true,
            .Interned = {aggregate.GroupKeys().begin(), aggregate.GroupKeys().end()},
        };
    }

    TLoweredOutput LowerAggregate(
        TAggregateOperator& aggregate,
        NScheduler::IConnection& outConn,
        size_t outLaneOffset)
    {
        // Over HOP over a stream it ends in the windowed sink (AggregateSink), which closes windows on
        // the event time of the stream's scan; no partial phase, whose groups would wait for the end.
        const auto& stream = Windowing(aggregate.Input());
        const bool windowed = stream.Unbounded && stream.Windows == TStreamProperty::EWindows::Windowed;
        const size_t childLanes = OutputLanes(aggregate.Input());
        // Non-parallel input: single aggregate, nothing to parallelize.
        if (childLanes <= 1) {
            auto execStageId = NewExecStage(
                &aggregate, EExecPlanNodeKind::Aggregate);
            auto group = StageLabel("aggregate", execStageId);
            if (!aggregate.GroupingSets().empty()) {
                return LowerBlocking(
                    aggregate.Input(),
                    "aggregate",
                    group,
                    execStageId,
                    [&, group](const NQumir::NAst::TTypePtr& childType) {
                        return BuildGroupingSetsAggregateStage(
                            childType, aggregate, group, execStageId);
                    },
                    outConn,
                    outLaneOffset);
            }
            return LowerAggregateSink(
                aggregate, execStageId, "aggregate", EstimateAggregateTask(aggregate, 1), std::nullopt,
                outConn, outLaneOffset, true);
        }

        // Grouping sets over a parallel input: partial -> shuffle -> combine
        // cascade (the partial materializes the masked keys so they can shuffle).
        if (!aggregate.GroupingSets().empty()) {
            return LowerGroupingSetsCascade(aggregate, childLanes, outConn, outLaneOffset);
        }

        // A global aggregate (no group keys) over a parallel input: cascade
        // (partial -> gather -> combine) or gather into one aggregate.
        if (aggregate.GroupKeys().empty() || aggregate.IsGlobal()) {
            if (NScheduler::ShouldCascadeGlobalAggregate(aggregate, childLanes, Settings_)) {
                return LowerAggregateCascade(aggregate, childLanes, outConn, outLaneOffset);
            }
            const auto execStageId = NewExecStage(&aggregate, EExecPlanNodeKind::Aggregate);
            auto& gatherRef = AddConn<NScheduler::TGatherConnection>(childLanes, 1, "aggregate-input-gather");
            auto childOut = Lower(aggregate.Input(), gatherRef);
            TPipelineInput gather{.Connection = &gatherRef};
            for (size_t lane = 0; lane < childLanes; ++lane) {
                gather.Producers.emplace_back(childOut.Producers[lane], lane);
            }
            return LowerInputAggregate(
                {std::move(gather)}, childOut.OutputType,
                AggregateSink(aggregate, execStageId, "aggregate", childOut.OutputType, {}),
                outConn, outLaneOffset);
        }

        // Each group lies on one input lane: one complete aggregate per lane.
        if (KeptInputPartitioning(aggregate)) {
            const auto execStageId = NewExecStage(&aggregate, EExecPlanNodeKind::Aggregate);
            return LowerAggregateSink(
                aggregate, execStageId, "aggregate", EstimateAggregateTask(aggregate, childLanes), std::nullopt,
                outConn, outLaneOffset, true);
        }

        const bool sumRuns = !windowed && ShouldUseSumRuns(*Types_, aggregate, Settings_);
        if (sumRuns || (!windowed && NScheduler::ShouldUsePartialAggregate(aggregate, Settings_))) {
            return LowerGroupedAggregateCascade(
                aggregate, childLanes, outConn, outLaneOffset, sumRuns);
        }

        // Grouped aggregate: hash-shuffle the input by group key into `parts`
        // partition-local aggregates. Matching keys land in one partition, so
        // each computes complete groups; the parent gathers the partitions.
        const size_t parts = AggregatePartitions(aggregate, childLanes);
        auto& childConnRef = AddConn<NScheduler::TOneToOneConnection>(
            childLanes, childLanes, "aggregate-shuffle-input");
        auto childOut = Lower(aggregate.Input(), childConnRef);

        auto childType = childOut.OutputType;
        auto* childStruct =
            static_cast<const NQumir::NAst::TStructType*>(childType);
        if (!childStruct) {
            throw std::logic_error("aggregate input must have TStructType");
        }
        const auto execStageId = NewExecStage(
            &aggregate, EExecPlanNodeKind::Aggregate);
        TKernelCompiler hashCompiler(KernelOptions(StageLabel("aggregate", execStageId), execStageId));
        auto groupHash = hashCompiler.CompileAggregateHash(*childStruct, aggregate.GroupKeys());
        auto exchange = BuildRepartitionExchange(
            childOut,
            childConnRef,
            childLanes,
            parts,
            AggregateHashPlan(groupHash),
            "aggregate-repartition",
            AggregateReadsHashes(*childStruct, aggregate));
        return LowerInputAggregate(
            PartitionInputs(exchange), childType,
            AggregateSink(
                aggregate, execStageId, "aggregate", childType, EstimateAggregateTask(aggregate, parts),
                std::nullopt, /*hasPrecomputedHash=*/true),
            outConn, outLaneOffset);
    }

    // `op` is a limit or a skip.
    TLoweredOutput LowerLimit(
        const IOperator& op,
        NScheduler::TLimitNode node,
        NScheduler::IConnection& outConn,
        size_t outLaneOffset,
        const TCodeUse& codes)
    {
        const auto execStageId = NewExecStage(
            &op, EExecPlanNodeKind::Limit);
        return LowerBlocking(
            op.Inputs().front(),
            "limit",
            StageLabel("limit", execStageId),
            execStageId,
            [&](const NQumir::NAst::TTypePtr& childType) {
                return TUnaryNodeStage<NScheduler::TLimitNode>{
                    .Node = node,
                    .OutputType = childType,
                };
            },
            outConn,
            outLaneOffset,
            codes,
            TCodeUse{.Accept = true, .Interned = codes.Interned});
    }

    TLoweredOutput LowerLateMaterialize(
        TLateMaterializeOperator& late,
        NScheduler::IConnection& outConn,
        size_t outLaneOffset)
    {
        const auto execStageId = NewExecStage(
            &late, EExecPlanNodeKind::LateMaterialize);
        auto columns = late.Columns();
        auto& source = ResolveLateMaterializationSource(late);
        if (!source.EmitsRowId()) {
            throw std::logic_error(
                "late materialize source has not been bound to emit locators");
        }
        const auto& table = source.GetTable();
        TaskContext_.Tables.try_emplace(table->Path(), table);
        const auto locator = late.LocatorColumn();
        const auto outputType = late.OutputColumns();
        const size_t childLanes = OutputLanes(late.Input());
        NScheduler::IConnection* childConnection = nullptr;
        if (childLanes == 1) {
            childConnection = &AddConn<NScheduler::TOneToOneConnection>(
                1, 1, "late-lookup-input");
        } else {
            childConnection = &AddConn<NScheduler::TGatherConnection>(
                childLanes, 1, "late-lookup-input-gather");
        }
        auto childOut = Lower(late.Input(), *childConnection);

        auto* input = static_cast<const NQumir::NAst::TStructType*>(
            childOut.OutputType);
        if (!input) {
            throw std::logic_error(
                "late materialize input must have TStructType");
        }
        int32_t locatorColumn = -1;
        for (size_t i = 0; i < input->Fields.size(); ++i) {
            if (input->Fields[i].first == locator) {
                locatorColumn = static_cast<int32_t>(i);
                break;
            }
        }
        if (locatorColumn < 0) {
            throw std::logic_error(
                "late materialize input is missing locator column '" +
                locator + "'");
        }

        std::vector<std::string> physicalColumns;
        physicalColumns.reserve(columns.size());
        for (const auto& column : columns) {
            physicalColumns.push_back(column.PhysicalName);
        }
        if (physicalColumns.empty()) {
            throw std::logic_error(
                "late materialize requires at least one output column");
        }
        // Column decode costs can differ substantially. Four runnable ranges
        // per worker let work stealing smooth that skew while keeping all I/O
        // in the scheduler pool. With one worker oversubscription cannot help.
        constexpr size_t lookupTasksPerWorker = 4;
        const size_t workers = Settings_.Scheduler.EffectivePlanWidth();
        size_t maxThreadedLookupTasks = 1;
        if (workers > 1) {
            maxThreadedLookupTasks = workers >
                    std::numeric_limits<size_t>::max() / lookupTasksPerWorker
                ? std::numeric_limits<size_t>::max()
                : workers * lookupTasksPerWorker;
        }
        const size_t maxLookupTasks =
            Settings_.Scheduler.Mode ==
                    NScheduler::EExecutionMode::ThreadedScheduler
                ? maxThreadedLookupTasks
                : 1;
        const size_t lookupTaskCount = std::min(
            physicalColumns.size(), maxLookupTasks);

        NScheduler::IConnection* requests = childConnection;
        NScheduler::TTaskNode* broadcastNode = nullptr;
        if (lookupTaskCount > 1) {
            auto& broadcast = AddConn<NScheduler::TBroadcastConnection>(
                1, lookupTaskCount, "late-lookup-requests");
            SetRowType(broadcast, childOut.OutputType);
            // TBroadcastConnection requires one producer. This bridge turns
            // the already gathered locator stream into that producer.
            auto& forwardNode = AddNode({
                .TaskGroupId = NewTaskGroup(),
                .DebugKind = "late-lookup-broadcast",
                .DebugLabel = "late-lookup-broadcast",
                .Body = NScheduler::TForwardNode{
                    .In = PortSpec(Graph_, childConnection, 0),
                    .Out = PortSpec(Graph_, &broadcast, 0),
                },
            });
            for (size_t lane = 0; lane < childLanes; ++lane) {
                Graph_.AddEdge(
                    *childOut.Producers[lane],
                    forwardNode,
                    *childConnection,
                    lane,
                    0);
            }
            requests = &broadcast;
            broadcastNode = &forwardNode;
        }

        // One connection per lookup, typed by the columns it reads, so a cut
        // between a lookup and the merge carries its own row layouts.
        const auto outputLayouts = RowLayouts(outputType);
        std::vector<NScheduler::IConnection*> results;
        std::vector<NScheduler::TTaskNode*> lookupNodes;
        results.reserve(lookupTaskCount);
        lookupNodes.reserve(lookupTaskCount);
        for (size_t taskIndex = 0; taskIndex < lookupTaskCount; ++taskIndex) {
            // The lookup API exposes no per-column byte estimate, so divide
            // adjacent output columns by count. Oversubscription above limits
            // the impact of uneven ranges without coupling lowering to Parquet.
            const size_t begin =
                physicalColumns.size() * taskIndex / lookupTaskCount;
            const size_t end =
                physicalColumns.size() * (taskIndex + 1) / lookupTaskCount;
            auto& result = AddConn<NScheduler::TOneToOneConnection>(1, 1, "late-lookup-result");
            result.SetRowLayouts(std::vector<TValueLayout>(
                outputLayouts.begin() + begin, outputLayouts.begin() + end));
            results.push_back(&result);
            auto& node = AddNode({
                .ExecStageId = execStageId,
                .TaskGroupId = execStageId,
                .DebugKind = "late-lookup",
                .DebugLabel = "late-lookup",
                .Body = NScheduler::TLateLookupNode{
                    .In = PortSpec(Graph_, requests, taskIndex),
                    .Out = PortSpec(Graph_, &result, 0),
                    .Path = table->Path(),
                    .Columns = {
                        physicalColumns.begin() + begin,
                        physicalColumns.begin() + end},
                    .LocatorColumn = locatorColumn,
                },
            });
            if (broadcastNode) {
                Graph_.AddEdge(
                    *broadcastNode, node, *requests, 0, taskIndex);
            } else {
                for (size_t lane = 0; lane < childLanes; ++lane) {
                    Graph_.AddEdge(
                        *childOut.Producers[lane],
                        node,
                        *childConnection,
                        lane,
                        0);
                }
            }
            lookupNodes.push_back(&node);
        }

        NScheduler::TLateMergeNode mergeBody{
            .Out = PortSpec(Graph_, &outConn, outLaneOffset),
        };
        for (auto* result : results) {
            mergeBody.In.push_back(PortSpec(Graph_, result, 0));
        }
        auto& mergeNode = AddNode({
            .ExecStageId = execStageId,
            .TaskGroupId = execStageId,
            .DebugKind = "late-materialize",
            .DebugLabel = "late-materialize",
            .Body = std::move(mergeBody),
        });
        for (size_t taskIndex = 0; taskIndex < lookupTaskCount; ++taskIndex) {
            Graph_.AddEdge(*lookupNodes[taskIndex], mergeNode, *results[taskIndex]);
        }

        return TLoweredOutput{
            .Producers = {&mergeNode},
            .OutputType = outputType,
        };
    }

    TLoweredOutput LowerSortLike(
        const TOperatorPtr& input,
        const std::vector<TSortKey>& sortKeys,
        std::string_view kernelName,
        std::optional<int64_t> topLimit,
        const void* sortOp,
        NScheduler::IConnection& outConn,
        size_t outLaneOffset)
    {
        const auto execStageId = NewExecStage(
            static_cast<const IOperator*>(sortOp),
            kernelName == "top-sort"
                ? EExecPlanNodeKind::TopSort
                : EExecPlanNodeKind::Sort);
        auto group = StageLabel(kernelName, execStageId);
        return LowerBlocking(
            input,
            std::string(kernelName),
            group,
            execStageId,
            [&, group](const NQumir::NAst::TTypePtr& childType) {
                return TUnaryNodeStage<NScheduler::TKernelNode>{
                    .Node = {.Kernel = BuildSortPlanData(
                        *Types_, childType, sortKeys, kernelName, topLimit,
                        KernelOptions(group, execStageId))},
                    .OutputType = childType,
                };
            },
            outConn,
            outLaneOffset);
    }

    struct TSortMergeResult {
        NScheduler::TTaskNode* Merge = nullptr;
        NQumir::NAst::TTypePtr OutputType = nullptr;
    };

    // Builds `child[N] -> local-(top-)sort[N] -> merge`, writing the merged
    // stream to mergeOut. When topLimit is set each local task is a top-sort
    // keeping its local top-K; otherwise a full local sort. Assumes N > 1.
    TSortMergeResult BuildSortMerge(
        const TOperatorPtr& input,
        const std::vector<TSortKey>& sortKeys,
        std::string_view kernelName,
        std::optional<int64_t> topLimit,
        const void* sortOp,
        NScheduler::IConnection& mergeOut,
        size_t mergeOutLaneOffset)
    {
        const size_t lanes = OutputLanes(input);
        const auto execStageId = NewExecStage(
            static_cast<const IOperator*>(sortOp),
            kernelName == "top-sort"
                ? EExecPlanNodeKind::TopSort
                : EExecPlanNodeKind::Sort);
        auto& childConnRef = AddConn<NScheduler::TOneToOneConnection>(
            lanes, lanes, "sort-merge-input");
        auto childOut = Lower(input, childConnRef);

        auto childType = childOut.OutputType;
        auto localSortGroup = StageLabel(kernelName, execStageId);
        auto plan = [&]() {
            TStageDiagnosticsScope diagnosticsScope(Diagnostics_, localSortGroup);
            return BuildSortPlanData(
                *Types_, childType, sortKeys, kernelName, topLimit,
                KernelOptions(localSortGroup, execStageId));
        }();

        // One local (top-)sort per input lane, each writing a sorted run.
        const auto layouts = RowLayouts(childType);
        NScheduler::TSortMergeNode mergeBody{
            .Plan = {
                .OutputLayouts = layouts,
                .Keys = sortKeys,
                .KeyColumns = SortKeyColumns(*Types_, childType, sortKeys),
            },
        };
        std::vector<NScheduler::IConnection*> runConns;
        std::vector<NScheduler::TTaskNode*> localSorts;
        runConns.reserve(lanes);
        localSorts.reserve(lanes);
        for (size_t i = 0; i < lanes; ++i) {
            auto& runRef = AddConn<NScheduler::TOneToOneConnection>(
                1, 1, "sort-run-" + std::to_string(i));
            runRef.SetRowLayouts(layouts);
            auto& node = AddNode({
                .ExecStageId = execStageId,
                .TaskGroupId = execStageId,
                .DebugKind = std::string(kernelName),
                .DebugLabel = std::string(kernelName),
                .Body = NScheduler::TKernelNode{
                    .In = {PortSpec(Graph_, &childConnRef, i)},
                    .Out = PortSpec(Graph_, &runRef, 0),
                    .Kernel = plan,
                },
            });
            Graph_.AddEdge(*childOut.Producers[i], node, childConnRef, i, i);
            runConns.push_back(&runRef);
            mergeBody.In.push_back(PortSpec(Graph_, &runRef, 0));
            localSorts.push_back(&node);
        }

        mergeBody.Out = PortSpec(Graph_, &mergeOut, mergeOutLaneOffset);
        mergeOut.SetRowLayouts(layouts);
        auto& mergeNode = AddNode({
            .TaskGroupId = NewTaskGroup(),
            .DebugKind = "merge",
            .DebugLabel = "merge",
            .Body = std::move(mergeBody),
        });
        for (size_t i = 0; i < lanes; ++i) {
            Graph_.AddEdge(*localSorts[i], mergeNode, *runConns[i], 0, 0);
        }

        return TSortMergeResult{.Merge = &mergeNode, .OutputType = childType};
    }

    // Partitioned sort: sort each input lane locally, then k-way merge the
    // sorted runs (`sort -> merge`). Falls back to a single gathered sort when
    // there is only one input lane.
    TLoweredOutput LowerSort(
        TSortOperator& sort,
        NScheduler::IConnection& outConn,
        size_t outLaneOffset)
    {
        if (OutputLanes(sort.Input()) <= 1) {
            return LowerSortLike(
                sort.Input(), sort.Keys(), "sort", std::nullopt, &sort, outConn, outLaneOffset);
        }
        auto merged = BuildSortMerge(
            sort.Input(), sort.Keys(), "sort", std::nullopt, &sort, outConn, outLaneOffset);
        return TLoweredOutput{
            .Producers = {merged.Merge},
            .OutputType = std::move(merged.OutputType),
        };
    }

    // Partitioned top-sort: local top-K per lane, k-way merge the sorted runs,
    // then a final limit (`top-sort -> merge -> limit`). Falls back to a single
    // gathered top-sort when there is only one input lane.
    TLoweredOutput LowerTopSort(
        TTopSortOperator& sort,
        NScheduler::IConnection& outConn,
        size_t outLaneOffset)
    {
        if (OutputLanes(sort.Input()) <= 1) {
            return LowerSortLike(
                sort.Input(), sort.Keys(), "top-sort", sort.Limit(), &sort, outConn, outLaneOffset);
        }
        auto& mergeConnRef = AddConn<NScheduler::TOneToOneConnection>(
            1, 1, "top-sort-merge-output");
        auto merged = BuildSortMerge(
            sort.Input(), sort.Keys(), "top-sort", sort.Limit(), &sort, mergeConnRef, 0);

        auto& limitNode = AddNode({
            .TaskGroupId = NewTaskGroup(),
            .DebugKind = "limit",
            .DebugLabel = "limit",
            .Body = NScheduler::TLimitNode{
                .In = PortSpec(Graph_, &mergeConnRef, 0),
                .Out = PortSpec(Graph_, &outConn, outLaneOffset),
                .Limit = sort.Limit(),
            },
        });
        Graph_.AddEdge(*merged.Merge, limitNode, mergeConnRef, 0, 0);

        return TLoweredOutput{
            .Producers = {&limitNode},
            .OutputType = std::move(merged.OutputType),
        };
    }

    // Keyless (nested-loop) join with a scalar (broadcast) side:
    //   vector[N] x Broadcast(scalar) -> local cross[N] -> filter(residual) ->
    //   parent gather. The scalar side is lowered, gathered to one lane, and
    //   forwarded into a broadcast connection replicated to every vector lane.
    //   The vector side is the left input, or the right one when an inner join
    //   chooses so by cost (KeylessJoinPlan). RIGHT / FULL gather the vector
    //   side to one lane.
    //   Only an inner join filters the product by its residual; the other
    //   types evaluate the residual in the kernel, where it decides matches.
    TLoweredOutput LowerCrossJoin(
        TJoinOperator& join,
        NScheduler::IConnection& outConn,
        size_t outLaneOffset)
    {
        const auto crossStageId = NewExecStage(
            &join, EExecPlanNodeKind::CrossJoin);
        const auto [streamRight, lanes] = KeylessJoinPlan(join);
        const auto& vectorOp = streamRight ? join.Right() : join.Left();
        const auto& scalarOp = streamRight ? join.Left() : join.Right();
        // Input index of each side in the exec plan: left is 0, right is 1.
        const size_t vectorExecInput = streamRight ? 1 : 0;
        const size_t scalarExecInput = 1 - vectorExecInput;
        const size_t vectorLanes = OutputLanes(vectorOp);
        const bool gatherVector = lanes != vectorLanes;

        // Vector (streamed, partitioned) side.
        NScheduler::IConnection* vectorRef = nullptr;
        if (gatherVector) {
            vectorRef = &AddConn<NScheduler::TGatherConnection>(
                vectorLanes, lanes, "cross-vector-gather");
        } else {
            vectorRef = &AddConn<NScheduler::TOneToOneConnection>(
                lanes, lanes, "cross-vector-input");
        }
        auto vectorOut = Lower(vectorOp, *vectorRef);

        const size_t scalarLanes = OutputLanes(scalarOp);
        TLoweredOutput scalarOut;
        NScheduler::IConnection* scalarInput = nullptr;
        NScheduler::TTaskNode* scalarBroadcastProducer = nullptr;
        const bool directScalar = lanes == 1 && scalarLanes == 1;
        if (directScalar) {
            scalarInput = &AddConn<NScheduler::TOneToOneConnection>(
                1, 1, "cross-right-input");
            scalarOut = Lower(scalarOp, *scalarInput);
        } else {
            // Scalar (buffered, broadcast) side: lower it, gather to one lane,
            // then forward into a broadcast connection replicated to every
            // vector lane.
            auto& scalarGatherRef = AddConn<NScheduler::TGatherConnection>(
                scalarLanes, 1, "cross-scalar-gather");
            scalarOut = Lower(scalarOp, scalarGatherRef);

            auto& broadcastRef = AddConn<NScheduler::TBroadcastConnection>(
                1, lanes, "cross-scalar-broadcast");
            SetRowType(broadcastRef, scalarOut.OutputType);

            auto& fwdNode = AddNode({
                .TaskGroupId = NewTaskGroup(),
                .DebugKind = "broadcast",
                .DebugLabel = "broadcast",
                .Body = NScheduler::TForwardNode{
                    .In = PortSpec(Graph_, &scalarGatherRef, 0),
                    .Out = PortSpec(Graph_, &broadcastRef, 0),
                },
            });
            for (size_t m = 0; m < scalarLanes; ++m) {
                Graph_.AddEdge(
                    *scalarOut.Producers[m], fwdNode, scalarGatherRef, m, 0);
            }
            scalarInput = &broadcastRef;
            scalarBroadcastProducer = &fwdNode;
        }

        auto leftType = streamRight ? scalarOut.OutputType : vectorOut.OutputType;
        auto rightType = streamRight ? vectorOut.OutputType : scalarOut.OutputType;
        auto crossTypeExp =
            ComputeJoinOutputType(*Types_, leftType, rightType, join.JoinType());
        if (!crossTypeExp) {
            throw std::logic_error(
                "cross join: " + crossTypeExp.error().ToString());
        }
        auto crossType = *crossTypeExp;

        auto* leftStruct = static_cast<const NQumir::NAst::TStructType*>(leftType);
        auto* rightStruct = static_cast<const NQumir::NAst::TStructType*>(rightType);
        if (!leftStruct || !rightStruct) {
            throw std::logic_error("scheduler cross join inputs must have TStructType");
        }
        const bool filtersProduct =
            join.JoinType() == EJoinType::Inner && join.Filter() != nullptr;
        auto kernelSpec = NKernel::BuildCrossJoinKernelSpec(
            *Types_, *leftStruct, *rightStruct, join.JoinType(),
            join.JoinType() == EJoinType::Inner ? nullptr : join.Filter());
        const auto crossGroup = StageLabel("cross-join", crossStageId);
        TKernelCompiler compiler(
            KernelOptions(crossGroup, crossStageId));
        const TStageKernel crossKernel{
            .Index = [&]() {
                TStageDiagnosticsScope diagnosticsScope(Diagnostics_, crossGroup);
                return compiler.CompileCrossJoin(kernelSpec).Index;
            }(),
            .Words = CrossJoinStageWords(join.JoinType(), streamRight, JoinOutputBatchRows),
        };

        NScheduler::IConnection* crossOut = &outConn;
        NScheduler::IConnection* residualConn = nullptr;
        if (filtersProduct) {
            residualConn = &AddConn<NScheduler::TOneToOneConnection>(
                lanes, lanes, "cross-residual-input");
            SetRowType(*residualConn, crossType);
            crossOut = residualConn;
        }

        auto& leftInput = streamRight ? *scalarInput : *vectorRef;
        auto& rightInput = streamRight ? *vectorRef : *scalarInput;
        std::vector<NScheduler::TTaskNode*> crossNodes;
        crossNodes.reserve(lanes);
        for (size_t m = 0; m < lanes; ++m) {
            auto& node = AddJoinNode(
                crossKernel, leftInput, m, rightInput, m, *crossOut, m, crossStageId, JoinDebugLabel(join));
            if (gatherVector) {
                for (size_t s = 0; s < vectorLanes; ++s) {
                    Graph_.AddEdge(
                        *vectorOut.Producers[s], node, *vectorRef, s, m, vectorExecInput);
                }
            } else {
                Graph_.AddEdge(
                    *vectorOut.Producers[m], node, *vectorRef, m, m, vectorExecInput);
            }
            if (directScalar) {
                Graph_.AddEdge(
                    *scalarOut.Producers[0], node, *scalarInput, 0, 0, scalarExecInput);
            } else {
                Graph_.AddEdge(
                    *scalarBroadcastProducer, node, *scalarInput, 0, m, scalarExecInput);
            }
            crossNodes.push_back(&node);
        }

        if (!filtersProduct) {
            return TLoweredOutput{
                .Producers = std::move(crossNodes),
                .OutputType = std::move(crossType),
            };
        }

        // Residual predicate is a plain filter over the glued schema.
        auto filterOp =
            NQumir::MakeIntrusive<TFilterOperator>(*Types_, join.Left(), join.Filter());
        // The synthetic filter consumes the cross output, including both
        // inputs. Its constructor inherits only the left input's schema.
        filterOp->Type = Types_->MakeFunction(
            std::vector<NQumir::NAst::TTypePtr>{crossType}, crossType);
        const auto residualStageId = NewExecStage(
            &join, EExecPlanNodeKind::CrossResidualFilter);
        // The residual is a separate executable stage even though its semantic
        // metadata points at the owning join operator.
        TOpenPipeline pipeline{
            .Inputs = LaneInputs(crossNodes, *residualConn),
            .InputType = crossType,
            .OutputType = crossType,
        };
        {
            TStageDiagnosticsScope diagnosticsScope(
                Diagnostics_, StageLabel("cross-residual-filter", residualStageId));
            auto planned = PlanFilterStage(
                *Types_, *filterOp, RowStruct(crossType), *Annotation_, RuntimeContext_.get());
            pipeline.OutputType = planned.OutputType;
            pipeline.Steps.push_back({
                .Kind = EPipelineStepKind::Filter,
                .Plan = std::move(planned.Plan),
                .Spec = std::move(planned.Spec),
                .StageId = residualStageId,
                .Label = "filter",
                .OutputType = planned.OutputType,
            });
        }
        return {
            .Producers = AddPipelineTasks(pipeline, nullptr, outConn, outLaneOffset),
            .OutputType = pipeline.OutputType,
        };
    }

    TLoweredOutput LowerJoin(
        TJoinOperator& join,
        NScheduler::IConnection& outConn,
        size_t outLaneOffset)
    {
        using namespace NQumir::NAst;
        const size_t leftLanes = OutputLanes(join.Left());
        const size_t rightLanes = OutputLanes(join.Right());
        const auto& exchange = JoinExchange(join);
        const size_t joinParts = exchange.Partitions;
        auto& leftPipeRef = AddConn<NScheduler::TOneToOneConnection>(
            leftLanes, leftLanes, "join-left-input");
        auto leftOut = Lower(join.Left(), leftPipeRef);

        auto& rightPipeRef = AddConn<NScheduler::TOneToOneConnection>(
            rightLanes, rightLanes, "join-right-input");
        auto rightOut = Lower(join.Right(), rightPipeRef);

        auto leftType = leftOut.OutputType;
        auto rightType = rightOut.OutputType;
        auto* leftStruct = static_cast<const TStructType*>(leftType);
        auto* rightStruct = static_cast<const TStructType*>(rightType);
        if (!leftStruct || !rightStruct) {
            throw std::logic_error("scheduler join inputs must have TStructType");
        }

        auto kernelSpec = NKernel::BuildJoinKernelSpec(
            *Types_, *leftStruct, *rightStruct, join.Keys(), join.JoinType(), join.Filter());
        const auto execStageId = NewExecStage(
            &join, EExecPlanNodeKind::Join);
        const auto joinGroup = StageLabel("join", execStageId);
        TKernelCompiler compiler(
            KernelOptions(joinGroup, execStageId));
        const auto buildSide = ChooseJoinBuildSide(join, Settings_.Join.Table);
        const bool rowTable = UsesRowJoinTable(join, buildSide);
        auto compileJoin = [&]() -> TStageKernel {
            TStageDiagnosticsScope diagnosticsScope(Diagnostics_, joinGroup);
            if (rowTable) {
                // Per task: a join over 16 partitions holds about 256 MiB of probe rows.
                constexpr uint64_t ProbeHoldBytes = 16u << 20;
                const auto kernels = compiler.CompileRowJoin(kernelSpec, buildSide == EJoinBuildSide::Left);
                return {.Index = kernels.Kernel, .Words = RowJoinStageWords(kernels, buildSide, ProbeHoldBytes)};
            }
            const auto kernels = compiler.CompileJoin(kernelSpec);
            return {.Index = kernels.Kernel, .Words = JoinStageWords(kernels, join.JoinType(), buildSide)};
        };

        // Index 0 is the left side. A runtime filter's build lanes come first.
        std::array<TLoweredOutput*, 2> outs{&leftOut, &rightOut};
        std::array<NScheduler::IConnection*, 2> pipes{&leftPipeRef, &rightPipeRef};
        const std::array<size_t, 2> lanes{leftLanes, rightLanes};
        // Whether a side's shuffle may reuse the join hashes on its input.
        std::array<bool, 2> reuseInputHash{};
        // A stream is never built, so it is the side opposite a stream join's build side.
        const auto streamBuild = StreamJoinBuildSide(join);
        const std::array<bool, 2> streamInput{
            streamBuild == EJoinFilterSide::Right, streamBuild == EJoinFilterSide::Left};
        // The probe side is lowered, so its consumers know their scans.
        const bool keyRanges = join.RuntimeFilter() && HasFilterScans(join.RuntimeFilter()->Id);
        std::optional<TJoinHashKernels> hashKernels;
        if (join.RuntimeFilter() || (!exchange.KeepLeft && !exchange.KeepRight)) {
            hashKernels = compiler.CompileJoinHash(kernelSpec, keyRanges);
        }
        auto joinHash = [&](size_t side) {
            return TJoinHashPlanData{
                .Kernel = hashKernels->Kernel,
                .Entry = static_cast<uint32_t>(side),
                .KeyColumns = side == 0 ? hashKernels->LeftKeyColumns : hashKernels->RightKeyColumns,
            };
        };
        if (const auto& runtimeFilter = join.RuntimeFilter()) {
            if (!RuntimeContext_->RuntimeFilterKernels) {
                const auto kernel = compiler.CompileRuntimeFilter();
                RuntimeContext_->RuntimeFilterKernels = kernel.Slot;
                RuntimeContext_->RuntimeFilterKernel = kernel.Index;
            }
            if (!RuntimeFilterBindings_) {
                RuntimeFilterBindings_ =
                    std::make_shared<TLocalRuntimeFilterBindingFactory>();
            }
            const size_t build = runtimeFilter->BuildSide == EJoinFilterSide::Left ? 0 : 1;
            const auto filterIndex = static_cast<uint32_t>(FilterBindingSpecs_.size());
            // Every build lane contributes before publication. Probe tasks
            // wait for the complete filter.
            FilterBindingSpecs_.push_back({
                .Id = runtimeFilter->Id,
                .ProducerCount = static_cast<uint32_t>(lanes[build]),
                .BloomBytes = ChooseRuntimeBloomBytes(join, runtimeFilter->BuildSide),
            });
            NScheduler::AppendRuntimeFilterBindings(FilterBindingSpecs_, *RuntimeFilterBindings_, TaskContext_);
            auto& published = AddConn<NScheduler::TOneToOneConnection>(
                lanes[build], lanes[build], "runtime-filter-build");
            SetRowType(published, outs[build]->OutputType);
            const auto group = NewTaskGroup();
            std::vector<NScheduler::TTaskNode*> nodes;
            for (size_t lane = 0; lane < lanes[build]; ++lane) {
                auto& node = AddNode({
                    .TaskGroupId = group,
                    .DebugKind = "runtime-filter-build",
                    .DebugLabel = "runtime-filter-build " + std::to_string(runtimeFilter->Id),
                    .Body = NScheduler::TRuntimeFilterBuildNode{
                        .In = PortSpec(Graph_, pipes[build], lane),
                        .Out = PortSpec(Graph_, &published, lane),
                        .Hash = joinHash(build),
                        .Filter = filterIndex,
                        .KeyRanges = keyRanges,
                    },
                });
                Graph_.AddEdge(*outs[build]->Producers[lane], node, *pipes[build], lane, lane);
                nodes.push_back(&node);
            }
            outs[build]->Producers = nodes;
            pipes[build] = &published;
            // The build lanes pass their join hashes on.
            kernelSpec.HasPrecomputedHash[build] = true;
            reuseInputHash[build] = true;
            // TRowSet::Hash has no key identity. Another consumer on this
            // path may leave a hash for a different join key, and a nested
            // join may produce its own hash-bearing rowsets. Recompute in
            // those cases before partitioning this join.
            std::vector<const IOperator*> hashed;
            reuseInputHash[1 - build] = CanReuseRuntimeFilterHash(
                build == 0 ? join.Right() : join.Left(), runtimeFilter->Id, hashed);
            if (reuseInputHash[1 - build]) {
                // No other join gets to these operators: the plan is a tree, a shared CTE is a leaf of it,
                // and the search ends at the nearest filters or join.
                for (const auto* op : hashed) {
                    KeptHashes_.emplace(op, runtimeFilter->Id);
                }
            }
            FilterProducers_.push_back(TFilterProducerTasks{
                .Id = runtimeFilter->Id,
                .KernelSpec = kernelSpec,
                .HashKernels = *hashKernels,
                .Filter = filterIndex,
                .Nodes = std::move(nodes),
                .BuildSide = runtimeFilter->BuildSide,
                .ExecStageId = execStageId,
                .Group = joinGroup,
                .KeyRanges = keyRanges,
            });
        }

        if (leftLanes == 1 && rightLanes == 1 && joinParts == 1) {
            auto& node = AddJoinNode(
                compileJoin(), *pipes[0], 0, *pipes[1], 0, outConn, outLaneOffset, execStageId, JoinDebugLabel(join));
            Graph_.AddEdge(*outs[0]->Producers[0], node, *pipes[0], 0, 0);
            Graph_.AddEdge(*outs[1]->Producers[0], node, *pipes[1], 0, 0, 1);
            return TLoweredOutput{
                .Producers = {&node},
                .OutputType = kernelSpec.OutputSchema,
            };
        }

        // A kept side reads its own lanes; the other sides shuffle.
        const std::array<std::string, 2> labels{"join-left-repartition", "join-right-repartition"};
        std::array<std::optional<TRepartitionExchange>, 2> shuffles;
        if (exchange.KeepLeft || exchange.KeepRight) {
            const size_t side = exchange.KeepLeft ? 1 : 0;
            if (!exchange.KeepLeft || !exchange.KeepRight) {
                // The kept side's hash over this side's keys in its order.
                std::vector<std::string> columns;
                for (const auto position : exchange.KeyOrder) {
                    const auto& key = join.Keys()[position];
                    columns.push_back(side == 0 ? key.Left : key.Right);
                }
                const auto& schema = side == 0 ? *leftStruct : *rightStruct;
                const auto hash = AggregateHashPlan(compiler.CompileAggregateHash(schema, columns));
                // It is the join's own hash when it hashes the whole join key.
                const bool joinHashAlike =
                    std::ranges::equal(exchange.KeyOrder, std::views::iota(size_t{0}, join.Keys().size()))
                    && exchange.Hash == JoinKeyHashName(*Types_, *leftStruct, *rightStruct, join.Keys());
                // When it is not, only the routing needs it and the join hashes again: a filter
                // build side that shuffles here hashes its key three times (permuted keys or
                // another key type).
                kernelSpec.HasPrecomputedHash[side] = joinHashAlike;
                shuffles[side] = BuildRepartitionExchange(*outs[side], *pipes[side], lanes[side], joinParts,
                    hash, labels[side], joinHashAlike, reuseInputHash[side] && joinHashAlike, streamInput[side]);
            }
        } else {
            kernelSpec.HasPrecomputedHash = {true, true};
            for (size_t side = 0; side < 2; ++side) {
                shuffles[side] = BuildRepartitionExchange(*outs[side], *pipes[side], lanes[side], joinParts,
                    joinHash(side), labels[side], /*outputHash=*/true, reuseInputHash[side], streamInput[side]);
            }
        }
        const auto joinKernel = compileJoin();

        // Partition j of a kept side is its lane j; of a shuffled side, the
        // gather of its shuffle tasks. Exec input 0 is the left side.
        auto port = [&](size_t side, size_t j) -> std::pair<NScheduler::IConnection*, size_t> {
            if (shuffles[side]) {
                return {shuffles[side]->Partitions[j], 0};
            }
            return {pipes[side], j};
        };
        TLoweredOutput result;
        result.OutputType = kernelSpec.OutputSchema;
        result.Producers.reserve(joinParts);
        for (size_t j = 0; j < joinParts; ++j) {
            const auto [left, leftLane] = port(0, j);
            const auto [right, rightLane] = port(1, j);
            auto& node = AddJoinNode(
                joinKernel, *left, leftLane, *right, rightLane, outConn, j + outLaneOffset, execStageId,
                JoinDebugLabel(join));
            for (size_t side = 0; side < 2; ++side) {
                if (!shuffles[side]) {
                    Graph_.AddEdge(*outs[side]->Producers[j], node, *pipes[side], j, j, side);
                    continue;
                }
                const auto& shuffle = *shuffles[side];
                for (size_t s = 0; s < shuffle.Nodes.size(); ++s) {
                    Graph_.AddEdge(*shuffle.Nodes[s], node, *shuffle.Partitions[j], s, 0, side);
                }
            }
            result.Producers.push_back(&node);
        }
        return result;
    }

    // A HOP task per input lane. The windows lie on one absolute grid, so the lanes need
    // no exchange and keep the partitioning of their input.
    TLoweredOutput LowerHop(
        THopOperator& hop,
        NScheduler::IConnection& outConn,
        size_t outLaneOffset)
    {
        const auto execStageId = NewExecStage(&hop, EExecPlanNodeKind::Hop);
        const auto group = StageLabel("hop", execStageId);
        auto buildStage = [&](const NQumir::NAst::TTypePtr& childType) {
            const auto& input = RowStruct(childType);
            TKernelCompiler compiler(KernelOptions(group, execStageId));
            auto plan = NScheduler::CompileHopPlan(
                compiler, input, hop.TimeColumn(), hop.CarriedColumns(), hop.OutputsWindowStart(),
                hop.Slide(), hop.Size(), hop.Offset().value_or(0));
            if (!plan) {
                throw plan.error();
            }
            return TUnaryNodeStage<NScheduler::THopNode>{
                .Node = {.Plan = std::move(*plan)},
                .OutputType = hop.TaskRowType(*Types_, input),
            };
        };
        return LowerUnary(hop.Input(), "hop", group, execStageId, buildStage, outConn, outLaneOffset);
    }

    TUnaryNodeStage<NScheduler::TKernelNode> BuildWindowStage(
        const NQumir::NAst::TTypePtr& childType,
        TWindowOperator& window,
        std::string stage,
        TExecStageId execStageId)
    {
        return {
            .Node = {.Kernel = BuildWindowPlanData(*Types_,
                window, childType, KernelOptions(std::move(stage), execStageId)).Kernel},
            .OutputType = ComputeWindowOutputType(*Types_, childType, window.Functions()),
        };
    }

    // Whether a window over childLanes > 1 lanes takes key ranges of its sort
    // key instead of hash partitions (wiki Window-parallelism): auto does when
    // its partitions are too few to spread over the tasks, which hashing
    // balances only when there are many more partitions than tasks.
    bool UsesWindowRanges(const TWindowOperator& window, size_t childLanes) const {
        const auto mode = Settings_.Window.RangePartition;
        if (mode == NScheduler::EWindowRangeMode::Off || !WindowSupportsRanges(window)) {
            return false;
        }
        if (mode == NScheduler::EWindowRangeMode::On) {
            return true;
        }
        const auto& stats = window.Input()->Stats_;
        if (!stats || stats->RowCount < Settings_.Window.RangeMinRows) {
            return false;
        }
        constexpr uint64_t MinPartitionsPerTask = 16;
        const auto partitions = EstimateWindowPartitionCount(window);
        return partitions && *partitions < MinPartitionsPerTask * WindowPartitions(window, childLanes);
    }

    TLoweredOutput LowerWindow(
        TWindowOperator& window,
        NScheduler::IConnection& outConn,
        size_t outLaneOffset)
    {
        const size_t childLanes = OutputLanes(window.Input());
        const auto execStageId = NewExecStage(
            &window, EExecPlanNodeKind::Window);
        const auto windowGroup = StageLabel("window", execStageId);
        auto buildStage = [&, windowGroup](const NQumir::NAst::TTypePtr& childType) {
            return BuildWindowStage(childType, window, windowGroup, execStageId);
        };

        // Input lanes that hold whole window partitions need no exchange.
        if (KeepsInputPartitions(window)) {
            return LowerUnary(
                window.Input(), "window", windowGroup, execStageId, buildStage, outConn, outLaneOffset);
        }
        if (childLanes <= 1) {
            return LowerBlocking(
                window.Input(), "window", windowGroup, execStageId, buildStage, outConn, outLaneOffset);
        }
        if (UsesWindowRanges(window, childLanes)) {
            return LowerWindowRanges(window, childLanes, execStageId, windowGroup, outConn, outLaneOffset);
        }
        if (window.PartitionKeys().empty()) {
            auto& gatherRef = AddConn<NScheduler::TGatherConnection>(childLanes, 1, "window-input-gather");
            return AddBlockingStage(
                LowerExchangedWindowInput(window, gatherRef), gatherRef,
                "window", windowGroup, execStageId, buildStage, outConn, outLaneOffset);
        }

        const size_t parts = WindowPartitions(window, childLanes);
        auto& childConnRef = AddConn<NScheduler::TOneToOneConnection>(
            childLanes, childLanes, "window-shuffle-input");
        auto childOut = LowerExchangedWindowInput(window, childConnRef);

        auto childType = childOut.OutputType;
        auto* childStruct =
            static_cast<const NQumir::NAst::TStructType*>(childType);
        if (!childStruct) {
            throw std::logic_error("window input must have TStructType");
        }

        TKernelCompiler hashCompiler(KernelOptions(windowGroup, execStageId));
        auto partitionHash = hashCompiler.CompileAggregateHash(*childStruct, window.PartitionKeys());
        auto shuf = BuildRepartitionExchange(
            childOut,
            childConnRef,
            childLanes,
            parts,
            AggregateHashPlan(partitionHash),
            "window-repartition",
            /*outputHash=*/false);

        auto stage = [&]() {
            TStageDiagnosticsScope diagnosticsScope(Diagnostics_, windowGroup);
            return BuildWindowStage(childType, window, windowGroup, execStageId);
        }();

        TLoweredOutput result;
        result.OutputType = stage.OutputType;
        result.Producers.reserve(parts);
        for (size_t m = 0; m < parts; ++m) {
            auto body = stage.Node;
            body.In = {PortSpec(Graph_, shuf.Partitions[m], 0)};
            body.Out = PortSpec(Graph_, &outConn, m + outLaneOffset);
            auto& node = AddNode({
                .ExecStageId = execStageId,
                .TaskGroupId = execStageId,
                .DebugKind = "window",
                .DebugLabel = "window",
                .Body = std::move(body),
            });
            for (size_t s = 0; s < childLanes; ++s) {
                Graph_.AddEdge(*shuf.Nodes[s], node, *shuf.Partitions[m], s, 0);
            }
            result.Producers.push_back(&node);
        }
        return result;
    }

    // Lowers the input lanes of a window that an exchange separates from them
    // into conn. A bounded window's lanes first keep their own top K, the
    // partial phase, so the exchange carries only the rows that may pass.
    TLoweredOutput LowerExchangedWindowInput(TWindowOperator& window, NScheduler::IConnection& conn)
    {
        if (!window.TopK()) {
            return Lower(window.Input(), conn);
        }
        // Ranking functions ignore the frame.
        auto partial = NQumir::MakeIntrusive<TWindowOperator>(
            *Types_, window.Input(), window.PartitionKeys(), window.OrderKeys(), std::nullopt,
            std::vector<TWindowFunc>{});
        partial->MutableTopK() = window.TopK();
        const auto stageId = NewExecStage(partial.Get(), EExecPlanNodeKind::Window, partial);
        const auto group = StageLabel("window-partial", stageId);
        auto lowered = LowerUnary(
            window.Input(),
            "window partial",
            group,
            stageId,
            [&, group](const NQumir::NAst::TTypePtr& childType) {
                return BuildWindowStage(childType, *partial, group, stageId);
            },
            conn,
            0);
        // Lower names the rows of its connection; LowerUnary does not.
        SetRowType(conn, lowered.OutputType);
        return lowered;
    }

    // The range scheme (wiki Window-parallelism):
    //   child[N] -> window-sample[N] -rows-> window-route[N] -> window[P]
    //   window-sample -sample-> sort[1] -broadcast-> window-route
    // Each route lane sends range r its rows and then its partial carry.
    TLoweredOutput LowerWindowRanges(
        TWindowOperator& window,
        size_t lanes,
        TExecStageId execStageId,
        const std::string& windowGroup,
        NScheduler::IConnection& outConn,
        size_t outLaneOffset)
    {
        const size_t ranges = WindowPartitions(window, lanes);
        auto& childConn = AddConn<NScheduler::TOneToOneConnection>(
            lanes, lanes, "window-sample-input");
        auto childOut = LowerExchangedWindowInput(window, childConn);
        const auto childType = childOut.OutputType;

        TWindowPlanData plan;
        TStageKernel samplePlan;
        {
            TStageDiagnosticsScope diagnosticsScope(Diagnostics_, windowGroup);
            plan = BuildWindowPlanData(
                *Types_, window, childType, KernelOptions(windowGroup, execStageId), true);
            samplePlan = BuildSortPlanData(
                *Types_, childType, WindowSortKeys(window), "sort", std::nullopt, KernelOptions(windowGroup, execStageId));
        }
        const auto outputType = ComputeWindowOutputType(*Types_, childType, window.Functions());

        const auto layouts = RowLayouts(childType);
        auto& rowsConn = AddConn<NScheduler::TOneToOneConnection>(lanes, lanes, "window-sample-rows");
        auto& sampleConn = AddConn<NScheduler::TGatherConnection>(lanes, 1, "window-sample");
        auto& splitterConn = AddConn<NScheduler::TBroadcastConnection>(1, lanes, "window-splitters");
        rowsConn.SetRowLayouts(layouts);
        sampleConn.SetRowLayouts(layouts);
        splitterConn.SetRowLayouts(layouts);
        std::vector<NScheduler::IConnection*> rangeConns;
        std::vector<NScheduler::IConnection*> carryConns;
        for (size_t r = 0; r < ranges; ++r) {
            rangeConns.push_back(&AddConn<NScheduler::TGatherConnection>(lanes, 1, "window-range"));
            rangeConns.back()->SetRowLayouts(layouts);
            carryConns.push_back(&AddConn<NScheduler::TGatherConnection>(lanes, 1, "window-range-carry"));
            carryConns.back()->SetRowLayouts(plan.CarryLayouts);
            carryConns.back()->SetAuxiliary();
        }

        // About 64 sampled rows per range keep the largest range close to the mean.
        constexpr uint64_t SampleRowsPerRange = 64;
        const uint64_t sampleRows = (SampleRowsPerRange * ranges + lanes - 1) / lanes;
        const auto sampleGroup = NewTaskGroup();
        std::vector<NScheduler::TTaskNode*> samples;
        for (size_t p = 0; p < lanes; ++p) {
            auto& node = AddNode({
                .TaskGroupId = sampleGroup,
                .DebugKind = "window-sample",
                .DebugLabel = "window-sample",
                .Body = NScheduler::TWindowSampleNode{
                    .In = PortSpec(Graph_, &childConn, p),
                    .Out = {PortSpec(Graph_, &rowsConn, p), PortSpec(Graph_, &sampleConn, p)},
                    .Kernel = plan.Kernel.Index,
                    .SampleRows = sampleRows,
                },
            });
            Graph_.AddEdge(*childOut.Producers[p], node, childConn, p, p);
            samples.push_back(&node);
        }

        auto& sampleSort = AddNode({
            .TaskGroupId = NewTaskGroup(),
            .DebugKind = "window-sample-sort",
            .DebugLabel = "window-sample-sort",
            .Body = NScheduler::TKernelNode{
                .In = {PortSpec(Graph_, &sampleConn, 0)},
                .Out = PortSpec(Graph_, &splitterConn, 0),
                .Kernel = samplePlan,
            },
        });
        for (size_t p = 0; p < lanes; ++p) {
            Graph_.AddEdge(*samples[p], sampleSort, sampleConn, p, 0);
        }

        const auto routeGroup = NewTaskGroup();
        std::vector<NScheduler::TTaskNode*> routes;
        for (size_t p = 0; p < lanes; ++p) {
            std::vector<NScheduler::TPortSpec> outputs;
            for (auto* conn : rangeConns) {
                outputs.push_back(PortSpec(Graph_, conn, p));
            }
            for (auto* conn : carryConns) {
                outputs.push_back(PortSpec(Graph_, conn, p));
            }
            auto& node = AddNode({
                .TaskGroupId = routeGroup,
                .DebugKind = "window-route",
                .DebugLabel = "window-route",
                .Body = NScheduler::TWindowRouteNode{
                    .Left = PortSpec(Graph_, &splitterConn, p),
                    .Right = PortSpec(Graph_, &rowsConn, p),
                    .Out = std::move(outputs),
                    .Kernel = plan.Kernel.Index,
                    .CarryLayouts = plan.CarryLayouts,
                },
            });
            Graph_.AddEdge(sampleSort, node, splitterConn, 0, p);
            Graph_.AddEdge(*samples[p], node, rowsConn, p, p);
            routes.push_back(&node);
        }

        SetRowType(outConn, outputType);
        TLoweredOutput result;
        result.OutputType = outputType;
        result.Producers.reserve(ranges);
        for (size_t r = 0; r < ranges; ++r) {
            auto& node = AddNode({
                .ExecStageId = execStageId,
                .TaskGroupId = execStageId,
                .DebugKind = "window",
                .DebugLabel = "window",
                .Body = NScheduler::TKernelNode{
                    .In = {PortSpec(Graph_, rangeConns[r], 0), PortSpec(Graph_, carryConns[r], 0)},
                    .Out = PortSpec(Graph_, &outConn, r + outLaneOffset),
                    .Kernel = plan.Kernel,
                },
            });
            for (size_t p = 0; p < lanes; ++p) {
                Graph_.AddEdge(*routes[p], node, *rangeConns[r], p, 0);
                Graph_.AddEdge(*routes[p], node, *carryConns[r], p, 0);
            }
            result.Producers.push_back(&node);
        }
        return result;
    }

    TRepartitionExchange BuildRepartitionExchange(
        const TLoweredOutput& input,
        NScheduler::IConnection& inputConn,
        size_t inputLanes,
        size_t partitions,
        NScheduler::THashShuffleNode::THash hash,
        const std::string& label,
        bool outputHash,
        bool useInputHash = false,
        bool streamInput = false)
    {
        TRepartitionExchange side;
        const auto layouts = RowLayouts(input.OutputType);
        side.Partitions.reserve(partitions);
        // One slot per lane: a shuffle has lanes x partitions of them, each a batched rowset.
        for (size_t m = 0; m < partitions; ++m) {
            side.Partitions.push_back(&AddConn<NScheduler::TGatherConnection>(
                inputLanes, 1, label, /*capacity=*/1));
            side.Partitions.back()->SetRowLayouts(layouts);
        }
        side.Nodes.reserve(inputLanes);
        const auto shuffleTaskGroupId = NewTaskGroup();
        for (size_t p = 0; p < inputLanes; ++p) {
            std::vector<NScheduler::TPortSpec> outputs;
            outputs.reserve(partitions);
            for (auto* partition : side.Partitions) {
                outputs.push_back(PortSpec(Graph_, partition, p));
            }
            NScheduler::TNodeSpec record{
                .TaskGroupId = shuffleTaskGroupId,
                .DebugKind = "hash-shuffle",
                .DebugLabel = label,
                .Body = NScheduler::THashShuffleNode{
                    .In = PortSpec(Graph_, &inputConn, p),
                    .Out = std::move(outputs),
                    .Hash = hash,
                    .InputLayouts = layouts,
                    .TargetOutputBatchRows = Settings_.HashShuffle.TargetOutputBatchRows,
                    .MaxOutputBatchRows = Settings_.HashShuffle.MaxOutputBatchRows,
                    // A lane keeps an open batch per partition; 1 MiB bounds it for wide rows.
                    .TargetOutputBatchBytes = 1u << 20,
                    .UseInputHash = useInputHash,
                    .OutputHash = outputHash,
                    .StreamInput = streamInput,
                },
            };
            auto& node = AddNode(std::move(record));
            Graph_.AddEdge(*input.Producers[p], node, inputConn, p, p);
            side.Nodes.push_back(&node);
        }
        return side;
    }

    // The aggregate hash of a shuffle record.
    static TAggregateHashPlanData AggregateHashPlan(const TKernelCompiler::TAggregateHashDispatch& hash)
    {
        return {.Kernel = hash.Kernel, .KeyColumns = hash.KeyColumns};
    }

    // Adds one task of a join stage over its kernel: lane `leftLane` of
    // `left`, lane `rightLane` of `right`, lane `outputLane` of `output`.
    NScheduler::TTaskNode& AddJoinNode(
        TStageKernel kernel,
        NScheduler::IConnection& left,
        size_t leftLane,
        NScheduler::IConnection& right,
        size_t rightLane,
        NScheduler::IConnection& output,
        size_t outputLane,
        TExecStageId execStageId,
        std::string label)
    {
        return AddNode({
            .ExecStageId = execStageId,
            .TaskGroupId = execStageId,
            .DebugKind = "join",
            .DebugLabel = std::move(label),
            .Body = NScheduler::TKernelNode{
                .In = {PortSpec(Graph_, &left, leftLane), PortSpec(Graph_, &right, rightLane)},
                .Out = PortSpec(Graph_, &output, outputLane),
                .Kernel = std::move(kernel),
            },
        });
    }

public:
    TNodeSpecs& NodeSpecs() {
        return NodeSpecs_;
    }
    std::vector<NScheduler::TCteSpoolSpec>& CteSpools()
    {
        return CteSpools_;
    }
    std::vector<NScheduler::TCteConsumerStateSpec>& CteConsumerStates()
    {
        return CteConsumerStates_;
    }
    std::vector<NScheduler::TRuntimeFilterBindingSpec>& FilterBindingSpecs()
    {
        return FilterBindingSpecs_;
    }
    const std::shared_ptr<TRuntimeContext>& RuntimeContext() const
    {
        return RuntimeContext_;
    }
    std::vector<TLoweredExecStage>& ExecStages() {
        return ExecStages_;
    }
    std::vector<NScheduler::TRuntimeFilterDiagnostic>& RuntimeFilters() {
        return RuntimeFilters_;
    }

private:
    // Builds the task through the node factory.
    NScheduler::TTaskNode& AddNode(NScheduler::TNodeSpec record)
    {
        AppendKernelSlots();
        NScheduler::AppendCteObjects(CteSpools_, CteConsumerStates_, TaskContext_);
        return AddTask(Graph_, NodeSpecs_, std::move(record), TaskContext_);
    }

    // The slots of the kernels generated so far, which the new task may bind.
    void AppendKernelSlots()
    {
        for (size_t i = TaskContext_.Slots.size(); i < KernelSink_->size(); ++i) {
            TaskContext_.Slots.push_back((*KernelSink_)[i].Slot);
        }
    }

    TExecStageId NewExecStage(
        const IOperator* op,
        EExecPlanNodeKind kind,
        TOperatorPtr ownedOp = {})
    {
        const auto id = static_cast<TExecStageId>(ExecStages_.size() + 1);
        ExecStages_.push_back({
            .Id = id,
            .Kind = std::move(kind),
            .Operator = op,
            .OperatorOwner = std::move(ownedOp),
        });
        return id;
    }

    TExecStageId NewAggregateStage(
        const IOperator* op,
        EAggregatePhase phase,
        TOperatorPtr ownedOp = {})
    {
        const auto id = NewExecStage(
            op, EExecPlanNodeKind::Aggregate, std::move(ownedOp));
        ExecStages_.back().AggregatePhase = phase;
        return id;
    }

    NScheduler::TTaskGroupId NewTaskGroup() {
        return ++LastTaskGroupId_;
    }

    std::shared_ptr<NQumir::NAst::TTypeFactory> Types_;
    NScheduler::TTaskGraph& Graph_;
    NScheduler::TSettings Settings_;
    std::ostream* Diagnostics_;
    std::vector<TGeneratedKernel>* KernelSink_ = nullptr;
    const NKernel::TAnnotationContext* Annotation_ = nullptr;
    std::shared_ptr<IRuntimeFilterBindingFactory> RuntimeFilterBindings_;
    std::shared_ptr<TRuntimeContext> RuntimeContext_;
    // Slots follow KernelSink_; Tables reuses the plan's opened tables.
    NScheduler::TNodeTaskContext TaskContext_;
    std::unordered_set<const TSourceOperator*> SourcesFeedingJoins_;
    std::unordered_map<const IOperator*, uint64_t> RowsOnJoinLanes_;
    // The stream column whose event time its scan reports as its watermark.
    const std::optional<TEventTime> EventTime_;
    // Split planning includes Parquet predicate compilation and evaluation;
    // OutputLanes and LowerSource both query it. nullopt means "use the original
    // source", while an engaged empty vector is a proven empty scan.
    mutable std::unordered_map<const TSourceOperator*, TSourceSplits>
        ScanSplitCache_;
    // OutputLanes and the lowering read them; both memoize their subtree.
    mutable std::unordered_map<const IOperator*, std::optional<THashPartitioning>> Partitionings_;
    mutable std::unordered_map<const TJoinOperator*, TJoinExchange> JoinExchanges_;
    std::unordered_map<uint32_t, std::vector<TFilterConsumerTasks>> FilterConsumers_;
    // The filter of an operator whose hashes go on with its rows to the next join.
    // It is kept by operator: one outside the probe side of the filter's join can test it too.
    std::unordered_map<const IOperator*, uint32_t> KeptHashes_;
    std::vector<TMorselScan> MorselScans_;
    std::vector<TFilterProducerTasks> FilterProducers_;
    std::unordered_map<const TCteMaterialization*, TMaterializedProducer> Materialized_;
    TNodeSpecs NodeSpecs_;
    std::vector<NScheduler::TCteSpoolSpec> CteSpools_;
    std::vector<NScheduler::TCteConsumerStateSpec> CteConsumerStates_;
    std::vector<NScheduler::TRuntimeFilterBindingSpec> FilterBindingSpecs_;
    // The next TScanMorselsSpec::Queue: one per lowered source.
    uint32_t ScanMorselQueues_ = 0;
    std::vector<TLoweredExecStage> ExecStages_;
    std::vector<NScheduler::TRuntimeFilterDiagnostic> RuntimeFilters_;
    NScheduler::TTaskGroupId LastTaskGroupId_ =
        NScheduler::InvalidTaskGroupId;
};

} // namespace

namespace NScheduler {

bool ShouldUsePartialAggregate(
    const TAggregateOperator& aggregate,
    const TSettings& settings)
{
    if (!settings.Aggregate.EnablePartial ||
        aggregate.GroupKeys().empty() ||
        !aggregate.GroupingSets().empty())
    {
        return false;
    }

    const auto inputStats = aggregate.Input()->Stats_;
    if (!inputStats || inputStats->RowCount < settings.Aggregate.PartialMinInputRows) {
        return false;
    }

    // Statistics only rule the partial out; a partial phase that finds too
    // little reduction at run time still costs its sample and wider exchange
    // rows. The groups of a key are at least those of any part of it, so the
    // estimate for the keys that have statistics argues against the partial on
    // its own; a key without statistics can only add groups. When none has any,
    // the known part is one group, or one for each branch of a UNION ALL, and
    // the partial aggregate judges its reduction at run time
    // (kernel/state/aggregate.oz).
    const auto groups = EstimateGroups(aggregate.Input(), aggregate.GroupKeys());
    const uint64_t reduction = std::max<size_t>(
        settings.Aggregate.PartialMinReductionFactor, 1);
    return groups.Known <= std::max<uint64_t>(inputStats->RowCount / reduction, 1);
}

bool ShouldCascadeGlobalAggregate(
    const TAggregateOperator& aggregate,
    size_t inputLanes,
    const TSettings& settings)
{
    if (inputLanes <= 1) {
        return false;
    }
    switch (settings.Aggregate.CascadeGlobal) {
        case EGlobalCascadeMode::On:
            return true;
        case EGlobalCascadeMode::Off:
            return false;
        case EGlobalCascadeMode::Auto:
            break;
    }

    // The cascade saves the serial fold of the whole input but costs a second
    // compiled program, so it pays off from an input size on. The grouped
    // partial aggregate's bound is reused; it mainly guards the cold JIT cache.
    // Without an estimate: gather.
    const auto inputStats = aggregate.Input()->Stats_;
    return inputStats &&
        inputStats->RowCount >= settings.Aggregate.PartialMinInputRows;
}

// Rows, or aggregate groups, per partition: the default grain of a scan task
// ([scan] target_rows_per_task).
constexpr uint64_t ShuffleRowsPerPartition = 1u << 20;

size_t ChooseShufflePartitionCount(
    size_t inputLanes,
    std::optional<uint64_t> rows,
    const TSettings& settings)
{
    size_t partitions = settings.HashShuffle.PartitionCount;
    if (partitions == 0) {
        const size_t workers = settings.Scheduler.EffectivePlanWidth();
        // The input lanes, a size proxy, give the count without an estimate.
        partitions = std::min(inputLanes, std::max<size_t>(workers / 2, 1));
        if (rows) {
            const uint64_t wanted = *rows / ShuffleRowsPerPartition + (*rows % ShuffleRowsPerPartition != 0);
            partitions = std::max<size_t>(partitions, std::min<uint64_t>(wanted, workers));
        }
    }
    if (settings.HashShuffle.MaxPartitionCount != 0) {
        partitions = std::min(partitions, settings.HashShuffle.MaxPartitionCount);
    }
    return std::max<size_t>(partitions, 1);
}

namespace {

// The groups a plain grouped aggregate sizes its exchange by, or nullopt to keep
// the lane-based count.
std::optional<uint64_t> AggregateWideningGroups(
    const TAggregateOperator& aggregate,
    size_t inputLanes,
    const TSettings& settings)
{
    const auto inputStats = aggregate.Input()->Stats_;
    const auto estimatedGroups = EstimateAggregateGroupCount(aggregate);
    if (!inputStats || !estimatedGroups || !aggregate.Input()->Type) {
        return std::nullopt;
    }

    const auto inputStruct = aggregate.Input()->OutputColumns();
    if (!inputStruct) {
        return std::nullopt;
    }

    // String shuffle copies payload bytes and showed mixed results at full
    // fanout. Start with the statistically predictable fixed-width case.
    for (const auto& key : aggregate.GroupKeys()) {
        auto type = FieldType(inputStruct, key);
        if (!type) {
            return std::nullopt;
        }
        const bool isDecimal = IsDecimalType(
            UnwrapNullableType(type));
        type = UnwrapNamedValueType(
            UnwrapNullableType(type));
        const bool fixedWidth =
            static_cast<bool>(NQumir::NAst::TMaybeType<
                NQumir::NAst::TIntegerType>(type)) ||
            static_cast<bool>(NQumir::NAst::TMaybeType<
                NQumir::NAst::TFloatType>(type)) ||
            static_cast<bool>(NQumir::NAst::TMaybeType<
                NQumir::NAst::TBoolType>(type)) ||
            isDecimal;
        if (!fixedWidth) {
            return std::nullopt;
        }
    }

    // On smaller/filtered inputs the extra tasks and hash-shuffle fanout cost
    // more than the added aggregate parallelism saves. Require at least two
    // target-sized chunks of input per worker before widening.
    const size_t workers = settings.Scheduler.EffectivePlanWidth();
    if (inputStats->RowCount / ShuffleRowsPerPartition < 2 * workers) {
        return std::nullopt;
    }
    // At most one partition per input lane.
    return std::min<uint64_t>(*estimatedGroups, inputLanes * ShuffleRowsPerPartition);
}

} // namespace

size_t ChooseAggregatePartitionCount(
    const TAggregateOperator& aggregate,
    size_t inputLanes,
    const TSettings& settings)
{
    return ChooseShufflePartitionCount(
        inputLanes, AggregateWideningGroups(aggregate, inputLanes, settings), settings);
}

namespace {

void PrintGraphDiagnostics(
    std::ostream& out, const TTaskGraph& graph, const TSettings& settings)
{
    out << "\n========== SCHEDULER GRAPH ==========\n";
    out << "mode=" << static_cast<int>(settings.Scheduler.Mode)
        << " plan_width=" << settings.Scheduler.EffectivePlanWidth()
        << " rowset_queue=" << settings.Queue.RowsetCapacityPerLane
        << " scan_tasks=";
    if (settings.ScanSplit.MaxScanTasks == 0) {
        out << "auto";
    } else {
        out << settings.ScanSplit.MaxScanTasks;
    }
    if (settings.HashShuffle.PartitionCount == 0) {
        out << " shuffle_parts=auto";
    } else {
        out << " shuffle_parts=" << settings.HashShuffle.PartitionCount;
    }
    out << " shuffle_target_rows=" << settings.HashShuffle.TargetOutputBatchRows
        << " shuffle_max_rows=" << settings.HashShuffle.MaxOutputBatchRows
        << " partial_aggregate="
        << (settings.Aggregate.EnablePartial ? "auto" : "off")
        << " aggregate_table=" << AggregateTableKindName(settings.Aggregate.Table)
        << " cascade_global=" << GlobalCascadeModeName(settings.Aggregate.CascadeGlobal)
        << " window_range=" << WindowRangeModeName(settings.Window.RangePartition)
        << "\n";
    graph.Print(out);
    out << "=====================================\n";
}

void PrintCounterDiagnostics(
    std::ostream& out, const TTaskGraph& graph, const TSchedulerRunStats& stats)
{
    out << "\n========== SCHEDULER COUNTERS ==========\n"
        << "scheduled=" << stats.Scheduled
        << " popped=" << stats.Popped
        << " executed=" << stats.Executed
        << " ok=" << stats.Ok
        << " need_data=" << stats.NeedData
        << " blocked_output=" << stats.BlockedOutput
        << " waiting=" << stats.Waiting
        << " finished=" << stats.Finished
        << " rescheduled=" << stats.Rescheduled
        << " ready_push_retries=" << stats.ReadyPushRetries
        << " empty_ready_polls=" << stats.EmptyReadyPolls
        << "\n";
    graph.PrintConnectionStats(out);
    out << "========================================\n";
}

} // namespace

TLoweredPlan LowerPlanToGraph(
    const TOperatorPtr& root,
    std::shared_ptr<NQumir::NAst::TTypeFactory> types,
    TSettings settings,
    std::ostream* diagnostics,
    const NKernel::TAnnotationContext& annotation,
    std::shared_ptr<IRuntimeFilterBindingFactory> filterBindings)
{
    PlaceRuntimeFilterConsumers(root);
    auto graph = std::make_unique<TTaskGraph>();
    std::vector<TGeneratedKernel> kernels;
    TSchedulerGraphLowerer lowerer(
        types, *graph, root, settings, diagnostics, &kernels, &annotation,
        std::move(filterBindings));
    const size_t lanes = lowerer.OutputLanes(root);
    if (lanes == 0) {
        throw std::logic_error(
            "scheduler lowering produced no output lanes for the plan");
    }

    IConnection* finalRef = nullptr;
    if (lanes == 1) {
        auto conn = std::make_unique<TOneToOneConnection>(lowerer.QueueCapacity());
        conn->Resize(1, 1);
        conn->SetDebugName("final-output");
        finalRef = &graph->AddConnection(std::move(conn));
    } else {
        auto gather = std::make_unique<TGatherConnection>(lowerer.QueueCapacity());
        gather->Resize(lanes, 1);
        gather->SetDebugName("final-gather");
        finalRef = &graph->AddConnection(std::move(gather));
    }
    auto out = lowerer.Lower(root, *finalRef);
    lowerer.CheckMaterializationsWired();
    lowerer.WireRuntimeFilters();
    lowerer.CheckExecStagesConsistent();

    auto nodeSpecs = std::move(lowerer.NodeSpecs());
    nodeSpecs.resize(graph->Nodes().size());
    return TLoweredPlan{
        .Types = std::move(types),
        .Graph = std::move(graph),
        .OutputType = std::move(out.OutputType),
        .FinalGather = finalRef,
        .Producers = std::move(out.Producers),
        .Lanes = lanes,
        .Kernels = std::move(kernels),
        .Annotation = annotation,
        .ExecStages = std::move(lowerer.ExecStages()),
        .RuntimeFilters = std::move(lowerer.RuntimeFilters()),
        .NodeSpecs = std::move(nodeSpecs),
        .RuntimeContext = lowerer.RuntimeContext(),
        .CteSpools = std::move(lowerer.CteSpools()),
        .CteConsumerStates = std::move(lowerer.CteConsumerStates()),
        .RuntimeFilterBindings = std::move(lowerer.FilterBindingSpecs()),
    };
}

namespace {

// Adds the task that reads every output rowset of `lowered`.
TTaskNode& AttachTerminal(TLoweredPlan& lowered, TNodeSpec record, TNodeTaskContext& context) {
    auto& node = AddTask(*lowered.Graph, lowered.NodeSpecs, std::move(record), context);
    for (size_t p = 0; p < lowered.Lanes; ++p) {
        lowered.Graph->AddEdge(
            *lowered.Producers[p], node, *lowered.FinalGather, p, 0);
    }
    return node;
}

} // namespace

void AttachSink(TLoweredPlan& lowered, ISink& sink) {
    TNodeTaskContext context{.Sink = &sink};
    AttachTerminal(lowered, {
        .DebugKind = "sink",
        .Body = TSinkWriterNode{.In = PortSpec(*lowered.Graph, lowered.FinalGather, 0)},
    }, context);
}

TTaskNode& AttachRemoteSink(TLoweredPlan& lowered) {
    TNodeTaskContext context;
    return AttachTerminal(lowered, {
        .DebugKind = "remote-sink",
        .Body = TRemoteSinkNode{.In = PortSpec(*lowered.Graph, lowered.FinalGather, 0)},
    }, context);
}

std::optional<TGraphSpec> ExtractLoweredGraphSpec(
    const TLoweredPlan& lowered, std::vector<uint32_t>* missing)
{
    std::vector<TNodeSpec> nodes;
    std::vector<uint32_t> absent;
    for (size_t i = 0; i < lowered.Graph->Nodes().size(); ++i) {
        if (i < lowered.NodeSpecs.size() && lowered.NodeSpecs[i]) {
            nodes.push_back(*lowered.NodeSpecs[i]);
        } else {
            absent.push_back(static_cast<uint32_t>(i));
        }
    }
    if (!absent.empty()) {
        if (missing) {
            *missing = std::move(absent);
        }
        return std::nullopt;
    }
    auto spec = ExtractGraphSpec(*lowered.Graph, std::move(nodes));
    if (lowered.RuntimeContext) {
        spec.Regexes = lowered.RuntimeContext->Regexes.Specs();
        if (lowered.RuntimeContext->RuntimeFilterKernels) {
            spec.RuntimeFilterKernel = lowered.RuntimeContext->RuntimeFilterKernel;
        }
    }
    spec.CteSpools = lowered.CteSpools;
    spec.CteConsumerStates = lowered.CteConsumerStates;
    spec.RuntimeFilterBindings = lowered.RuntimeFilterBindings;
    return spec;
}

namespace {

// The records of a cut of CTE edges; false for other cuts. The consumers of a
// spool cut read a copy with states of their own, as their fragment may also
// write segments of the original spool for the publish fragment.
bool RecordCteCut(TLoweredPlan& lowered, const TCut& cut) {
    auto& records = lowered.NodeSpecs;
    const auto& graph = *lowered.Graph;
    const auto& toSink = *cut.Sink->Inbound.front();
    const auto& fromSource = *cut.Source->Outbound.front();
    const auto& from = records[toSink.Src->ExecutionSlot];
    if (!from) {
        return false;
    }
    auto record = [&](const TTaskNode& node, TNodeBody body) {
        records[node.ExecutionSlot] = TNodeSpec{.DebugKind = node.DebugKind, .Body = std::move(body)};
    };
    if (const auto* producer = std::get_if<TCteProducerNode>(&from->Body)) {
        const auto spool = producer->Spool;
        // Producer lanes deal their batches over every segment.
        std::vector<uint32_t> segments(lowered.CteSpools[spool].Segments);
        std::iota(segments.begin(), segments.end(), 0u);
        std::vector<TPortSpec> outputs;
        for (const auto* edge : cut.Source->Outbound) {
            outputs.push_back(PortSpec(graph, edge->Connection, edge->SrcLane));
        }
        record(*cut.Sink, TCteSinkNode{
            .In = {PortSpec(graph, toSink.Connection, toSink.DstLane)},
            .Spool = spool,
            .Segments = std::move(segments),
        });
        record(*cut.Source, TCteSourceNode{.Out = std::move(outputs), .Spool = spool});
        return true;
    }
    const auto* publish = std::get_if<TCtePublishNode>(&from->Body);
    if (!publish) {
        return false;
    }
    const auto spool = publish->Spool;
    std::vector<TPortSpec> inputs;
    for (const auto* edge : cut.Sink->Inbound) {
        inputs.push_back(PortSpec(graph, edge->Connection, edge->DstLane));
    }
    const auto spoolSpec = lowered.CteSpools[spool];
    const auto copy = static_cast<uint32_t>(lowered.CteSpools.size());
    lowered.CteSpools.push_back(spoolSpec);
    // The copy holds only the segments its consumer lanes read, of any reference.
    std::set<uint32_t> lanes;
    std::map<uint32_t, uint32_t> states;
    for (const auto* edge : cut.Source->Outbound) {
        auto& consumer = std::get<TCteConsumerNode>(records[edge->Dst->ExecutionSlot]->Body);
        lanes.insert(consumer.Lane);
        const auto [it, added] = states.try_emplace(
            consumer.State, static_cast<uint32_t>(lowered.CteConsumerStates.size()));
        if (added) {
            lowered.CteConsumerStates.push_back({.Spool = copy});
        }
        consumer.State = it->second;
    }
    record(*cut.Sink, TCteSinkNode{
        .In = std::move(inputs),
        .Spool = spool,
        .Segments = {lanes.begin(), lanes.end()},
    });
    record(*cut.Source, TCteSourceNode{
        .Out = {PortSpec(graph, fromSource.Connection, fromSource.SrcLane)},
        .Spool = copy,
        .Seal = true,
    });
    return true;
}

// The records of a cut through a relay. The sender, with an output per
// partition, moves the outputs of the relay's partitions to the sink; the
// relay, a copy of the sender, routes those partitions to their consumers.
void RecordRelayCut(TLoweredPlan& lowered, const TCut& cut) {
    auto& records = lowered.NodeSpecs;
    const auto& graph = *lowered.Graph;
    const auto& toSink = *cut.Sink->Inbound.front();
    const auto& toRelay = *cut.Relay->Inbound.front();
    const auto sinkPort = PortSpec(graph, toSink.Connection, toSink.SrcLane);
    const auto relayPort = PortSpec(graph, toRelay.Connection, toRelay.DstLane);
    records[cut.Sink->ExecutionSlot] = TNodeSpec{
        .DebugKind = cut.Sink->DebugKind,
        .Body = TRemoteSinkNode{.In = sinkPort},
    };
    records[cut.Source->ExecutionSlot] = TNodeSpec{
        .DebugKind = cut.Source->DebugKind,
        .Body = TRemoteSourceNode{.Out = relayPort},
    };

    std::set<std::pair<uint32_t, uint32_t>> relayed;
    for (const auto* edge : cut.Relay->Outbound) {
        const auto port = PortSpec(graph, edge->Connection, edge->SrcLane);
        relayed.emplace(port.Connection, port.Lane);
    }
    auto& sender = std::get<THashShuffleNode>(records[toSink.Src->ExecutionSlot].value().Body);
    auto relay = records[toSink.Src->ExecutionSlot].value();
    auto& body = std::get<THashShuffleNode>(relay.Body);
    body.In = relayPort;
    body.Out.clear();
    body.Routes.assign(sender.Out.size(), THashShuffleNode::NoRoute);
    // The relay recomputes the hash.
    body.UseInputHash = false;
    for (size_t partition = 0; partition < sender.Out.size(); ++partition) {
        auto& port = sender.Out[partition];
        if (relayed.contains({port.Connection, port.Lane})) {
            body.Routes[partition] = static_cast<uint32_t>(body.Out.size());
            body.Out.push_back(port);
            port = sinkPort;
        }
    }
    records[cut.Relay->ExecutionSlot] = std::move(relay);
}

// The outputs of a shuffle with an output per partition that share a port
// merge into one, which their partitions route to.
void MergeSharedOutputs(THashShuffleNode& shuffle) {
    std::map<std::pair<uint32_t, uint32_t>, uint32_t> outputs;
    std::vector<TPortSpec> out;
    for (const auto& port : shuffle.Out) {
        const auto [it, added] = outputs.try_emplace(
            {port.Connection, port.Lane}, static_cast<uint32_t>(out.size()));
        if (added) {
            out.push_back(port);
        }
        shuffle.Routes.push_back(it->second);
    }
    shuffle.Out = std::move(out);
}

} // namespace

TSealedTaskGraph ApplySplit(TLoweredPlan& lowered, TSplitPlan&& plan) {
    std::vector<EReboundPort> rebound;
    for (const auto& split : plan.Splits) {
        rebound.push_back(split.ReboundPort);
    }
    auto& graph = *lowered.Graph;
    auto sealed = graph.Apply(std::move(plan));
    auto& records = lowered.NodeSpecs;
    records.resize(graph.Nodes().size());
    const auto cuts = graph.Cuts();
    // The shuffles that send through a relay, by slot.
    std::set<size_t> senders;
    for (size_t i = 0; i < cuts.size(); ++i) {
        if (cuts[i].Relay) {
            RecordRelayCut(lowered, cuts[i]);
            senders.insert(cuts[i].Sink->Inbound.front()->Src->ExecutionSlot);
            continue;
        }
        if (cuts[i].Kind == ETaskEdgeKind::Dependency) {
            // A dependency cut carries the filter of the build lane behind it.
            const auto& build = *cuts[i].Sink->Inbound.front()->Src;
            const auto filter = std::get<TRuntimeFilterBuildNode>(records[build.ExecutionSlot].value().Body).Filter;
            records[cuts[i].Sink->ExecutionSlot] = TNodeSpec{
                .DebugKind = cuts[i].Sink->DebugKind,
                .Body = TRuntimeFilterSinkNode{.Filter = filter},
            };
            records[cuts[i].Source->ExecutionSlot] = TNodeSpec{
                .DebugKind = cuts[i].Source->DebugKind,
                .Body = TRuntimeFilterSourceNode{.Filter = filter},
            };
            continue;
        }
        if (!RecordCteCut(lowered, cuts[i])) {
            const auto& toSink = *cuts[i].Sink->Inbound.front();
            const auto& fromSource = *cuts[i].Source->Outbound.front();
            records[cuts[i].Sink->ExecutionSlot] = TNodeSpec{
                .DebugKind = cuts[i].Sink->DebugKind,
                .Body = TRemoteSinkNode{.In = PortSpec(graph, toSink.Connection, toSink.DstLane)},
            };
            records[cuts[i].Source->ExecutionSlot] = TNodeSpec{
                .DebugKind = cuts[i].Source->DebugKind,
                .Body = TRemoteSourceNode{.Out = PortSpec(graph, fromSource.Connection, fromSource.SrcLane)},
            };
        }
        // Cut edge j became sink edge j and source edge j. The edge of the other
        // placeholder keeps the cut edge's connection and lane.
        const bool output = rebound[i] == EReboundPort::SourceOutput;
        const auto& sinkEdges = cuts[i].Sink->Inbound;
        const auto& sourceEdges = cuts[i].Source->Outbound;
        for (size_t j = 0; j < sinkEdges.size(); ++j) {
            const auto& toSink = *sinkEdges[j];
            const auto& fromSource = *sourceEdges[j];
            const auto& task = output ? *toSink.Src : *fromSource.Dst;
            auto& record = records[task.ExecutionSlot];
            if (!record) {
                continue;
            }
            const auto from = output
                ? PortSpec(graph, fromSource.Connection, fromSource.SrcLane)
                : PortSpec(graph, toSink.Connection, toSink.DstLane);
            const auto to = output
                ? PortSpec(graph, toSink.Connection, toSink.SrcLane)
                : PortSpec(graph, fromSource.Connection, fromSource.DstLane);
            if (!RebindPort(record->Body, output ? EPortKind::Output : EPortKind::Input, from, to)) {
                throw std::logic_error(std::format(
                    "split plan: the record of task n{} has no port to rebind", task.ExecutionSlot));
            }
        }
    }
    for (const auto slot : senders) {
        MergeSharedOutputs(std::get<THashShuffleNode>(records[slot]->Body));
    }
    return sealed;
}

std::vector<TGraphSpec> ExtractFragmentSpecs(const TLoweredPlan& lowered) {
    std::vector<uint32_t> missing;
    const auto spec = ExtractLoweredGraphSpec(lowered, &missing);
    if (!spec) {
        throw std::logic_error(std::format(
            "task n{} has no graph spec record", missing.front()));
    }
    std::vector<TGraphSpec> fragments;
    for (const auto& roots : lowered.Graph->Graphs()) {
        std::vector<bool> seen(lowered.Graph->Nodes().size());
        std::vector<const TTaskNode*> stack(roots.begin(), roots.end());
        std::vector<uint32_t> nodes;
        while (!stack.empty()) {
            const auto* node = stack.back();
            stack.pop_back();
            if (seen[node->ExecutionSlot]) {
                continue;
            }
            seen[node->ExecutionSlot] = true;
            nodes.push_back(static_cast<uint32_t>(node->ExecutionSlot));
            for (const auto* edge : node->Inbound) {
                stack.push_back(edge->Src);
            }
        }
        std::ranges::sort(nodes);
        fragments.push_back(SubgraphSpec(*spec, nodes));
    }
    return fragments;
}

std::expected<void, NQumir::TError> RunPlanIntoSink(
    TLoweredPlan& lowered,
    ISink& sink,
    TSettings settings,
    TWorkerPool& workers,
    std::ostream* diagnostics,
    std::stop_token stop)
{
    AttachSink(lowered, sink);
    const auto sealed = lowered.Graph->Seal();
    if (!sealed) {
        return std::unexpected(sealed.error());
    }
    if (settings.Instrumentation.Operators) {
        EnableOperatorInstrumentation(lowered);
    }
    FinalizeKernels(
        lowered.Kernels, lowered.Types, lowered.Annotation, settings.Kernel.Backend, diagnostics,
        settings.Jit.CacheDir, settings.Jit.Perf);
    lowered.Graph->SetConnectionStatsEnabled(settings.Queue.EnableDebugCounters);
    if (diagnostics) {
        PrintGraphDiagnostics(*diagnostics, *lowered.Graph, settings);
    }

    if (settings.Queue.EnableDebugCounters && diagnostics) {
        for (const auto& diagnostic : lowered.RuntimeFilters) {
            if (auto local = std::dynamic_pointer_cast<TRuntimeFilter>(
                    diagnostic.Probe)) {
                local->StartExecutionClock();
            }
        }
    }

    TSchedulerExecutor executor(*sealed, settings, workers);
    if (auto run = executor.Run(stop); !run) {
        return run;
    }
    if (settings.Instrumentation.Operators && settings.Instrumentation.Output) {
        PrintOperatorInstrumentation(*settings.Instrumentation.Output, *lowered.Graph);
    }
    if (settings.Queue.EnableDebugCounters && diagnostics) {
        PrintCounterDiagnostics(*diagnostics, *lowered.Graph, executor.Stats());
        for (const auto& diagnostic : lowered.RuntimeFilters) {
            auto local = std::dynamic_pointer_cast<TRuntimeFilter>(diagnostic.Probe);
            if (!local) {
                continue;
            }
            const auto stats = local->StatsSnapshot();
            *diagnostics << "runtime-filter " << diagnostic.Id
                << " at=" << (diagnostic.AtSource ? "source" : "operator")
                << " build_rows=" << stats.BuildRows
                << " probe_rows=" << stats.ProbeRows
                << " rejected=" << stats.RejectedRows
                << " skipped_probe=" << stats.SkippedProbeRows
                << " paused_probe=" << stats.PausedProbeRows
                << " skipped_row_groups=" << stats.SkippedRowGroups
                << " exact_keys=" << stats.ExactKeys
                << " bloom_bytes=" << stats.BloomBytes
                << " bloom_set_bits=" << stats.BloomSetBits
                << " ready_ms=" << stats.ReadyLatencyMs
                << " ready=" << stats.Ready
                << " bloom_disabled=" << stats.BloomDisabled
                << '\n';
        }
    }
    return {};
}

TDroppedRows DroppedRows(const TLoweredPlan& lowered)
{
    TDroppedRows dropped;
    for (size_t i = 0; i < lowered.NodeSpecs.size(); ++i) {
        const auto& record = lowered.NodeSpecs[i];
        if (!record) {
            continue;
        }
        auto& node = *lowered.Graph->Nodes()[i];
        const auto* scan = std::get_if<TParquetScanNode>(&record->Body);
        if (scan && scan->EventTimeColumn) {
            dropped += ScanTask(*scan, node).DroppedRows();
        }
        if (const auto* kernel = dynamic_cast<const TKernelTask*>(node.Task)) {
            dropped.LateWindow += kernel->LateWindowRows();
        }
    }
    return dropped;
}

} // namespace NScheduler
} // namespace NQdb
