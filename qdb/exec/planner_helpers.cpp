#include <qdb/exec/planner_helpers.h>
#include <qdb/exec/runtime_context.h>
#include <qdb/exec/sort_key_ops.h>
#include <qdb/io/row_layouts.h>
#include <qdb/plan/ops/aggregate.h>
#include <qdb/plan/ops/join.h>
#include <qdb/plan/ops/limit.h>
#include <qdb/plan/ops/late_materialize.h>
#include <qdb/plan/ops/one_row.h>
#include <qdb/plan/passes/decimal_ranges.h>
#include <qdb/kernel/column_value.h>
#include <qdb/kernel/compiler.h>
#include <qdb/kernel/annotate_type.h>
#include <qdb/kernel/spec.h>
#include <qdb/modules/qumirdb.h>
#include <qdb/plan/types/date.h>
#include <qdb/plan/types/decimal.h>
#include <qdb/plan/types/dict_string.h>
#include <qdb/plan/types/nullable.h>
#include <qdb/plan/types/type_text.h>

#include <qumir/parser/type.h>

#include <algorithm>
#include <bit>
#include <cmath>
#include <limits>
#include <ostream>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>

namespace NQdb {
namespace {

// Byte width of the kernel output buffer per row for a computed column.
// For TStringType (string computed columns), the JIT kernel writes one
// TStringView struct (16 bytes) per row; the executor post-converts those.
size_t ProjectColumnWidth(const NQumir::NAst::TTypePtr& type) {
    using namespace NQumir::NAst;
    if (TMaybeType<TStringType>(UnwrapNamedValueType(UnwrapNullableType(type)))) {
        return 16; // sizeof(TStringView): ptr(8) + size(8)
    }
    if (const auto width = NKernel::FixedValueWidth(type)) {
        return static_cast<size_t>(width);
    }
    throw NQumir::TError(
        "project: unsupported computed column type " +
        SqlTypeName(type));
}

// Returns the kernel-level type the project kernel should write for a computed
// column. StringView is resolved from the qumirdb source module before lowering.
NQumir::NAst::TTypePtr ProjectJitType(NQumir::NAst::TTypeFactory& types, const NQumir::NAst::TTypePtr& outType) {
    using namespace NQumir::NAst;
    if (IsDecimalType(outType)) {
        return DecimalStorageTypeFor(types, outType);
    }
    if (TMaybeType<TStringType>(UnwrapNamedValueType(UnwrapNullableType(outType)))) {
        TTypePtr sv = NQumir::NRegistry::QumirDbNamedType(types, "StringView");
        // Keep nullability so the project kernel emits the Nullable[StringView] split
        // (Value -> data, Valid -> mask) instead of casting the struct to StringView.
        return IsNullableType(outType) ? MakeNullableType(types, std::move(sv)) : sv;
    }
    return outType;
}

bool IsRadixSortableType(const NQumir::NAst::TTypePtr& type) {
    using namespace NQumir::NAst;
    if (DecimalSpecOfValueType(UnwrapNullableType(type))) {
        return true; // 128-bit decimal: two-word radix (sort_binint_rowids)
    }
    auto inner = UnwrapNamedValueType(UnwrapNullableType(type));
    return static_cast<bool>(MaybeIntegerType(inner)) ||
        static_cast<bool>(TMaybeType<TFloatType>(inner)) ||
        static_cast<bool>(TMaybeType<TBoolType>(inner)) ||
        static_cast<bool>(TMaybeType<TStringType>(inner));
}

struct TSortKernelInputs {
    std::vector<TSortRadixKeyInput> RadixKeys;
    bool AllKeysRadixSortable = true;
};

TSortKernelInputs BuildSortKernelInputs(const NKernel::TOperatorKernelSpec& spec) {
    TSortKernelInputs inputs;
    inputs.RadixKeys.reserve(spec.SortKeys.size());
    for (const auto& key : spec.SortKeys) {
        inputs.AllKeysRadixSortable =
            inputs.AllKeysRadixSortable && IsRadixSortableType(key.Column.Type);
        inputs.RadixKeys.push_back({
            .ColumnIndex = key.Column.Index,
            .Type = key.Column.Type,
            .Desc = key.Direction == ESortDirection::Desc,
            .NullsFirst = EffectiveSortNulls(key.Direction, key.Nulls) == ESortNulls::First,
        });
    }
    return inputs;
}

std::vector<TSortColumnRef> SortColumnRefs(const std::vector<TSortRadixKeyInput>& keys) {
    std::vector<TSortColumnRef> columns;
    columns.reserve(keys.size());
    for (const auto& key : keys) {
        const auto value = ValueTypeOf(key.Type);
        if (!value) {
            throw NQumir::TError("sort key of unsupported type " + key.Type->ToString());
        }
        columns.push_back({.Index = key.ColumnIndex, .Value = *value});
    }
    return columns;
}

const NQumir::NAst::TStructType& SortInputStruct(const NQumir::NAst::TTypePtr& inputType) {
    auto* inputStruct = static_cast<const NQumir::NAst::TStructType*>(inputType);
    if (!inputStruct) {
        throw std::logic_error("sort input must have TStructType");
    }
    return *inputStruct;
}

std::vector<TSortRadixKeyInput> SortRadixKeys(const NKernel::TOperatorKernelSpec& spec) {
    auto inputs = BuildSortKernelInputs(spec);
    if (!inputs.AllKeysRadixSortable || inputs.RadixKeys.empty()) {
        throw std::logic_error("sort kernel is unavailable for requested keys");
    }
    return std::move(inputs.RadixKeys);
}

// The layout kernel/state/sort.oz reads.
std::vector<int64_t> SortStageWords(
    const std::vector<TSortRadixKeyInput>& keys, std::optional<int64_t> topLimit)
{
    const bool nullable = std::any_of(keys.begin(), keys.end(),
        [](const TSortRadixKeyInput& key) { return IsNullableType(key.Type); });
    std::vector<int64_t> words{
        topLimit ? *topLimit : -1,
        JoinOutputBatchRows,
        static_cast<int64_t>(RadixWorkStride(SortColumnRefs(keys))),
        nullable ? 1 : 0,
        static_cast<int64_t>(keys.size()),
    };
    for (const auto& key : keys) {
        words.push_back(key.Desc ? 1 : 0);
    }
    for (const auto& key : keys) {
        words.push_back(key.NullsFirst ? 1 : 0);
    }
    return words;
}

const NQumir::NAst::TStructType& WindowInputStruct(const NQumir::NAst::TTypePtr& inputType) {
    auto* inputStruct = static_cast<const NQumir::NAst::TStructType*>(inputType);
    if (!inputStruct) {
        throw std::logic_error("window input must have TStructType");
    }
    return *inputStruct;
}

// Resolve a key/arg name the same way the hash-shuffle does (MakeGroupKeyHash
// in plan_lowerer.cpp): bare-suffix OR exact match, first hit. Keeping the two
// in lockstep guarantees the shuffle and the per-task boundary detection pick
// the same column even when a bare suffix collides (e.g. `a.k` and `k`).
int32_t WindowFieldIndex(const NQumir::NAst::TStructType& inputStruct, const std::string& name) {
    for (size_t i = 0; i < inputStruct.Fields.size(); ++i) {
        const std::string& field = inputStruct.Fields[i].first;
        auto dot = field.rfind('.');
        const std::string bare =
            dot != std::string::npos ? field.substr(dot + 1) : field;
        if (bare == name || field == name) {
            return static_cast<int32_t>(i);
        }
    }
    throw std::logic_error("window: column not found: " + name);
}

// WindowSortKeys on their input columns. Clusters partitions and orders within
// each; the segmented scan runs over this order.
std::vector<TSortRadixKeyInput> WindowRadixKeys(
    const TWindowOperator& window, const NQumir::NAst::TStructType& inputStruct)
{
    std::vector<TSortRadixKeyInput> radixKeys;
    for (const auto& key : WindowSortKeys(window)) {
        const int32_t idx = WindowFieldIndex(inputStruct, key.Column);
        radixKeys.push_back({
            .ColumnIndex = idx,
            .Type = inputStruct.Fields[idx].second,
            .Desc = key.Direction == ESortDirection::Desc,
            .NullsFirst = EffectiveSortNulls(key.Direction, key.Nulls) == ESortNulls::First,
        });
    }
    if (radixKeys.empty()) {
        throw NQumir::TError(
            "window without partition/order is not supported in exec yet");
    }
    return radixKeys;
}

void PrintKernelSpec(std::ostream* out, const NKernel::TOperatorKernelSpec& spec) {
    if (!out) {
        return;
    }
    *out << "\n========== KERNEL SPEC ==========\n";
    NKernel::PrintKernelSpec(*out, spec);
    *out << "=================================\n";
}

} // namespace

std::optional<uint64_t> EstimateAggregateGroupCount(
    const TAggregateOperator& aggregate)
{
    const auto inputStats = aggregate.Input()->Stats_;
    if (!inputStats || aggregate.GroupKeys().empty()) {
        return std::nullopt;
    }

    uint64_t groups = 1;
    for (const auto& key : aggregate.GroupKeys()) {
        auto it = inputStats->ColumnStats.find(key);
        if (it == inputStats->ColumnStats.end() ||
            !it->second || !it->second->Ndv)
        {
            return std::nullopt;
        }
        const uint64_t ndv = *it->second->Ndv;
        if (ndv == 0) {
            return std::nullopt;
        }
        if (groups > inputStats->RowCount / ndv) {
            groups = inputStats->RowCount;
        } else {
            groups *= ndv;
        }
    }
    return std::min(groups, inputStats->RowCount);
}

std::optional<uint64_t> EstimateAggregateGroupsForSizing(
    const TAggregateOperator& aggregate)
{
    if (const auto groups = EstimateAggregateGroupCount(aggregate)) {
        return groups;
    }
    // The optimizer's row estimate of the aggregate guesses the NDV of a key
    // without statistics, such as an expression (EstimateStats). A plan
    // decision must not rest on that guess, but a table may be sized by it:
    // a guess too high costs a bounded allocation (the byte budget below), a
    // guess too low a few doublings, where no estimate costs them all.
    if (aggregate.Stats_ && !aggregate.GroupKeys().empty()) {
        return aggregate.Stats_->RowCount;
    }
    return std::nullopt;
}

NQumir::TIntrusivePtr<TAggregateOperator> BuildAggregateCombineOperator(
    NQumir::NAst::TTypeFactory& types,
    const TAggregateOperator& aggregate,
    std::vector<std::string> groupKeys)
{
    std::vector<TAggregateSpec> combineAggs;
    combineAggs.reserve(aggregate.Aggs().size());
    for (const auto& agg : aggregate.Aggs()) {
        std::string func = agg.Func == "count" ? "sum" : agg.Func;
        combineAggs.push_back(TAggregateSpec{
            .Name = agg.Name,
            .Func = std::move(func),
            .Arg = NQumir::MakeIntrusive<NQumir::NAst::TIdentExpr>(
                NQumir::TLocation{}, agg.Name),
            .EmptyIsZero = agg.Func == "count" || agg.EmptyIsZero,
        });
    }
    return NQumir::MakeIntrusive<TAggregateOperator>(
        types, aggregate.Input(), std::move(groupKeys), std::move(combineAggs));
}

NQumir::TIntrusivePtr<TProjectOperator> BuildAggregatePassThroughOperator(
    NQumir::NAst::TTypeFactory& types,
    const TAggregateOperator& aggregate)
{
    using namespace NQumir::NAst;
    const auto inputColumns = aggregate.Input()->OutputColumns();
    if (!inputColumns) {
        return nullptr;
    }
    const auto* inputStruct = inputColumns;
    const NQumir::TLocation loc{};
    auto ident = [&](const std::string& name) {
        return NQumir::MakeIntrusive<TIdentExpr>(loc, name);
    };
    auto literal = [&](int64_t value) {
        return NQumir::MakeIntrusive<TNumberExpr>(loc, value, types);
    };

    std::vector<TProjectionSpec> projections;
    projections.reserve(aggregate.GroupKeys().size() + aggregate.Aggs().size());
    for (const auto& key : aggregate.GroupKeys()) {
        projections.push_back({.Name = key, .Expression = ident(key)});
    }
    for (const auto& agg : aggregate.Aggs()) {
        // Aggregate arguments at this boundary are column references.
        auto argIdent = agg.Arg ? TMaybeNode<TIdentExpr>(agg.Arg) : TMaybeNode<TIdentExpr>(nullptr);
        if (agg.Arg && !argIdent) {
            return nullptr;
        }
        TExprPtr state;
        if (agg.Func == "count") {
            state = argIdent
                ? NQumir::MakeIntrusive<TIfExpr>(
                    loc,
                    NQumir::MakeIntrusive<TCallExpr>(
                        loc, ident("qdb_is_null"), std::vector<TExprPtr>{ident(argIdent.Cast()->Name)}),
                    literal(0),
                    literal(1))
                : TExprPtr(literal(1));
        } else if (argIdent && (agg.Func == "sum" || agg.Func == "min" || agg.Func == "max")) {
            const auto& argName = argIdent.Cast()->Name;
            auto argType = FieldType(inputStruct, argName);
            auto stateType = AggregateResultType(types, agg.Func, argType);
            if (!argType || !stateType) {
                return nullptr;
            }
            state = ident(argName);
            // The state of an integer aggregate is i64 whatever the argument width.
            if (TypeKey(UnwrapNullableType(argType)) != TypeKey(UnwrapNullableType(stateType))) {
                state = NQumir::MakeIntrusive<TCastExpr>(loc, std::move(state), UnwrapNullableType(stateType));
            }
        } else {
            return nullptr;
        }
        projections.push_back({.Name = agg.Name, .Expression = std::move(state)});
    }
    return NQumir::MakeIntrusive<TProjectOperator>(types, aggregate.Input(), std::move(projections));
}

int64_t EstimateAggregateInitialCapacity(
    const TAggregateOperator& aggregate,
    size_t partitionCount)
{
    constexpr uint64_t DefaultCapacity = 8;
    const auto estimatedGroups = EstimateAggregateGroupsForSizing(aggregate);
    if (!estimatedGroups || *estimatedGroups == 0) {
        return DefaultCapacity;
    }
    const uint64_t groups = *estimatedGroups;

    const uint64_t partitions = std::max<uint64_t>(partitionCount, 1);
    const uint64_t groupsPerPartition =
        groups / partitions + (groups % partitions != 0);
    // The table grows before the next insertion would cross 87.5%.
    uint64_t required = groupsPerPartition >
            (std::numeric_limits<uint64_t>::max() - 6) / 8
        ? std::numeric_limits<uint64_t>::max()
        : (groupsPerPartition * 8 + 6) / 7;

    // NDV may be a HyperLogLog estimate (TStats::NdvIsExact) and a filter
    // below the aggregate can cut the real group count by orders of magnitude
    // Cap the up-front allocation so a wrong guess costs a few doublings
    // instead of gigabytes: aht_init allocates keys and group_keys of
    // key_size each, two i64 metadata arrays and one i64 buffer per aggregate
    constexpr uint64_t ByteBudget = 256ull << 20;
    constexpr uint64_t AssumedKeyBytes = 16;
    const uint64_t slotBytes = 16 +
        8 * aggregate.Aggs().size() +
        2 * AssumedKeyBytes * aggregate.GroupKeys().size();
    required = std::min(
        required, std::max(ByteBudget / slotBytes, DefaultCapacity));

    return static_cast<int64_t>(
        std::bit_ceil(std::max(required, DefaultCapacity)));
}

TAggregateTaskEstimate EstimateAggregateTask(
    const TAggregateOperator& aggregate,
    size_t partitionCount)
{
    TAggregateTaskEstimate estimate{
        .InitialCapacity = EstimateAggregateInitialCapacity(aggregate, partitionCount),
    };
    if (const auto groups = EstimateAggregateGroupsForSizing(aggregate)) {
        // A share rounds up, so that no task is planned below it.
        const uint64_t partitions = std::max<uint64_t>(partitionCount, 1);
        estimate.Groups = *groups / partitions + (*groups % partitions != 0);
    }
    return estimate;
}

int64_t AggregateRowLayoutMinGroups(int64_t rowBytes, size_t stateWords)
{
    // The swiss table reads one array per state word, so the more words a
    // group has, the smaller the table from which the row layout is faster.
    // AggregateTable.DISABLED_LayoutMicrobenchmark measured the crossover
    // with one task per worker (18), as a parallel aggregate runs: the row
    // table holds about 8 MiB there with one state word, 3 MiB with two,
    // 1-1.5 MiB with four, and rows are faster at every size with eight, for
    // i64 and (i64, i32) keys alike. 8 MiB / words^1.5 follows those points.
    constexpr double OneWordBytes = 8 << 20;
    const double words = static_cast<double>(std::max<size_t>(stateWords, 1));
    const double bytes = OneWordBytes / (words * std::sqrt(words));
    return std::max<int64_t>(static_cast<int64_t>(bytes) / std::max<int64_t>(rowBytes, 1), 1);
}

bool AggregateMayUseRowLayout(NScheduler::EAggregateTableKind table, const TAggregateOperator& aggregate)
{
    using enum NScheduler::EAggregateTableKind;
    // An aggregate without keys (a global one, or its combine) holds one group,
    // which its swiss Init seeds.
    if (aggregate.GroupKeys().empty()) {
        return false;
    }
    // Every aggregate has a state word, so a grouping without aggregates has
    // none. The row layout saves the state reads of the swiss table, and
    // without states it saves nothing: a swiss hit reads a control group and
    // the key, a row hit an entry and the row, and the entries take more bytes
    // than the control bytes. The bound was measured from one state word up
    // and grows without limit as the words go to zero, so auto keeps such a
    // table swiss.
    return table == Row || (table == Auto && !aggregate.Aggs().empty());
}

TAggregateTablePlan PlanAggregateTable(
    const TAggregateTaskEstimate& estimate,
    const TAggregateKernelMeta& kernels,
    NScheduler::EAggregateTableKind table)
{
    using enum NScheduler::EAggregateTableKind;
    TAggregateTablePlan plan{.InitialCapacity = estimate.InitialCapacity};
    // Without state words auto keeps the table swiss (AggregateMayUseRowLayout).
    if (kernels.RowBytes == 0 || table == Swiss || (table == Auto && kernels.StateWords == 0)) {
        return plan;
    }
    // Row entries for the estimated groups of the task. An estimate can be
    // far too high (#342), so they are capped as the swiss slots are, by the
    // groups the slots of the byte budget hold: a table that grows past them
    // costs a few rewrites of its entries.
    const uint64_t groups = std::min<uint64_t>(estimate.Groups.value_or(0),
        estimate.InitialCapacity - estimate.InitialCapacity / 8);
    if (table == Row) {
        plan.Layout = EAggregateTableLayout::Row;
        plan.InitialGroups = static_cast<int64_t>(groups);
        return plan;
    }
    // Auto: the swiss table must grow, and so move, once it holds the
    // groups from which rows are faster.
    plan.RowSwitchGroups = AggregateRowLayoutMinGroups(kernels.RowBytes, kernels.StateWords);
    int64_t switchCapacity = 8;
    while (switchCapacity - switchCapacity / 8 < plan.RowSwitchGroups) {
        switchCapacity *= 2;
    }
    plan.InitialCapacity = std::min(plan.InitialCapacity, switchCapacity);
    plan.RowExpectedGroups = static_cast<int64_t>(groups);
    return plan;
}

NQumir::NAst::TTypePtr BuildSourceRuntimeType(NQumir::NAst::TTypeFactory& types, TSourceOperator& src)
{
    const auto& table = src.GetTable();
    // The narrowed reader's schema is the row the scan emits.
    std::unique_ptr<ISource> narrowed;
    if (auto requiredColumns = src.RequiredColumns()) {
        std::unordered_set<std::string> cols;
        for (auto& [name, _] : requiredColumns->Fields) {
            auto dot = name.rfind('.');
            cols.insert(dot != std::string::npos ? name.substr(dot + 1) : name);
        }
        src.RestrictColumns(cols);
        narrowed = table->MakeSource(std::nullopt, std::move(cols), {});
    }

    auto&& qualSt = src.OutputColumns();
    std::unordered_map<std::string, std::pair<std::string, NQumir::NAst::TTypePtr>> bareToQual;
    if (qualSt) {
        for (const auto& [qname, ftype] : qualSt->Fields) {
            auto dot = qname.rfind('.');
            auto bare = dot != std::string::npos ? qname.substr(dot + 1) : qname;
            bareToQual.try_emplace(bare, qname, ftype);
        }
    }

    std::vector<std::pair<std::string, NQumir::NAst::TTypePtr>> fields;
    const auto schema = narrowed ? narrowed->Schema(types) : src.TableSchema();
    for (const auto& col : schema.Columns) {
        auto bare = std::string(col.Name);
        auto it = bareToQual.find(bare);
        if (it != bareToQual.end()) {
            fields.emplace_back(it->second.first, it->second.second);
        } else {
            fields.emplace_back(bare, col.Type);
        }
    }
    return types.MakeStruct(std::move(fields));
}

NQumir::NAst::TTypePtr DictionaryScanType(
    NQumir::NAst::TTypeFactory& types,
    const NQumir::NAst::TTypePtr& rowType,
    std::span<const std::string> dictionaryColumns)
{
    const auto* row = static_cast<const NQumir::NAst::TStructType*>(rowType);
    auto fields = row->Fields;
    for (auto& [name, type] : fields) {
        const auto dot = name.rfind('.');
        const auto bare = dot != std::string::npos ? name.substr(dot + 1) : name;
        if (std::ranges::find(dictionaryColumns, bare) == dictionaryColumns.end()) {
            continue;
        }
        const auto dictString = MakeDictStringType(types);
        type = IsNullableType(type) ? MakeNullableType(types, dictString) : dictString;
    }
    return types.MakeStruct(std::move(fields));
}

NQumir::NAst::TTypePtr DecodedRowType(
    NQumir::NAst::TTypeFactory& types,
    const NQumir::NAst::TTypePtr& rowType)
{
    const auto* row = static_cast<const NQumir::NAst::TStructType*>(rowType);
    auto fields = row->Fields;
    for (auto& [_, type] : fields) {
        type = SqlValueType(types, type);
    }
    return types.MakeStruct(std::move(fields));
}

bool RowJoinTableServes(
    const TJoinOperator& join,
    NScheduler::EJoinTableKind table,
    EJoinBuildSide buildSide)
{
    const auto type = join.JoinType();
    const bool rowTableType = type == EJoinType::Inner
        || type == EJoinType::LeftSemi
        || type == EJoinType::LeftAnti
        || (type == EJoinType::Left && buildSide == EJoinBuildSide::Right)
        || (type == EJoinType::Right && buildSide == EJoinBuildSide::Left);
    return table == NScheduler::EJoinTableKind::Row
        && rowTableType
        && !join.Keys().empty()
        && buildSide != EJoinBuildSide::Auto;
}

EJoinBuildSide ChooseJoinBuildSide(
    const TJoinOperator& join,
    NScheduler::EJoinTableKind table)
{
    const auto type = join.JoinType();
    // FULL preserves both sides, so it cannot drop either one while streaming.
    if (type == EJoinType::Full) {
        return EJoinBuildSide::Auto;
    }
    // Publishing requires the build side to finish before probing.
    if (const auto& runtimeFilter = join.RuntimeFilter()) {
        return runtimeFilter->BuildSide == EJoinFilterSide::Left
            ? EJoinBuildSide::Left
            : EJoinBuildSide::Right;
    }
    const bool outer = type == EJoinType::Left || type == EJoinType::Right;
    const bool semiAnti = type == EJoinType::LeftSemi || type == EJoinType::LeftAnti;
    if ((type != EJoinType::Inner && !outer && !semiAnti) || join.Keys().empty()) {
        return EJoinBuildSide::Auto;
    }
    // A residual decides each pair, not each key. The row join table runs it
    // on every key match. On the symmetric table only the row marks of a
    // preserved build side know that a residual rejected every key match: the
    // general outer path and the key-only right table of SEMI/ANTI decide by
    // key alone.
    const auto preserved = type == EJoinType::Right
        ? EJoinBuildSide::Right
        : EJoinBuildSide::Left;
    const bool residualDecides = join.Filter() && type != EJoinType::Inner;
    if (residualDecides && table == NScheduler::EJoinTableKind::Symmetric) {
        return preserved;
    }
    auto leftStats = join.Left()->Stats_;
    auto rightStats = join.Right()->Stats_;
    if (!leftStats || !rightStats
        || leftStats->RowCount == 0 || rightStats->RowCount == 0) {
        return residualDecides ? preserved : EJoinBuildSide::Auto;
    }
    // Every join type above can build either input and stream the other, or
    // run symmetric. Building one input stores and hashes it alone but makes
    // the other wait for it. The join builds the input estimated smaller once
    // it is `margin` times smaller, and runs symmetric otherwise.
    //
    // The symmetric outer path stores both inputs and cannot drop either one
    // when the other ends, so an outer join builds its smaller input at any
    // ratio. A preserved build side marks the rows the stream matched and emits
    // the unmarked ones when the stream ends; a null-supplying one pads each
    // unmatched stream row at once.
    //
    // The row join table has no adaptive mode: it needs a fixed build side, so
    // an inner or SEMI/ANTI join it serves builds its smaller input at any
    // ratio. The symmetric inner path stops storing the other input once one
    // ends, and a fixed build side there makes the probe input wait, so it
    // fixes a build side only at JoinAsymmetryRatio; SEMI/ANTI on the
    // symmetric table uses the same margin.
    const bool rowTable = (type == EJoinType::Inner || semiAnti)
        && RowJoinTableServes(join, table, EJoinBuildSide::Left);
    const double margin = outer || rowTable ? 1.0 : JoinAsymmetryRatio;
    const double l = static_cast<double>(leftStats->RowCount);
    const double r = static_cast<double>(rightStats->RowCount);
    auto rows = [&](EJoinBuildSide side) {
        return side == EJoinBuildSide::Left ? l : r;
    };
    // The side checked first wins a tie: the preserved side of an outer join,
    // else the right side, which SEMI/ANTI without a residual stores as keys
    // alone.
    const auto first = type == EJoinType::Left
        ? EJoinBuildSide::Left
        : EJoinBuildSide::Right;
    const auto second = first == EJoinBuildSide::Left
        ? EJoinBuildSide::Right
        : EJoinBuildSide::Left;
    if (rows(first) * margin <= rows(second)) {
        return first;
    }
    if (rows(second) * margin <= rows(first)) {
        return second;
    }
    return EJoinBuildSide::Auto;
}

EKeylessJoinStrategy ChooseKeylessInnerJoin(
    const TKeylessJoinSide& left,
    const TKeylessJoinSide& right)
{
    if (left.Rows <= 0 || right.Rows <= 0) {
        return EKeylessJoinStrategy::BroadcastRight;
    }
    // A row costs at least one cell, so inputs without columns still have work.
    const double leftWidth = static_cast<double>(left.Columns + 1);
    const double rightWidth = static_cast<double>(right.Columns + 1);
    const double leftCells = left.Rows * leftWidth;
    const double rightCells = right.Rows * rightWidth;
    const double pairCells = left.Rows * right.Rows * (leftWidth + rightWidth);
    auto broadcast = [&](double broadcastCells, size_t lanes) {
        return pairCells / static_cast<double>(lanes)
            + KeylessBroadcastCellCost * broadcastCells * static_cast<double>(lanes);
    };
    const double broadcastRight = broadcast(rightCells, left.Lanes);
    const double broadcastLeft = broadcast(leftCells, right.Lanes);
    return broadcastLeft < KeylessMaxCostRatio * broadcastRight
        ? EKeylessJoinStrategy::BroadcastLeft
        : EKeylessJoinStrategy::BroadcastRight;
}

std::string_view JoinBuildSideName(EJoinBuildSide side) {
    switch (side) {
        case EJoinBuildSide::Left: return "left";
        case EJoinBuildSide::Right: return "right";
        case EJoinBuildSide::Auto: return "auto";
    }
    return "auto";
}

TFilterStagePlan PlanFilterStage(
    NQumir::NAst::TTypeFactory& types,
    TFilterOperator& filter,
    const NQumir::NAst::TStructType& inputType,
    const NKernel::TAnnotationContext& annotation,
    TRuntimeContext* runtimeContext)
{
    auto spec = NKernel::BuildFilterKernelSpec(
        types, annotation, inputType, filter.Predicate(), runtimeContext, DecimalInputRanges(filter.Input()));
    auto columnPlan = BuildFilterColumnPlan(types, filter, &inputType);
    return {
        .OutputType = std::move(columnPlan.OutputType),
        .Plan = {.KeptInputColumns = std::move(columnPlan.KeptInputColumns)},
        .Spec = std::move(spec),
    };
}

TFilterColumnPlan BuildFilterColumnPlan(
    NQumir::NAst::TTypeFactory& types,
    const TFilterOperator& filter,
    const NQumir::NAst::TTypePtr& inputType)
{
    auto* inputStruct = static_cast<const NQumir::NAst::TStructType*>(
        inputType);
    if (!inputStruct) {
        throw std::logic_error("filter input must have TStructType");
    }

    // Emit exactly the pruned output columns; a schema identical to the input
    // (by name and order) keeps the zero-copy fast path.
    NQumir::NAst::TTypePtr outputType = nullptr;
    const NQumir::NAst::TStructType* outputStruct = nullptr;
    if (auto* fun = static_cast<const NQumir::NAst::TFunctionType*>(filter.Type)) {
        outputType = fun->ReturnType;
        outputStruct = static_cast<const NQumir::NAst::TStructType*>(outputType);
    }
    // A stale/decorrelated ReturnType can list columns absent from the actual
    // input; only narrow when it is a proper subset, else pass through in full.
    if (outputStruct && !outputStruct->Fields.empty()) {
        std::vector<int32_t> keptIndices;
        keptIndices.reserve(outputStruct->Fields.size());
        // The logical type says VARCHAR where the input carries dictionary codes.
        auto fields = outputStruct->Fields;
        bool dictionaryCodes = false;
        bool subsetOfInput = true;
        bool identity =
            outputStruct->Fields.size() == inputStruct->Fields.size();
        for (size_t o = 0; o < outputStruct->Fields.size(); ++o) {
            const auto& name = outputStruct->Fields[o].first;
            int32_t index = -1;
            for (size_t i = 0; i < inputStruct->Fields.size(); ++i) {
                if (inputStruct->Fields[i].first == name) {
                    index = static_cast<int32_t>(i);
                    break;
                }
            }
            if (index < 0) {
                subsetOfInput = false;
                break;
            }
            if (static_cast<size_t>(index) != o) {
                identity = false;
            }
            if (IsDictStringType(inputStruct->Fields[index].second)) {
                fields[o].second = inputStruct->Fields[index].second;
                dictionaryCodes = true;
            }
            keptIndices.push_back(index);
        }
        if (subsetOfInput && !identity) {
            return {
                .OutputType = dictionaryCodes ? types.MakeStruct(std::move(fields)) : outputType,
                .KeptInputColumns = std::move(keptIndices),
            };
        }
    }

    return {
        .OutputType = inputType,
    };
}

TProjectColumnPlan BuildProjectColumnPlan(
    NQumir::NAst::TTypeFactory& types,
    TProjectOperator& project,
    const NQumir::NAst::TStructType& inputStruct,
    const NKernel::TAnnotationContext& annotation,
    bool decodeCodes)
{
    TProjectColumnPlan plan;
    std::vector<std::pair<std::string, NQumir::NAst::TTypePtr>> outFields;
    auto&& annotatedOutput = project.OutputColumns();
    size_t annotatedFieldIndex = 0;
    for (size_t projectionIndex = 0;
         projectionIndex < project.Projections().size();
         ++projectionIndex)
    {
        const auto& projection = project.Projections()[projectionIndex];
        auto identNode = NQumir::NAst::TMaybeNode<NQumir::NAst::TIdentExpr>(projection.Expression);
        // A decoding project computes the string of a code column instead of passing it.
        const bool passThrough = identNode && !(decodeCodes
            && IsDictStringType(FieldType(&inputStruct, identNode.Cast()->Name)));
        if (passThrough) {
            const std::string& exprName = identNode.Cast()->Name;
            auto it = std::find_if(
                inputStruct.Fields.begin(), inputStruct.Fields.end(),
                [&](const auto& field) { return field.first == exprName; });
            if (it == inputStruct.Fields.end()) {
                throw std::logic_error("project column not found: " + exprName);
            }
            plan.Columns.push_back({
                .Computed = false,
                .Index = static_cast<int32_t>(
                    std::distance(inputStruct.Fields.begin(), it)),
            });
            const std::string& outputName = annotatedOutput
                    && annotatedFieldIndex < annotatedOutput->Fields.size()
                ? annotatedOutput->Fields[annotatedFieldIndex].first
                : projection.Name;
            outFields.emplace_back(outputName, it->second);
            ++annotatedFieldIndex;
        } else {
            NQumir::NAst::TTypePtr outType = nullptr;
            if (projection.Expression->Type
                && !IsNullableType(projection.Expression->Type)
                && NQumir::NAst::TMaybeType<NQumir::NAst::TStructType>(
                    projection.Expression->Type))
            {
                outType = projection.Expression->Type;
            } else if (annotatedOutput
                && annotatedFieldIndex < annotatedOutput->Fields.size())
            {
                outType = annotatedOutput->Fields[annotatedFieldIndex].second;
            }
            if (!outType) {
                outType = NKernel::AnnotateExprType(
                    types, projection.Expression, inputStruct, annotation);
            }
            using namespace NQumir::NAst;
            auto structType = TMaybeType<TStructType>(
                !IsNullableType(outType)
                    ? UnwrapNamedValueType(outType)
                    : TTypePtr{});
            if (!structType && IsNullableType(outType)
                && TMaybeType<TStructType>(
                    UnwrapNamedValueType(UnwrapNullableType(outType))))
            {
                throw NQumir::TError(
                    "nullable struct-return projections are not supported");
            }
            plan.ComputedExprs.push_back(projection.Expression);
            plan.ComputedJitTypes.push_back(ProjectJitType(types, outType));

            auto addComputedColumn = [&](const std::string& fallbackName,
                                         const TTypePtr& fieldType) {
                const std::string& outputName = annotatedOutput
                        && annotatedFieldIndex < annotatedOutput->Fields.size()
                    ? annotatedOutput->Fields[annotatedFieldIndex].first
                    : fallbackName;
                const bool isStr = static_cast<bool>(TMaybeType<TStringType>(
                    UnwrapNamedValueType(UnwrapNullableType(fieldType))));
                plan.Columns.push_back({
                    .Computed = true,
                    .Index = static_cast<int32_t>(plan.ComputedWidths.size()),
                });
                plan.ComputedWidths.push_back(ProjectColumnWidth(fieldType));
                plan.ComputedIsString.push_back(isStr);
                plan.ComputedIsNullable.push_back(IsNullableType(fieldType));
                outFields.emplace_back(outputName, fieldType);
                ++annotatedFieldIndex;
            };

            if (structType) {
                const auto structure = structType.Cast();
                for (const auto& [fieldName, fieldType] : structure->Fields) {
                    addComputedColumn(fieldName, fieldType);
                }
                continue;
            }

            addComputedColumn(projection.Name, outType);
        }
    }
    plan.OutputType = types.MakeStruct(
        std::move(outFields));
    return plan;
}

namespace {

// A computed DECIMAL stored in i128 that the consumer only sums, and whose value the ranges
// of its inputs bound in i64, goes into an i64 buffer as DECIMAL(18, s): SUM takes it into
// its i128 state as it takes any DECIMAL stored in i64, and its result type keeps only s.
void NarrowSummedColumns(
    NQumir::NAst::TTypeFactory& types,
    TProjectColumnPlan& plan,
    const NQumir::NAst::TStructType& inputType,
    const NKernel::TAnnotationContext& annotation,
    const TDecimalColumnRanges& ranges,
    const std::unordered_set<std::string>& summed)
{
    using namespace NQumir::NAst;
    // A struct projection fills several computed columns from one expression.
    if (summed.empty() || plan.ComputedExprs.size() != plan.ComputedWidths.size()) {
        return;
    }
    auto fields = static_cast<const TStructType*>(plan.OutputType)->Fields;
    bool narrowed = false;
    for (size_t i = 0; i < fields.size(); ++i) {
        auto& [name, type] = fields[i];
        const auto decimal = IsNullableType(type) ? std::nullopt : DecimalSpecOfValueType(type);
        if (!plan.Columns[i].Computed || !summed.contains(name) || !decimal
            || DecimalStorageOf(*decimal) == EDecimalStorage::I64)
        {
            continue;
        }
        const size_t k = static_cast<size_t>(plan.Columns[i].Index);
        NKernel::TDecimalRanges probe{.Columns = ranges};
        NKernel::ExpandKernelValue(types, plan.ComputedExprs[k], inputType, annotation, &probe);
        if (!probe.Value
            || std::max(DecimalRangeDigits(*probe.Value), decimal->Scale) > MaxDecimal64Precision)
        {
            continue;
        }
        type = MakeDecimalType(types, {.Precision = MaxDecimal64Precision, .Scale = decimal->Scale});
        plan.ComputedExprs[k] = NQumir::MakeIntrusive<TCastExpr>(NQumir::TLocation{}, plan.ComputedExprs[k], type);
        plan.ComputedJitTypes[k] = ProjectJitType(types, type);
        plan.ComputedWidths[k] = ProjectColumnWidth(type);
        narrowed = true;
    }
    if (narrowed) {
        plan.OutputType = types.MakeStruct(std::move(fields));
    }
}

} // namespace

TProjectStagePlan PlanProjectStage(
    NQumir::NAst::TTypeFactory& types,
    TProjectOperator& project,
    const NQumir::NAst::TStructType& inputType,
    const NKernel::TAnnotationContext& annotation,
    TRuntimeContext* runtimeContext,
    bool decodeCodes,
    const std::unordered_set<std::string>& summed)
{
    auto plan = BuildProjectColumnPlan(types, project, inputType, annotation, decodeCodes);
    const auto ranges = DecimalInputRanges(project.Input());
    NarrowSummedColumns(types, plan, inputType, annotation, ranges, summed);
    // A project without computed columns still runs the step: it only passes the
    // columns on.
    auto spec = NKernel::BuildProjectKernelSpec(
        types, annotation, inputType, plan.ComputedExprs, plan.ComputedJitTypes, runtimeContext, ranges);
    TProjectStagePlan stage;
    stage.OutputType = std::move(plan.OutputType);
    stage.Plan = {
        .Columns = std::move(plan.Columns),
        .ComputedWidths = std::move(plan.ComputedWidths),
        .ComputedIsString = std::move(plan.ComputedIsString),
        .ComputedIsNullable = std::move(plan.ComputedIsNullable),
    };
    stage.Spec = std::move(spec);
    return stage;
}

TProjectStagePlan PlanDictDecodeStage(
    NQumir::NAst::TTypeFactory& types,
    const NQumir::NAst::TStructType& inputType,
    const NKernel::TAnnotationContext& annotation,
    TRuntimeContext* runtimeContext)
{
    using namespace NQumir::NAst;
    const auto* input = &inputType;
    NQumir::TLocation loc{};
    TProjectStagePlan plan{.OutputType = DecodedRowType(types, input)};
    std::vector<TExprPtr> views;
    std::vector<TTypePtr> viewTypes;
    for (size_t i = 0; i < input->Fields.size(); ++i) {
        const auto& [name, type] = input->Fields[i];
        if (!IsDictStringType(type)) {
            plan.Plan.Columns.push_back({.Index = static_cast<int32_t>(i)});
            continue;
        }
        const auto decoded = SqlValueType(types, type);
        plan.Plan.Columns.push_back({.Computed = true, .Index = static_cast<int32_t>(views.size())});
        // ExpandDictString reads the column through qdb_dict_view.
        views.push_back(NQumir::MakeIntrusive<TIdentExpr>(loc, name));
        viewTypes.push_back(ProjectJitType(types, decoded));
        plan.Plan.ComputedWidths.push_back(ProjectColumnWidth(decoded));
        plan.Plan.ComputedIsString.push_back(true);
        plan.Plan.ComputedIsNullable.push_back(IsNullableType(decoded));
    }
    plan.Spec = NKernel::BuildProjectKernelSpec(types, annotation, *input, views, viewTypes, runtimeContext);
    return plan;
}

std::vector<int64_t> PipelineInputLayouts(const NQumir::NAst::TTypePtr& rowType)
{
    std::vector<int64_t> codes;
    for (const auto& layout : RowLayouts(rowType)) {
        codes.push_back(layout.Bitmap ? 0 : layout.IsString() ? -1 : layout.Width);
    }
    return codes;
}

TSortPlanData BuildSortPlanData(
    NQumir::NAst::TTypeFactory& types,
    const NQumir::NAst::TTypePtr& inputType,
    const std::vector<TSortKey>& keys,
    std::string_view kernelName,
    std::optional<int64_t> topLimit,
    TKernelCompilerOptions options)
{
    auto spec = NKernel::BuildSortKernelSpec(types, SortInputStruct(inputType), keys, std::string(kernelName));
    PrintKernelSpec(options.Diagnostics, spec);
    const auto radixKeys = SortRadixKeys(spec);
    TKernelCompiler compiler(std::move(options));
    const auto kernel = compiler.CompileSort(radixKeys, SortInputStruct(inputType), topLimit.has_value());
    return {.Kernel = kernel.Index, .Words = SortStageWords(radixKeys, topLimit)};
}

std::vector<int64_t> SortStageWords(
    NQumir::NAst::TTypeFactory& types,
    const NQumir::NAst::TTypePtr& inputType,
    const std::vector<TSortKey>& keys,
    std::optional<int64_t> topLimit)
{
    return SortStageWords(
        SortRadixKeys(NKernel::BuildSortKernelSpec(types, SortInputStruct(inputType), keys)), topLimit);
}

std::vector<TSortColumnRef> SortKeyColumns(
    NQumir::NAst::TTypeFactory& types,
    const NQumir::NAst::TTypePtr& inputType,
    const std::vector<TSortKey>& keys)
{
    return SortColumnRefs(SortRadixKeys(NKernel::BuildSortKernelSpec(types, SortInputStruct(inputType), keys)));
}

std::vector<TSortKey> WindowSortKeys(const TWindowOperator& window) {
    std::vector<TSortKey> keys;
    for (const auto& partition : window.PartitionKeys()) {
        keys.push_back(TSortKey{.Column = partition});
    }
    keys.insert(keys.end(), window.OrderKeys().begin(), window.OrderKeys().end());
    return keys;
}

std::vector<int64_t> WindowStageWords(
    const TWindowOperator& window,
    const NQumir::NAst::TTypePtr& inputType,
    bool readsCarries)
{
    const auto keys = WindowRadixKeys(window, WindowInputStruct(inputType));
    std::vector<int64_t> words{static_cast<int64_t>(keys.size())};
    for (const auto& key : keys) {
        words.push_back(key.Desc);
    }
    for (const auto& key : keys) {
        words.push_back(key.NullsFirst);
    }
    words.push_back(static_cast<int64_t>(RadixWorkStride(SortColumnRefs(keys))));
    words.push_back(window.TopK() ? window.TopK()->K : -1);
    words.push_back(readsCarries);
    return words;
}

TWindowPlanData BuildWindowPlanData(
    NQumir::NAst::TTypeFactory& types,
    TWindowOperator& window,
    const NQumir::NAst::TTypePtr& inputType,
    TKernelCompilerOptions options,
    bool rangeEntries)
{
    using namespace NQumir::NAst;
    const auto& inputStruct = WindowInputStruct(inputType);
    const auto radixKeys = WindowRadixKeys(window, inputStruct);
    const auto firstOrderKey = radixKeys.begin() + static_cast<ptrdiff_t>(window.PartitionKeys().size());
    const std::vector<TSortRadixKeyInput> partitionRadixKeys(radixKeys.begin(), firstOrderKey);
    const std::vector<TSortRadixKeyInput> orderRadixKeys(firstOrderKey, radixKeys.end());

    // Running (ordered) sum/max honor the frame: only UNBOUNDED PRECEDING ..
    // CURRENT ROW is supported; RANGE mode makes CURRENT ROW peer-inclusive (all
    // rows equal on the order key share the value through the last peer), ROWS is
    // strict row-by-row. Ordered windows always carry a parser-materialized frame.
    auto framePeerInclusive = [&]() -> bool {
        const auto& frame = window.Frame();
        if (!frame) {
            return true; // default RANGE UNBOUNDED PRECEDING .. CURRENT ROW
        }
        const bool fullStart = frame->Start.Kind == EFrameBoundKind::UnboundedPreceding;
        const bool currentEnd = frame->End.Kind == EFrameBoundKind::CurrentRow;
        if (!fullStart || !currentEnd) {
            throw NQumir::TError(
                "window exec supports only UNBOUNDED PRECEDING .. CURRENT ROW "
                "running frames yet");
        }
        return frame->Mode == EWindowFrameMode::Range;
    };

    // Each window function becomes an appended output column. sum is either a
    // full-partition broadcast (no ORDER BY) or a running prefix; avg is
    // currently full-partition only; max is currently ordered-prefix only.
    std::vector<TWindowFuncInput> funcs;
    for (const auto& fn : window.Functions()) {
        if (fn.Func != "sum" && fn.Func != "rank" && fn.Func != "row_number" &&
            fn.Func != "avg" && fn.Func != "max") {
            throw NQumir::TError(
                "window function not supported in exec yet: " + fn.Func);
        }
        if (fn.Func == "rank") {
            if (fn.Arg) {
                throw NQumir::TError("window rank does not accept an argument");
            }
            if (orderRadixKeys.empty()) {
                throw NQumir::TError("window rank requires an order key yet");
            }
            funcs.push_back({
                .Func = fn.Func,
                .ResultType = types.MakeInteger(),
            });
            continue;
        }
        if (fn.Func == "row_number") {
            funcs.push_back({
                .Func = fn.Func,
                .ResultType = types.MakeInteger(),
            });
            continue;
        }
        auto ident = TMaybeNode<TIdentExpr>(fn.Arg);
        if (!ident) {
            throw NQumir::TError("window " + fn.Func + " requires a column argument");
        }
        const int32_t idx = WindowFieldIndex(inputStruct, ident.Cast()->Name);
        const auto& argType = inputStruct.Fields[idx].second;
        auto valueType = UnwrapNullableType(argType);
        const bool isBinInt =
            IsDecimal128Type(valueType) || IsBinIntStorageType(valueType);
        auto inner = PhysicalValueType(types, valueType);
        auto integer = MaybeIntegerType(inner);
        const bool isInteger = static_cast<bool>(integer);
        const bool isFloat = static_cast<bool>(TMaybeType<TFloatType>(inner));
        if (fn.Func == "avg") {
            if (!window.OrderKeys().empty()) {
                throw NQumir::TError(
                    "window avg supports only full-partition frames yet");
            }
            if (!isBinInt && !isFloat && !isInteger) {
                throw NQumir::TError(
                    "window exec supports only integer/f64/decimal arguments for avg yet");
            }
            funcs.push_back({
                .Func = "avg_partition",
                .ArgColumn = idx,
                .ResultType = ComputeWindowAvgResultType(types, argType),
            });
            continue;
        }
        if (fn.Func == "sum") {
            if (!isBinInt && !isFloat && !isInteger) {
                throw NQumir::TError(
                    "window exec supports only integer/f64/decimal arguments for sum yet");
            }
            const bool ordered = !orderRadixKeys.empty();
            funcs.push_back({
                .Func = ordered ? "sum_prefix" : "sum_partition",
                .ArgColumn = idx,
                .ResultType = AggregateResultType(types, "sum", argType),
                .PeerInclusive = ordered && framePeerInclusive(),
            });
            continue;
        }
        if (fn.Func == "max") {
            if (orderRadixKeys.empty()) {
                throw NQumir::TError(
                    "window max supports only ordered running frames yet");
            }
            if (!isBinInt && !TMaybeType<TFloatType>(inner) &&
                (!integer || integer.Cast()->BitWidth() != 64)) {
                throw NQumir::TError(
                    "window exec supports only i64/f64/decimal arguments for max yet");
            }
            funcs.push_back({
                .Func = "max_prefix",
                .ArgColumn = idx,
                .ResultType = inputStruct.Fields[idx].second,
                .PeerInclusive = framePeerInclusive(),
            });
            continue;
        }
        throw NQumir::TError(
            "window function not supported in exec yet: " + fn.Func);
    }

    TKernelCompiler compiler(std::move(options));
    const auto kernel = compiler.CompileWindow(
        radixKeys, inputStruct, partitionRadixKeys, orderRadixKeys, funcs, rangeEntries,
        window.TopK() ? std::string_view(window.TopK()->Func) : std::string_view{});
    // Only a key range of the range scheme reads carries.
    TWindowPlanData plan{.Kernel = kernel.Index, .Words = WindowStageWords(window, inputType, rangeEntries)};
    if (rangeEntries) {
        for (const auto width : WindowCarryWidths(types, inputStruct, funcs)) {
            plan.CarryLayouts.push_back({.Width = width});
        }
    }
    return plan;
}

std::optional<uint64_t> EstimateWindowPartitionCount(const TWindowOperator& window)
{
    const auto inputStats = window.Input()->Stats_;
    if (!inputStats) {
        return std::nullopt;
    }
    uint64_t partitions = 1;
    for (const auto& key : window.PartitionKeys()) {
        auto it = inputStats->ColumnStats.find(key);
        if (it == inputStats->ColumnStats.end() ||
            !it->second || !it->second->Ndv || *it->second->Ndv == 0)
        {
            return std::nullopt;
        }
        const uint64_t ndv = *it->second->Ndv;
        if (partitions > inputStats->RowCount / ndv) {
            return inputStats->RowCount;
        }
        partitions *= ndv;
    }
    return std::min(partitions, std::max<uint64_t>(inputStats->RowCount, 1));
}

bool WindowSupportsRanges(const TWindowOperator& window)
{
    // With ORDER BY, sum and max are running aggregates.
    return !window.OrderKeys().empty() && std::ranges::all_of(window.Functions(), [](const TWindowFunc& fn) {
        return fn.Func == "rank" || fn.Func == "row_number" || fn.Func == "sum" || fn.Func == "max";
    });
}

namespace {

void PrintRuntimePlanNode(
    std::ostream& out,
    const TOperatorPtr& root,
    int depth,
    NScheduler::EJoinTableKind table)
{
    const std::string indent(static_cast<size_t>(depth) * 2, ' ');
    out << indent;
    if (auto node = TMaybeOp<TSourceOperator>(root)) {
        out << "source " << node.Cast()->SourcePath() << "\n";
        return;
    }
    if (TMaybeOp<TOneRowOperator>(root)) {
        out << "one-row\n";
        return;
    }
    if (auto node = TMaybeOp<TFilterOperator>(root)) {
        out << "filter [JIT: AST -> IR -> LLVM]\n";
        PrintRuntimePlanNode(out, node.Cast()->Input(), depth + 1, table);
        return;
    }
    if (auto node = TMaybeOp<TProjectOperator>(root)) {
        out << "project [column mapping]\n";
        PrintRuntimePlanNode(out, node.Cast()->Input(), depth + 1, table);
        return;
    }
    if (auto node = TMaybeOp<TAggregateOperator>(root)) {
        out << "aggregate [JIT: update + finalize]\n";
        PrintRuntimePlanNode(out, node.Cast()->Input(), depth + 1, table);
        return;
    }
    if (auto node = TMaybeOp<TJoinOperator>(root)) {
        auto join = node.Cast();
        const auto buildSide = ChooseJoinBuildSide(*join, table);
        if (buildSide == EJoinBuildSide::Auto) {
            out << "join [symmetric hash, JIT probe+insert]\n";
        } else {
            out << "join [hash build " << JoinBuildSideName(buildSide)
                << ", JIT stream probe]\n";
        }
        PrintRuntimePlanNode(out, join->Left(), depth + 1, table);
        PrintRuntimePlanNode(out, join->Right(), depth + 1, table);
        return;
    }
    if (auto node = TMaybeOp<TSortOperator>(root)) {
        out << "sort [stable indices]\n";
        PrintRuntimePlanNode(out, node.Cast()->Input(), depth + 1, table);
        return;
    }
    if (auto node = TMaybeOp<TTopSortOperator>(root)) {
        out << "top-sort [bounded stable state]\n";
        PrintRuntimePlanNode(out, node.Cast()->Input(), depth + 1, table);
        return;
    }
    if (auto node = TMaybeOp<TLimitOperator>(root)) {
        out << "limit [" << node.Cast()->Limit()
            << ", offset " << node.Cast()->Offset() << "]\n";
        PrintRuntimePlanNode(out, node.Cast()->Input(), depth + 1, table);
        return;
    }
    if (auto node = TMaybeOp<TLateMaterializeOperator>(root)) {
        out << "late-materialize [" << node.Cast()->Columns().size()
            << " columns]\n";
        PrintRuntimePlanNode(out, node.Cast()->Input(), depth + 1, table);
        return;
    }
    out << "unknown\n";
}

} // namespace

void PrintRuntimePlan(
    std::ostream& out,
    const TOperatorPtr& root,
    NScheduler::EJoinTableKind table)
{
    out << "\n========== RUNTIME PLAN ==========\n";
    PrintRuntimePlanNode(out, root, 0, table);
    out << "==================================\n";
}

} // namespace NQdb
