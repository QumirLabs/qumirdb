#pragma once

#include <qdb/exec/plan_data.h>
#include <qdb/exec/stage.h>
#include <qdb/plan/ops/operator.h>

#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace NQdb {

enum class EExecPlanNodeKind {
    Source,
    OneRow,
    Filter,
    RuntimeFilter,
    Project,
    Aggregate,
    Join,
    CrossJoin,
    CrossResidualFilter,
    CteProducer,
    CteConsumer,
    Window,
    Sort,
    TopSort,
    Limit,
    LateMaterialize,
    UnionAll,
    // Decodes the dictionary codes of a scan into dense strings.
    DictDecode,
    Hop,
};

enum class EAggregatePhase {
    Single,
    Partial,
    Final,
};

inline std::string_view ExecPlanNodeKindName(EExecPlanNodeKind kind) {
    switch (kind) {
        case EExecPlanNodeKind::Source: return "source";
        case EExecPlanNodeKind::OneRow: return "one-row";
        case EExecPlanNodeKind::Filter: return "filter";
        case EExecPlanNodeKind::RuntimeFilter: return "runtime-filter";
        case EExecPlanNodeKind::Project: return "project";
        case EExecPlanNodeKind::Aggregate: return "aggregate";
        case EExecPlanNodeKind::Join: return "join";
        case EExecPlanNodeKind::CrossJoin: return "cross-join";
        case EExecPlanNodeKind::CrossResidualFilter:
            return "cross-residual-filter";
        case EExecPlanNodeKind::CteProducer: return "cte-producer";
        case EExecPlanNodeKind::CteConsumer: return "cte-consumer";
        case EExecPlanNodeKind::Window: return "window";
        case EExecPlanNodeKind::Sort: return "sort";
        case EExecPlanNodeKind::TopSort: return "top-sort";
        case EExecPlanNodeKind::Limit: return "limit";
        case EExecPlanNodeKind::LateMaterialize: return "late-materialize";
        case EExecPlanNodeKind::UnionAll: return "union-all";
        case EExecPlanNodeKind::DictDecode: return "dict-decode";
        case EExecPlanNodeKind::Hop: return "hop";
    }
    return "unknown";
}

// Neutral metadata emitted by scheduler lowering. OperatorOwner is populated
// only for synthetic operators that do not belong to the logical-plan tree.
struct TLoweredExecStage {
    TExecStageId Id = InvalidExecStageId;
    EExecPlanNodeKind Kind = EExecPlanNodeKind::Source;
    const IOperator* Operator = nullptr;
    TOperatorPtr OperatorOwner;
    EAggregatePhase AggregatePhase = EAggregatePhase::Single;
    std::optional<TRuntimeFilterUseSpec> RuntimeFilterUse;
    // The string columns a source reads as dictionary codes (DictString).
    std::vector<std::string> DictionaryColumns;
    // A stage that runs in the tasks of another, a pipeline
    // (kernel/state/pipeline.oz): that stage.
    TExecStageId FusedInto = InvalidExecStageId;
    // The stage whose rows this one reads inside the tasks of a pipeline.
    TExecStageId FusedInput = InvalidExecStageId;
    // The last stage of a pipeline: the plan of its tasks.
    std::optional<TPipelinePlan> Pipeline;
};

using TExecPlanNodeId = size_t;
inline constexpr TExecPlanNodeId InvalidExecPlanNodeId =
    std::numeric_limits<TExecPlanNodeId>::max();

struct TExecPlanNode {
    TExecPlanNodeId Id = InvalidExecPlanNodeId;
    TExecStageId StageId = InvalidExecStageId;
    EExecPlanNodeKind Kind = EExecPlanNodeKind::Source;
    const IOperator* Operator = nullptr;
    TOperatorPtr OperatorOwner;
    EAggregatePhase AggregatePhase = EAggregatePhase::Single;
    std::optional<TRuntimeFilterUseSpec> RuntimeFilterUse;
    std::vector<TExecPlanNodeId> Inputs;
    NQumir::NAst::TTypePtr OutputType = nullptr;
    std::vector<size_t> KernelIndexes;
    std::optional<size_t> MaterializationId;
    std::optional<std::vector<int32_t>> KeptInputColumns;
    // Runs in the tasks of the pipeline of a later node: exporters skip it.
    bool Fused = false;
    // The last stage of a pipeline: the plan of the pipeline's tasks, whose
    // steps are the Fused nodes before it.
    std::optional<TPipelinePlan> Pipeline;
};

struct TExecPlanLimit {
    TExecStageId StageId = InvalidExecStageId;
    int64_t Limit = 0;
    int64_t Offset = 0;
};

// Exporter-neutral semantic projection of the graph that the scheduler will
// execute. Physical lanes and scheduler-only routing nodes are contracted.
struct TExecPlan {
    std::vector<TExecPlanNode> Nodes;
    TExecPlanNodeId Root = InvalidExecPlanNodeId;
    std::optional<TExecPlanLimit> RootLimit;
};

} // namespace NQdb
