#include <qdb/plan/passes/runtime_filters.h>

#include <qdb/exec/join_exec.h>
#include <qdb/plan/ops/aggregate.h>
#include <qdb/plan/ops/cte_ref.h>
#include <qdb/plan/ops/filter.h>
#include <qdb/plan/ops/join.h>
#include <qdb/plan/ops/project.h>
#include <qdb/plan/ops/source.h>
#include <qdb/plan/ops/stats.h>
#include <qdb/plan/ops/union.h>
#include <qdb/utils/union_find.h>

#include <algorithm>
#include <cstdint>
#include <iterator>
#include <optional>
#include <stdexcept>
#include <unordered_set>
#include <utility>

namespace NQdb {

namespace {

// Work units are relative to one join hash-table probe. These are deliberately
// conservative: the logical pass cannot yet know whether lowering will need an
// extra one-lane hash shuffle or whether the NDV estimate is accurate.
constexpr double SavedRowWork = 2.0; // shuffle transfer + join probe
constexpr double FilterBuildWork = 1.0; // collect hashes + possible Bloom merge
constexpr double FilterProbeWork = 0.75; // lookup + possible one-lane shuffle
constexpr double UpstreamOperatorWork = 0.5; // filter/project work per input row
constexpr double AggregateRowWork = 1.0; // group lookup/update per input row
constexpr double ForcedBuildWork = 2.0; // blocking a join that would run Auto
constexpr double InexactNdvSafetyFactor = 2.0;
// The NDV cost path bounds unfiltered builds. Filtered builds have a separate
// fallback below, since their row estimates can be pessimistic.
constexpr double NdvCostPathMaxBuildRows = 2'000'000.0;
constexpr double FilteredBuildMaxProbeRatio = 0.6;
constexpr double FilteredBuildMinProbeRows = 1'000'000.0;

struct TKeyEstimate {
    double Ndv;
    bool Exact;
};

struct TConsumerTarget {
    TOperatorPtr Operator;
    std::vector<std::string> ProbeKeys;
    struct TUpstreamStage {
        TOperatorPtr Operator;
        TOperatorPtr Input;
        std::vector<std::string> ProbeKeys;
        double WorkPerRow = UpstreamOperatorWork;
    };
    std::vector<TUpstreamStage> UpstreamStages;
};

using TConsumerPlacement = std::vector<TConsumerTarget>;

struct TScoredPlacement {
    double Benefit = 0.0;
    TConsumerPlacement Targets;
};

struct TFilterDecision {
    EJoinFilterSide BuildSide;
    TConsumerPlacement Targets;
    double Benefit = 0.0;
    // Estimated from key NDVs; unknown for the filtered-build fallback.
    std::optional<double> PassFraction;
};

std::vector<TConsumerPlacement> PlacementCandidates(
    TOperatorPtr target, std::vector<std::string> probeKeys,
    std::optional<TKeyEstimate> buildKey = std::nullopt,
    bool inReference = false);
void AttachPlacement(const TConsumerPlacement& placement, uint32_t id);
void RemoveFilterUse(const TOperatorPtr& root, uint32_t id);
void ReuseRuntimeFilters(const TOperatorPtr& root);
void ReuseInnerKeyDomains(const TOperatorPtr& root, const TOperatorPtr& node);

// Attach places an enclosing join's filters before it decides this join, so a
// runtime filter below the build counts too: row estimates ignore it.
bool HasFilteredBuildInput(const TOperatorPtr& op) {
    if (TMaybeOp<TFilterOperator>(op) || !op->RuntimeFilterUses.empty()) {
        return true;
    }
    if (auto source = TMaybeOp<TSourceOperator>(op)) {
        return static_cast<bool>(source.Cast()->RowGroupPredicate());
    }
    if (op->Inputs().size() > 1) {
        auto join = TMaybeOp<TJoinOperator>(op);
        if (!join || (join.Cast()->JoinType() != EJoinType::Inner
                && join.Cast()->JoinType() != EJoinType::LeftSemi)) {
            return false;
        }
    }
    for (const auto& child : op->Inputs()) {
        if (HasFilteredBuildInput(child)) {
            return true;
        }
    }
    return false;
}

bool FilteredBuildCandidate(const TOperatorPtr& build,
    double buildRows, double probeRows)
{
    // A filter, HAVING or runtime filter below the build can make row-count
    // estimates very pessimistic. Admit a smaller, explicitly filtered build
    // and let the runtime probe pause if the published filter has weak
    // selectivity.
    return probeRows >= FilteredBuildMinProbeRows
        && buildRows <= probeRows * FilteredBuildMaxProbeRatio
        && HasFilteredBuildInput(build);
}

std::optional<TKeyEstimate> KeyNdv(
    const TStatsPtr& stats, const std::vector<std::string>& keys)
{
    if (!stats || keys.empty()) {
        return std::nullopt;
    }
    const double rows = static_cast<double>(stats->RowCount);
    double ndv = 1.0;
    // Exact per-column NDVs do not describe correlations in a composite key.
    bool exact = keys.size() == 1;
    for (const auto& key : keys) {
        auto it = stats->ColumnStats.find(key);
        if (it == stats->ColumnStats.end() || !it->second->Ndv) {
            // Guessing here could introduce an unprofitable build barrier.
            return std::nullopt;
        }
        ndv *= std::max(1.0, static_cast<double>(*it->second->Ndv));
        exact &= it->second->NdvIsExact;
        // A row-count cap on inherited column stats is only an upper bound.
        exact &= ndv <= rows;
        ndv = std::min(ndv, rows);
    }
    return TKeyEstimate{ndv, exact};
}

std::vector<std::string> JoinSideKeys(
    const TJoinOperator& join, EJoinFilterSide side)
{
    std::vector<std::string> names;
    names.reserve(join.Keys().size());
    for (const auto& key : join.Keys()) {
        names.push_back(side == EJoinFilterSide::Left ? key.Left : key.Right);
    }
    return names;
}

double PassFraction(TKeyEstimate buildKey, TKeyEstimate probeKey) {
    const double uncertainty = buildKey.Exact && probeKey.Exact
        ? 1.0 : InexactNdvSafetyFactor;
    return std::min(1.0,
        uncertainty * buildKey.Ndv / std::max(1.0, probeKey.Ndv));
}

std::optional<double> EstimatedPassFraction(double buildRows, double probeRows,
    TKeyEstimate buildKey, TKeyEstimate probeKey)
{
    if (buildRows > NdvCostPathMaxBuildRows || buildRows > probeRows) {
        return std::nullopt;
    }

    // With unknown overlap, the NDV ratio estimates the share of probe rows
    // that may match. Widen it when either NDV is approximate so optimism does
    // not force a join into a build-first mode for a weak filter.
    return PassFraction(buildKey, probeKey);
}

std::vector<std::string> ProbeKeys(
    const TJoinOperator& join, EJoinFilterSide buildSide)
{
    return JoinSideKeys(join, buildSide == EJoinFilterSide::Left
        ? EJoinFilterSide::Right : EJoinFilterSide::Left);
}

TOperatorPtr ProbeInput(
    const TJoinOperator& join, EJoinFilterSide buildSide)
{
    return buildSide == EJoinFilterSide::Left
        ? join.Right() : join.Left();
}

TOperatorPtr BuildInput(
    const TJoinOperator& join, EJoinFilterSide buildSide)
{
    return buildSide == EJoinFilterSide::Left
        ? join.Left() : join.Right();
}

std::optional<double> PlacementRows(const TConsumerPlacement& placement) {
    double rows = 0.0;
    for (const auto& target : placement) {
        if (!target.Operator->Stats_) {
            return std::nullopt;
        }
        rows += static_cast<double>(target.Operator->Stats_->RowCount);
    }
    return rows;
}

std::optional<double> PlacementVariableBenefit(
    const TConsumerPlacement& placement,
    std::optional<TKeyEstimate> buildKey)
{
    double benefit = 0.0;
    std::unordered_set<const IOperator*> creditedStages;
    for (const auto& target : placement) {
        if (!target.Operator->Stats_) {
            return std::nullopt;
        }
        benefit -= static_cast<double>(target.Operator->Stats_->RowCount)
            * FilterProbeWork;
        if (!buildKey) {
            continue;
        }
        // A consumer below a filter or project avoids that operator's work
        // for rows rejected at its input. Use the key NDV at each input: the
        // join input can have a different key distribution after filtering.
        for (const auto& stage : target.UpstreamStages) {
            if (!creditedStages.insert(stage.Operator.Get()).second
                || !stage.Input->Stats_) {
                continue;
            }
            auto key = KeyNdv(stage.Input->Stats_, stage.ProbeKeys);
            if (!key) {
                continue;
            }
            const double rows = static_cast<double>(stage.Input->Stats_->RowCount);
            benefit += rows * (1.0 - PassFraction(*buildKey, *key))
                * stage.WorkPerRow;
        }
    }
    return benefit;
}

std::optional<TScoredPlacement> BestScoredPlacement(
    const TOperatorPtr& probe, const std::vector<std::string>& probeKeys,
    std::optional<TKeyEstimate> buildKey, double baseBenefit)
{
    std::optional<TScoredPlacement> best;
    for (auto& placement : PlacementCandidates(probe, probeKeys, buildKey)) {
        const auto variableBenefit = PlacementVariableBenefit(placement, buildKey);
        if (!variableBenefit) {
            continue;
        }
        const double benefit = baseBenefit + *variableBenefit;
        // Prefer the earlier consumer when its estimated cost is equal.
        if (benefit > 0.0 && (!best || benefit >= best->Benefit)) {
            best = TScoredPlacement{
                .Benefit = benefit, .Targets = std::move(placement)};
        }
    }
    return best;
}

std::optional<TScoredPlacement> BestPlacement(
    const TJoinOperator& join, EJoinFilterSide buildSide,
    double passFraction, std::optional<TKeyEstimate> buildKey,
    bool includeBuildPenalty = true)
{
    const auto probe = ProbeInput(join, buildSide);
    const auto build = BuildInput(join, buildSide);
    const double buildRows = static_cast<double>(build->Stats_->RowCount);
    const double joinProbeRows = static_cast<double>(probe->Stats_->RowCount);
    const double saved = joinProbeRows * (1.0 - passFraction) * SavedRowWork;
    const double buildCost = buildRows * FilterBuildWork
        + (!includeBuildPenalty || joinProbeRows >= buildRows * JoinAsymmetryRatio
            ? 0.0 : buildRows * ForcedBuildWork);
    return BestScoredPlacement(probe, ProbeKeys(join, buildSide), buildKey,
        saved - buildCost);
}

// Scores testing `probeKeys` of `probe` against a domain already published
// from `buildKeys` of `build`.
std::optional<TScoredPlacement> BestReusePlacement(
    const TOperatorPtr& build, const std::vector<std::string>& buildKeys,
    const TOperatorPtr& probe, const std::vector<std::string>& probeKeys)
{
    if (!build->Stats_ || !probe->Stats_
        || !build->Stats_->RowCount || !probe->Stats_->RowCount) {
        return std::nullopt;
    }
    const auto buildKey = KeyNdv(build->Stats_, buildKeys);
    const auto probeKey = KeyNdv(probe->Stats_, probeKeys);
    if (!buildKey || !probeKey) {
        return std::nullopt;
    }
    const double buildRows = static_cast<double>(build->Stats_->RowCount);
    const double probeRows = static_cast<double>(probe->Stats_->RowCount);
    const auto passFraction = EstimatedPassFraction(
        buildRows, probeRows, *buildKey, *probeKey);
    if (!passFraction) {
        return std::nullopt;
    }
    const double saved = probeRows * (1.0 - *passFraction) * SavedRowWork;
    // The Bloom is already built for another join. A new consumer can still
    // delay this branch while it waits for the producer to publish.
    const double waitCost = probeRows >= buildRows * JoinAsymmetryRatio
        ? 0.0 : buildRows * ForcedBuildWork;
    return BestScoredPlacement(probe, probeKeys, buildKey, saved - waitCost);
}

bool CanPublishRuntimeFilter(const TJoinOperator& join, EJoinFilterSide side) {
    switch (join.JoinType()) {
        case EJoinType::Inner:
            return true;
        case EJoinType::Left:
            // Only the right input can drop rows of a left outer join.
            return side == EJoinFilterSide::Left;
        case EJoinType::LeftSemi:
            // A residual needs the left row marks rather than a table of right keys.
            return side == EJoinFilterSide::Left || !join.Filter();
        case EJoinType::LeftAnti:
            // This path already builds the left input to evaluate the residual.
            // A right row with no left key cannot mark any left row.
            return side == EJoinFilterSide::Left && join.Filter();
        default:
            return false;
    }
}

std::optional<TFilterDecision> ChooseRuntimeFilter(
    const TJoinOperator& join, bool force)
{
    const bool allowLeft = CanPublishRuntimeFilter(join, EJoinFilterSide::Left);
    const bool allowRight = CanPublishRuntimeFilter(join, EJoinFilterSide::Right);
    if (join.Keys().empty() || (!allowLeft && !allowRight)) {
        return std::nullopt;
    }

    const auto& leftStats = join.Left()->Stats_;
    const auto& rightStats = join.Right()->Stats_;
    if (!leftStats || !rightStats
        || leftStats->RowCount == 0 || rightStats->RowCount == 0) {
        return std::nullopt;
    }
    // Measurement mode retains the structural rules but bypasses estimates.
    if (force) {
        const auto side = allowLeft && (!allowRight || leftStats->RowCount < rightStats->RowCount)
            ? EJoinFilterSide::Left : EJoinFilterSide::Right;
        auto placements = PlacementCandidates(
            ProbeInput(join, side), ProbeKeys(join, side));
        return TFilterDecision{
            .BuildSide = side, .Targets = std::move(placements.back())};
    }

    const auto leftNdv = KeyNdv(leftStats,
        JoinSideKeys(join, EJoinFilterSide::Left));
    const auto rightNdv = KeyNdv(rightStats,
        JoinSideKeys(join, EJoinFilterSide::Right));

    std::optional<TFilterDecision> decision;
    auto consider = [&](EJoinFilterSide side,
        std::optional<double> passFraction,
        std::optional<TKeyEstimate> buildKey,
        bool includeBuildPenalty = true) {
        if (!passFraction) {
            return;
        }
        auto placement = BestPlacement(join, side, *passFraction, buildKey,
            includeBuildPenalty);
        if (placement && (!decision || placement->Benefit > decision->Benefit)) {
            decision = TFilterDecision{
                .BuildSide = side,
                .Targets = std::move(placement->Targets),
                .Benefit = placement->Benefit,
                .PassFraction = buildKey ? passFraction : std::nullopt};
        }
    };
    if (allowRight && leftNdv && rightNdv) {
        consider(EJoinFilterSide::Right, EstimatedPassFraction(
            static_cast<double>(rightStats->RowCount),
            static_cast<double>(leftStats->RowCount),
            *rightNdv, *leftNdv), rightNdv);
    }
    if (allowLeft && leftNdv && rightNdv) {
        consider(EJoinFilterSide::Left, EstimatedPassFraction(
            static_cast<double>(leftStats->RowCount),
            static_cast<double>(rightStats->RowCount),
            *leftNdv, *rightNdv), leftNdv);
    }
    if (!decision) {
        const double leftRows = static_cast<double>(leftStats->RowCount);
        const double rightRows = static_cast<double>(rightStats->RowCount);
        if (allowRight && FilteredBuildCandidate(
                join.Right(), rightRows, leftRows)) {
            // Filtered-build row estimates can be pessimistic, so the
            // fallback keeps its existing barrier assumption. Placement
            // still rejects a probe site whose cost exceeds even the most
            // optimistic join-side savings.
            consider(EJoinFilterSide::Right, /*passFraction=*/0.0,
                std::nullopt, /*includeBuildPenalty=*/false);
        }
        if (allowLeft && FilteredBuildCandidate(join.Left(), leftRows, rightRows)) {
            consider(EJoinFilterSide::Left, /*passFraction=*/0.0,
                std::nullopt, /*includeBuildPenalty=*/false);
        }
    }
    return decision;
}

void Attach(const TOperatorPtr& node, uint32_t& nextId, bool force) {
    if (!node) {
        return;
    }
    if (auto join = TMaybeOp<TJoinOperator>(node)) {
        auto decision = ChooseRuntimeFilter(*join.Cast(), force);
        if (decision) {
            const uint32_t id = nextId++;
            join.Cast()->MutableRuntimeFilter() = TRuntimeFilterSpec{
                .Id = id, .BuildSide = decision->BuildSide};
            AttachPlacement(decision->Targets, id);
        } else {
            join.Cast()->MutableRuntimeFilter() = std::nullopt;
        }
    }
    for (const auto& input : node->Inputs()) {
        Attach(input, nextId, force);
    }
}

void ClearFilterUses(const TOperatorPtr& node) {
    node->RuntimeFilterUses.clear();
    for (const auto& input : node->Inputs()) {
        ClearFilterUses(input);
    }
}

} // namespace

void AttachRuntimeFilters(
    const TOperatorPtr& root, uint32_t& nextId, bool force)
{
    ClearFilterUses(root);
    Attach(root, nextId, force);
    if (!force) {
        ReuseRuntimeFilters(root);
        ReuseInnerKeyDomains(root, root);
    }
}

namespace {

bool HasFilterUse(const TOperatorPtr& root, uint32_t id) {
    if (std::any_of(root->RuntimeFilterUses.begin(), root->RuntimeFilterUses.end(),
            [id](const auto& use) { return use.Id == id; })) {
        return true;
    }
    for (const auto& child : root->Inputs()) {
        if (HasFilterUse(child, id)) {
            return true;
        }
    }
    return false;
}

bool SameKeyType(const NQumir::NAst::TStructType& outer,
    const std::string& outerKey, const NQumir::NAst::TStructType& inner,
    const std::string& innerKey)
{
    const auto outerType = FieldType(&outer, outerKey);
    const auto innerType = FieldType(&inner, innerKey);
    return outerType && innerType && outerType == innerType;
}

bool PreservesKeys(const TOperatorPtr& outer, const TOperatorPtr& input,
    const std::vector<std::string>& keys)
{
    return outer->Type && input->Type
        && std::all_of(keys.begin(), keys.end(), [&](const auto& key) {
            return SameKeyType(*outer->OutputColumns(), key,
                *input->OutputColumns(), key);
        });
}

std::optional<std::vector<std::string>> ProjectInputKeys(
    const TProjectOperator& project, const std::vector<std::string>& outputKeys)
{
    if (!project.Type || !project.Input()->Type) {
        return std::nullopt;
    }
    const auto output = project.OutputColumns();
    const auto input = project.Input()->OutputColumns();
    std::vector<std::string> inputKeys;
    inputKeys.reserve(outputKeys.size());
    for (const auto& key : outputKeys) {
        size_t field = 0;
        bool found = false;
        for (const auto& projection : project.Projections()) {
            const size_t arity = FlattenedProjectionArity(projection);
            if (arity == 1 && field < output->Fields.size()
                && output->Fields[field].first == key) {
                auto ident = NQumir::NAst::TMaybeNode<
                    NQumir::NAst::TIdentExpr>(projection.Expression);
                if (!ident || !SameKeyType(*output, key, *input,
                        ident.Cast()->Name)) {
                    return std::nullopt;
                }
                inputKeys.push_back(ident.Cast()->Name);
                found = true;
                break;
            }
            field += arity;
        }
        if (!found) {
            return std::nullopt;
        }
    }
    return inputKeys;
}

std::optional<std::vector<std::vector<std::string>>> UnionBranchKeys(
    const TUnionAllOperator& un, const std::vector<std::string>& probeKeys)
{
    if (!un.Type || un.Inputs().empty()) {
        return std::nullopt;
    }
    const auto output = un.OutputColumns();
    if (!output) {
        return std::nullopt;
    }
    std::vector<size_t> keyPositions;
    keyPositions.reserve(probeKeys.size());
    for (const auto& key : probeKeys) {
        const auto field = std::find_if(output->Fields.begin(),
            output->Fields.end(), [&](const auto& item) {
                return item.first == key;
            });
        if (field == output->Fields.end()) {
            return std::nullopt;
        }
        keyPositions.push_back(static_cast<size_t>(
            std::distance(output->Fields.begin(), field)));
    }

    std::vector<std::vector<std::string>> branches;
    branches.reserve(un.Inputs().size());
    for (const auto& branch : un.Inputs()) {
        if (!branch->Type) {
            return std::nullopt;
        }
        const auto schema = branch->OutputColumns();
        if (!schema || schema->Fields.size() != output->Fields.size()) {
            return std::nullopt;
        }
        std::vector<std::string> translated;
        translated.reserve(keyPositions.size());
        for (size_t position : keyPositions) {
            const auto& outputField = output->Fields[position];
            const auto& branchField = schema->Fields[position];
            if (!outputField.second || outputField.second != branchField.second) {
                return std::nullopt;
            }
            translated.push_back(branchField.first);
        }
        branches.push_back(std::move(translated));
    }
    return branches;
}

// The input holding every key, where a WHERE predicate on the keys goes: either
// input of an inner join, the preserved input of an outer, semi or anti join
// (Galindo-Legaria and Rosenthal, ACM TODS 1997), never a null-extended one.
TOperatorPtr JoinKeyInput(const TJoinOperator& join,
    const std::vector<std::string>& keys)
{
    const bool leftPreserved = PreservesLeftInput(join.JoinType());
    const bool rightPreserved = PreservesRightInput(join.JoinType());
    if ((!leftPreserved && !rightPreserved) || !join.Type
        || !join.Left()->Type || !join.Right()->Type) {
        return nullptr;
    }
    const auto output = join.OutputColumns();
    const auto left = join.Left()->OutputColumns();
    const auto right = join.Right()->OutputColumns();
    if (!output || !left || !right) {
        return nullptr;
    }

    TOperatorPtr input;
    for (const auto& key : keys) {
        const bool fromLeft = leftPreserved && SameKeyType(*output, key, *left, key);
        const bool fromRight = rightPreserved && SameKeyType(*output, key, *right, key);
        if (fromLeft == fromRight) {
            return nullptr;
        }
        auto side = fromLeft ? join.Left() : join.Right();
        if (input && input != side) {
            return nullptr;
        }
        input = std::move(side);
    }
    return input;
}

void AppendUpstreamCandidates(std::vector<TConsumerPlacement>& candidates,
    const TOperatorPtr& target, const TOperatorPtr& input,
    const std::vector<std::string>& inputKeys,
    std::optional<TKeyEstimate> buildKey, bool inReference,
    double workPerRow = UpstreamOperatorWork)
{
    auto deeper = PlacementCandidates(input, inputKeys, buildKey, inReference);
    for (auto& placement : deeper) {
        for (auto& consumer : placement) {
            consumer.UpstreamStages.push_back({
                .Operator = target, .Input = input,
                .ProbeKeys = inputKeys, .WorkPerRow = workPerRow});
        }
    }
    candidates.insert(candidates.end(),
        std::make_move_iterator(deeper.begin()),
        std::make_move_iterator(deeper.end()));
}

std::vector<TConsumerPlacement> PlacementCandidates(
    TOperatorPtr target, std::vector<std::string> probeKeys,
    std::optional<TKeyEstimate> buildKey, bool inReference)
{
    std::vector<TConsumerPlacement> candidates{
        TConsumerPlacement{{.Operator = target, .ProbeKeys = probeKeys}}};
    if (auto predicate = TMaybeOp<TFilterOperator>(target)) {
        auto input = predicate.Cast()->Input();
        if (PreservesKeys(target, input, probeKeys)) {
            AppendUpstreamCandidates(candidates, target, input, probeKeys,
                buildKey, inReference);
        }
    } else if (auto project = TMaybeOp<TProjectOperator>(target)) {
        auto inputKeys = ProjectInputKeys(*project.Cast(), probeKeys);
        if (inputKeys) {
            AppendUpstreamCandidates(candidates, target,
                project.Cast()->Input(), *inputKeys, buildKey, inReference);
        }
    } else if (auto aggregate = TMaybeOp<TAggregateOperator>(target)) {
        const auto& groupKeys = aggregate.Cast()->GroupKeys();
        auto input = aggregate.Cast()->Input();
        // Removing an entire group is safe only when the membership test uses
        // group keys. Grouping sets can emit a key as NULL even for input rows
        // with a non-NULL value, so keep their consumer above the aggregate.
        if (aggregate.Cast()->GroupingSets().empty()
            && PreservesKeys(target, input, probeKeys)
            && std::all_of(probeKeys.begin(), probeKeys.end(),
                [&](const auto& key) {
                    return std::find(groupKeys.begin(), groupKeys.end(), key)
                        != groupKeys.end();
                })) {
            AppendUpstreamCandidates(candidates, target, input, probeKeys,
                buildKey, inReference, AggregateRowWork);
        }
    } else if (auto un = TMaybeOp<TUnionAllOperator>(target)) {
        auto branches = UnionBranchKeys(*un.Cast(), probeKeys);
        if (branches) {
            TConsumerPlacement bestBranches;
            TConsumerPlacement fanout;
            for (size_t i = 0; i < branches->size(); ++i) {
                auto branch = PlacementCandidates(
                    un.Cast()->Inputs()[i],
                    std::move((*branches)[i]), buildKey, inReference);
                size_t bestIndex = 0;
                std::optional<double> bestScore;
                for (size_t candidate = 0; candidate < branch.size(); ++candidate) {
                    const auto score = buildKey
                        ? PlacementVariableBenefit(branch[candidate], buildKey)
                        : PlacementRows(branch[candidate]).transform(
                            [](double rows) { return -rows; });
                    if (score && (!bestScore || *score >= *bestScore)) {
                        bestScore = score;
                        bestIndex = candidate;
                    }
                }
                const auto& branchBest = branch[bestIndex];
                bestBranches.insert(bestBranches.end(),
                    branchBest.begin(), branchBest.end());
                auto& deepest = branch.back();
                fanout.insert(fanout.end(),
                    std::make_move_iterator(deepest.begin()),
                    std::make_move_iterator(deepest.end()));
            }
            candidates.push_back(std::move(bestBranches));
            candidates.push_back(std::move(fanout));
        }
    } else if (auto join = TMaybeOp<TJoinOperator>(target)) {
        auto input = JoinKeyInput(*join.Cast(), probeKeys);
        if (input) {
            auto deeper = PlacementCandidates(
                std::move(input), std::move(probeKeys), buildKey, inReference);
            candidates.insert(candidates.end(),
                std::make_move_iterator(deeper.begin()),
                std::make_move_iterator(deeper.end()));
        }
    } else if (auto ref = TMaybeOp<TCteRef>(target); ref && !inReference) {
        // References exist only before ApplyCteReuse. An inlined copy replaces
        // the reference, which does no work of its own. A reference inside the
        // definition stays a target: entering it too would walk a chain of
        // definitions once per path through it.
        const auto& plan = ref.Cast()->Def()->Plan;
        if (plan && PreservesKeys(target, plan, probeKeys)) {
            AppendUpstreamCandidates(candidates, target, plan, probeKeys,
                buildKey, /*inReference=*/true, /*workPerRow=*/0.0);
        }
    }
    return candidates;
}

void AttachPlacement(const TConsumerPlacement& placement, uint32_t id) {
    for (const auto& target : placement) {
        if (!std::any_of(target.Operator->RuntimeFilterUses.begin(),
                target.Operator->RuntimeFilterUses.end(),
                [id](const auto& existing) { return existing.Id == id; })) {
            target.Operator->RuntimeFilterUses.push_back(
                TRuntimeFilterUseSpec{
                    .Id = id, .ProbeKeys = target.ProbeKeys});
        }
    }
}

void RemoveFilterUse(const TOperatorPtr& root, uint32_t id) {
    std::erase_if(root->RuntimeFilterUses,
        [id](const auto& use) { return use.Id == id; });
    for (const auto& input : root->Inputs()) {
        RemoveFilterUse(input, id);
    }
}

struct TReusablePlacement {
    uint32_t Id;
    TScoredPlacement Placement;
};

void FindReusableFilter(const TOperatorPtr& node,
    const std::vector<std::string>& inheritedKeys,
    const TJoinOperator& consumerJoin,
    std::optional<TReusablePlacement>& best)
{
    if (auto filter = TMaybeOp<TFilterOperator>(node)) {
        auto input = filter.Cast()->Input();
        if (PreservesKeys(node, input, inheritedKeys)) {
            FindReusableFilter(input, inheritedKeys, consumerJoin, best);
        }
        return;
    }
    if (auto project = TMaybeOp<TProjectOperator>(node)) {
        if (auto inputKeys = ProjectInputKeys(*project.Cast(), inheritedKeys)) {
            FindReusableFilter(
                project.Cast()->Input(), *inputKeys, consumerJoin, best);
        }
        return;
    }
    auto ancestor = TMaybeOp<TJoinOperator>(node);
    if (!ancestor || ancestor.Cast()->JoinType() != EJoinType::Left
        || !node->Type || !ancestor.Cast()->Left()->Type
        || !ancestor.Cast()->Right()->Type
        || !consumerJoin.Right()->Type) {
        return;
    }
    const auto& left = ancestor.Cast()->Left();
    // The nullable right input cannot supply membership information for a
    // later left join. Continue only along keys preserved from the left.
    if (!std::all_of(inheritedKeys.begin(), inheritedKeys.end(),
            [&](const auto& key) {
                return SameKeyType(*node->OutputColumns(), key,
                        *left->OutputColumns(), key)
                    && !FieldType(
                        ancestor.Cast()->Right()->OutputColumns(), key);
            })) {
        return;
    }

    const auto& producer = ancestor.Cast()->RuntimeFilter();
    if (producer && producer->BuildSide == EJoinFilterSide::Left
        && ancestor.Cast()->Keys().size() == inheritedKeys.size()) {
        std::vector<std::string> probeKeys;
        std::vector<bool> matched(inheritedKeys.size(), false);
        bool compatible = true;
        for (const auto& key : ancestor.Cast()->Keys()) {
            auto pos = std::find(inheritedKeys.begin(), inheritedKeys.end(), key.Left);
            if (pos == inheritedKeys.end()
                || std::find(std::next(pos), inheritedKeys.end(), key.Left)
                    != inheritedKeys.end()) {
                compatible = false;
                break;
            }
            const size_t index = static_cast<size_t>(
                std::distance(inheritedKeys.begin(), pos));
            const auto& laterKey = consumerJoin.Keys()[index];
            if (matched[index] || key.NullsEqual != laterKey.NullsEqual
                || !SameKeyType(*ancestor.Cast()->Right()->OutputColumns(),
                    key.Right, *consumerJoin.Right()->OutputColumns(),
                    laterKey.Right)) {
                compatible = false;
                break;
            }
            matched[index] = true;
            probeKeys.push_back(laterKey.Right);
        }
        if (compatible) {
            auto placement = BestReusePlacement(left,
                JoinSideKeys(*ancestor.Cast(), EJoinFilterSide::Left),
                consumerJoin.Right(), probeKeys);
            if (placement && (!best
                    || placement->Benefit > best->Placement.Benefit)) {
                best = TReusablePlacement{
                    .Id = producer->Id,
                    .Placement = std::move(*placement)};
            }
        }
    }
    FindReusableFilter(left, inheritedKeys, consumerJoin, best);
}

// A join drops its own filter for a reused one that saves more. Its own
// filter's consumers are all below it.
void AdoptReusedFilter(const NQumir::TIntrusivePtr<TJoinOperator>& join,
    const TReusablePlacement& reused)
{
    if (const auto& own = join->RuntimeFilter()) {
        auto ownDecision = ChooseRuntimeFilter(*join, false);
        if (ownDecision && ownDecision->Benefit >= reused.Placement.Benefit) {
            return;
        }
        RemoveFilterUse(join, own->Id);
        join->MutableRuntimeFilter() = std::nullopt;
    }
    AttachPlacement(reused.Placement.Targets, reused.Id);
}

void ReuseRuntimeFilters(const TOperatorPtr& root) {
    for (const auto& input : root->Inputs()) {
        ReuseRuntimeFilters(input);
    }
    auto join = TMaybeOp<TJoinOperator>(root);
    if (!join || join.Cast()->JoinType() != EJoinType::Left
        || join.Cast()->Keys().empty()) {
        return;
    }
    auto leftKeys = JoinSideKeys(*join.Cast(), EJoinFilterSide::Left);
    std::optional<TReusablePlacement> best;
    FindReusableFilter(join.Cast()->Left(), leftKeys, *join.Cast(), best);
    if (best) {
        AdoptReusedFilter(join.Cast(), *best);
    }
}

bool ContainsOperator(const TOperatorPtr& root, const IOperator* target) {
    if (root.Get() == target) {
        return true;
    }
    return std::ranges::any_of(root->Inputs(), [&](const auto& input) {
        return ContainsOperator(input, target);
    });
}

// Estimates ignore runtime filters, so a second filter on an input that
// already tests one would be credited with rows the first one rejects.
bool UsesOtherFilter(const TOperatorPtr& root, std::optional<uint32_t> ignored) {
    if (std::ranges::any_of(root->RuntimeFilterUses,
            [&](const auto& use) { return use.Id != ignored; })) {
        return true;
    }
    return std::ranges::any_of(root->Inputs(), [&](const auto& input) {
        return UsesOtherFilter(input, ignored);
    });
}

using TFilterBuilds = std::unordered_map<uint32_t, TOperatorPtr>;

void CollectFilterBuilds(const TOperatorPtr& root, TFilterBuilds& builds) {
    if (const auto join = TMaybeOp<TJoinOperator>(root).Cast(); join && join->RuntimeFilter()) {
        const auto& filter = *join->RuntimeFilter();
        builds.emplace(filter.Id, BuildInput(*join, filter.BuildSide));
    }
    for (const auto& input : root->Inputs()) {
        CollectFilterBuilds(input, builds);
    }
}

// A filter publishes when its build input ends, after every filter that
// input tests.
bool PublishesAfter(uint32_t id, uint32_t other, const TFilterBuilds& builds,
    std::unordered_set<uint32_t>& visited)
{
    if (id == other) {
        return true;
    }
    const auto build = builds.find(id);
    if (build == builds.end() || !visited.insert(id).second) {
        return false;
    }
    return std::ranges::any_of(builds, [&](const auto& entry) {
        return HasFilterUse(build->second, entry.first)
            && PublishesAfter(entry.first, other, builds, visited);
    });
}

// A consumer of `id` inside another filter's build makes that filter wait
// for `id`, which must not wait for it in turn.
bool ClosesCycle(const TFilterBuilds& builds, uint32_t id,
    const TConsumerPlacement& placement)
{
    return std::ranges::any_of(builds, [&](const auto& entry) {
        std::unordered_set<uint32_t> visited;
        return std::ranges::any_of(placement, [&](const auto& target) {
                return ContainsOperator(entry.second, target.Operator.Get());
            })
            && PublishesAfter(id, entry.first, builds, visited);
    });
}

void CollectInnerRegion(const TOperatorPtr& node,
    std::vector<NQumir::TIntrusivePtr<TJoinOperator>>& joins,
    std::vector<TOperatorPtr>& boundaries, TUnionFind<std::string>& equal)
{
    const auto join = TMaybeOp<TJoinOperator>(node).Cast();
    if (!join || join->JoinType() != EJoinType::Inner) {
        boundaries.push_back(node);
        return;
    }
    for (const auto& key : join->Keys()) {
        // A NULL-safe key does not reject NULLs, and a cast may not be exact.
        if (!key.NullsEqual && SameKeyType(*join->Left()->OutputColumns(),
                key.Left, *join->Right()->OutputColumns(), key.Right)) {
            equal.Union(key.Left, key.Right);
        }
    }
    CollectInnerRegion(join->Left(), joins, boundaries, equal);
    CollectInnerRegion(join->Right(), joins, boundaries, equal);
    joins.push_back(join);
}

// The candidates equal to the producer's probe keys, in the producer's key
// order, as its filter hashes them.
std::optional<std::vector<std::string>> DomainProbeKeys(
    const TJoinOperator& producer, const TOperatorPtr& target,
    const std::vector<std::string>& candidates, TUnionFind<std::string>& equal)
{
    const auto side = producer.RuntimeFilter()->BuildSide;
    const auto probe = ProbeInput(producer, side)->OutputColumns();
    std::vector<std::string> keys;
    for (const auto& key : producer.Keys()) {
        const auto& probeKey = side == EJoinFilterSide::Left ? key.Right : key.Left;
        const auto match = std::ranges::find_if(candidates, [&](const auto& name) {
            return std::ranges::find(keys, name) == keys.end()
                && equal.Connected(probeKey, name)
                && SameKeyType(*probe, probeKey, *target->OutputColumns(), name);
        });
        if (key.NullsEqual || match == candidates.end()) {
            return std::nullopt;
        }
        keys.push_back(*match);
    }
    return keys;
}

// Every output row of a region of inner joins satisfies all their key
// equalities, so a domain published inside one input of a join also holds
// for the equal keys of its other input.
void ReuseInnerRegion(const TOperatorPtr& root,
    const std::vector<NQumir::TIntrusivePtr<TJoinOperator>>& joins,
    TUnionFind<std::string>& equal)
{
    for (const auto& consumer : joins) {
        const auto& own = consumer->RuntimeFilter();
        const auto ownId = own.transform([](const auto& filter) { return filter.Id; });
        TFilterBuilds builds;
        CollectFilterBuilds(root, builds);
        if (ownId) {
            builds.erase(*ownId);
        }
        std::optional<TReusablePlacement> best;
        for (auto side : {EJoinFilterSide::Left, EJoinFilterSide::Right}) {
            // A replaced filter must have its probe at the same input.
            const auto target = ProbeInput(*consumer, side);
            if ((own && own->BuildSide != side) || UsesOtherFilter(target, ownId)) {
                continue;
            }
            std::vector<std::string> candidates;
            if (own) {
                candidates = ProbeKeys(*consumer, side);
            } else {
                for (const auto& [name, type] : target->OutputColumns()->Fields) {
                    candidates.push_back(name);
                }
            }
            for (const auto& producer : joins) {
                const auto& filter = producer->RuntimeFilter();
                if (!filter || !ContainsOperator(BuildInput(*consumer, side), producer.Get())) {
                    continue;
                }
                const auto keys = DomainProbeKeys(*producer, target, candidates, equal);
                // A replacement covers the whole key tuple of the filter it replaces.
                if (!keys || (own && keys->size() != candidates.size())) {
                    continue;
                }
                auto placement = BestReusePlacement(
                    BuildInput(*producer, filter->BuildSide),
                    JoinSideKeys(*producer, filter->BuildSide), target, *keys);
                if (placement && (!best || placement->Benefit > best->Placement.Benefit)
                    && !ClosesCycle(builds, filter->Id, placement->Targets)) {
                    best = TReusablePlacement{
                        .Id = filter->Id, .Placement = std::move(*placement)};
                }
            }
        }
        if (best) {
            AdoptReusedFilter(consumer, *best);
        }
    }
}

// Regions below are handled first, as ReuseRuntimeFilters handles joins.
void ReuseInnerKeyDomains(const TOperatorPtr& root, const TOperatorPtr& node) {
    auto join = TMaybeOp<TJoinOperator>(node);
    if (!join || join.Cast()->JoinType() != EJoinType::Inner) {
        for (const auto& input : node->Inputs()) {
            ReuseInnerKeyDomains(root, input);
        }
        return;
    }
    std::vector<NQumir::TIntrusivePtr<TJoinOperator>> joins;
    std::vector<TOperatorPtr> boundaries;
    TUnionFind<std::string> equal;
    CollectInnerRegion(node, joins, boundaries, equal);
    for (const auto& boundary : boundaries) {
        ReuseInnerKeyDomains(root, boundary);
    }
    ReuseInnerRegion(root, joins, equal);
}

} // namespace

void PlaceRuntimeFilterConsumers(const TOperatorPtr& root) {
    for (const auto& child : root->Inputs()) {
        PlaceRuntimeFilterConsumers(child);
    }
    auto join = TMaybeOp<TJoinOperator>(root);
    if (!join || !join.Cast()->RuntimeFilter()) {
        return;
    }
    const auto& filter = *join.Cast()->RuntimeFilter();
    if (!CanPublishRuntimeFilter(*join.Cast(), filter.BuildSide)) {
        throw std::runtime_error("runtime filter build side is unsafe for join type");
    }
    auto probe = ProbeInput(*join.Cast(), filter.BuildSide);
    if (HasFilterUse(probe, filter.Id)) {
        return;
    }

    auto candidates = PlacementCandidates(probe,
        ProbeKeys(*join.Cast(), filter.BuildSide));
    AttachPlacement(candidates.back(), filter.Id);
}

namespace {

// Marks the operators at or above a target.
bool MarkFiltered(const TOperatorPtr& op, const std::vector<TOperatorPtr>& targets,
    std::unordered_set<const IOperator*>& filtered)
{
    bool reached = std::ranges::find(targets, op) != targets.end();
    for (const auto& child : op->Inputs()) {
        reached |= MarkFiltered(child, targets, filtered);
    }
    if (reached) {
        filtered.insert(op.Get());
    }
    return reached;
}

// Attach decides the joins of a copy after it places the enclosing join's
// filter there. A join that publishes a filter from the input it reaches
// carries it into the other input, which then keeps the same share of rows.
// A target inside a definition that the copy reads counts at its reference.
void ChainRuntimeFilters(const TOperatorPtr& op,
    const std::unordered_set<const IOperator*>& filtered,
    std::vector<TOperatorPtr>& targets)
{
    if (auto join = TMaybeOp<TJoinOperator>(op)) {
        const bool left = filtered.contains(join.Cast()->Left().Get());
        if (left != filtered.contains(join.Cast()->Right().Get())) {
            const auto decision = ChooseRuntimeFilter(*join.Cast(), false);
            if (decision && (decision->BuildSide == EJoinFilterSide::Left) == left) {
                for (const auto& target : decision->Targets) {
                    const auto ref = std::ranges::find_if(target.UpstreamStages,
                        [](const auto& stage) { return TMaybeOp<TCteRef>(stage.Operator); });
                    targets.push_back(ref == target.UpstreamStages.end()
                        ? target.Operator : ref->Operator);
                }
            }
        }
    }
    for (const auto& child : op->Inputs()) {
        if (filtered.contains(child.Get())) {
            ChainRuntimeFilters(child, filtered, targets);
        }
    }
}

void CollectReferenceRuntimeFilters(const TOperatorPtr& node,
    TReferenceRuntimeFilters& out)
{
    if (auto join = TMaybeOp<TJoinOperator>(node)) {
        // The decision sees through references, as Attach sees the copies.
        const auto decision = ChooseRuntimeFilter(*join.Cast(), false);
        if (decision && decision->PassFraction) {
            std::unordered_map<const TCteRef*, TConsumerPlacement> placements;
            for (const auto& target : decision->Targets) {
                // Placement enters one reference at most.
                for (const auto& stage : target.UpstreamStages) {
                    if (auto ref = TMaybeOp<TCteRef>(stage.Operator)) {
                        placements[ref.Cast().Get()].push_back(target);
                    }
                }
            }
            for (const auto& [ref, placement] : placements) {
                const auto& plan = ref->Def()->Plan;
                TRuntimeFilterReach reach{.PassFraction = *decision->PassFraction};
                for (const auto& target : placement) {
                    reach.Targets.push_back(target.Operator);
                }
                std::unordered_set<const IOperator*> filtered;
                MarkFiltered(plan, reach.Targets, filtered);
                // Id 0 is never published: the uses only inform the decisions.
                AttachPlacement(placement, 0);
                ChainRuntimeFilters(plan, filtered, reach.Targets);
                RemoveFilterUse(plan, 0);
                out[ref].push_back(std::move(reach));
            }
        }
    }
    for (const auto& child : node->Inputs()) {
        CollectReferenceRuntimeFilters(child, out);
    }
}

} // namespace

TReferenceRuntimeFilters InlinedReferenceRuntimeFilters(const TOperatorPtr& root) {
    TReferenceRuntimeFilters filters;
    CollectReferenceRuntimeFilters(root, filters);
    return filters;
}

std::vector<TRuntimeFilterScanKey> RuntimeFilterScanKeys(
    const TOperatorPtr& consumer, const std::vector<std::string>& probeKeys)
{
    std::vector<TRuntimeFilterScanKey> keys;
    for (const auto& target : PlacementCandidates(consumer, probeKeys).back()) {
        auto maybeSource = TMaybeOp<TSourceOperator>(target.Operator);
        if (!maybeSource) {
            continue;
        }
        const auto source = maybeSource.Cast();
        for (size_t key = 0; key < target.ProbeKeys.size(); ++key) {
            for (const auto& column : source->TableSchema().Columns) {
                if (source->OutputColumnName(column.Name) == target.ProbeKeys[key]) {
                    keys.push_back({.Source = source.Get(), .Key = key, .Column = std::string(column.Name)});
                }
            }
        }
    }
    return keys;
}

} // namespace NQdb
