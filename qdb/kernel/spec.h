#pragma once

#include <qdb/kernel/annotate_type.h>
#include <qdb/plan/ops/aggregate.h>
#include <qdb/plan/ops/join.h>
#include <qdb/plan/ops/sort.h>

#include <qumir/parser/ast.h>
#include <qumir/parser/type.h>

#include <array>
#include <cstddef>
#include <iosfwd>
#include <string>
#include <vector>

namespace NQdb {
class TRuntimeContext;
namespace NKernel {

struct TAnnotationContext;

enum class EOperatorKernelKind {
    NonCompute,
    UnaryStreaming,
    UnaryBlocking,
    Binary,
};

struct TKernelColumnRef {
    std::string Name;
    int32_t Index = -1;
    NQumir::NAst::TTypePtr Type = nullptr;
};

struct TKernelKeySpec {
    std::string Name;
    std::vector<TKernelColumnRef> Columns;
};

struct TKernelEntrypointSpec {
    std::string Name;
    std::string Abi;
};

struct TKernelAggregateSpec {
    std::string Name;
    std::string Func;
    bool HasArg = false;
    TKernelColumnRef Arg;
    NQumir::NAst::TExprPtr ArgExpr;
    bool EmptyIsZero = false;
};

struct TKernelSortKeySpec {
    TKernelColumnRef Column;
    ESortDirection Direction = ESortDirection::Asc;
    ESortNulls Nulls = ESortNulls::Default;
};

struct TKernelJoinKeySpec {
    TKernelColumnRef Left;
    TKernelColumnRef Right;
    bool NullsEqual = false;
};

struct TOperatorKernelSpec {
    EOperatorKernelKind Kind = EOperatorKernelKind::NonCompute;
    std::string OperatorName;
    std::vector<NQumir::NAst::TTypePtr> InputSchemas;
    NQumir::NAst::TTypePtr OutputSchema = nullptr;
    std::vector<TKernelColumnRef> ReferencedColumns;
    std::vector<NQumir::NAst::TExprPtr> Expressions;
    std::vector<TKernelKeySpec> Keys;
    std::vector<TKernelAggregateSpec> Aggregates;
    std::vector<TKernelSortKeySpec> SortKeys;
    std::vector<TKernelJoinKeySpec> JoinKeys;
    EJoinType JoinType = EJoinType::Inner;
    std::vector<TKernelEntrypointSpec> Entrypoints;
    std::vector<std::string> SourceModules;
    // The dictionary tables that Expressions of a filter or project read.
    std::vector<TDictTable> DictTables;

    // Per input, indexed like InputSchemas. Set by the caller (plan_lowerer.cpp)
    // for an input that comes straight from a hash shuffle keyed on the same
    // columns: the generated code reads batch.Hash[i] instead of rh_hash(key).
    std::array<bool, 2> HasPrecomputedHash{};

    // Groups that exist over an empty input, created by the generated init without
    // consuming a row or updating reducers. Each entry is the value of the leading
    // integer key column; the other key columns are NULL. A SQL global aggregate seeds
    // its constant marker (1); a grouping-sets aggregate seeds its empty sets.
    std::vector<int64_t> EmptyInputGroups;

    // An aggregate's kernels also serve the row layout of its table
    // (kernel/aggregation/aggregation_rows.oz) when it can have one; without
    // it, the table is always swiss.
    bool AggregateRowLayout = false;
};

std::string_view KernelKindName(EOperatorKernelKind kind);

// Expressions are the expanded conjuncts of `predicate`, in order: a row passes when
// every one is TRUE.
TOperatorKernelSpec BuildFilterKernelSpec(
    NQumir::NAst::TTypeFactory& types,
    const NKernel::TAnnotationContext& annotation,
    const NQumir::NAst::TStructType& inputType,
    const NQumir::NAst::TExprPtr& predicate,
    TRuntimeContext* runtimeContext = nullptr);

TOperatorKernelSpec BuildProjectKernelSpec(
    NQumir::NAst::TTypeFactory& types,
    const NKernel::TAnnotationContext& annotation,
    const NQumir::NAst::TStructType& inputType,
    const std::vector<NQumir::NAst::TExprPtr>& computedExprs,
    const std::vector<NQumir::NAst::TTypePtr>& computedTypes,
    TRuntimeContext* runtimeContext = nullptr);

TOperatorKernelSpec BuildAggregateKernelSpec(
    NQumir::NAst::TTypeFactory& types,
    const NKernel::TAnnotationContext& annotation,
    const NQumir::NAst::TStructType& inputType,
    const std::vector<std::string>& groupKeys,
    const std::vector<TAggregateSpec>& aggs,
    std::vector<int64_t> emptyInputGroups = {});

TOperatorKernelSpec BuildSortKernelSpec(
    NQumir::NAst::TTypeFactory& types,
    const NQumir::NAst::TStructType& inputType,
    const std::vector<TSortKey>& keys,
    std::string operatorName = "sort");

TOperatorKernelSpec BuildJoinKernelSpec(
    NQumir::NAst::TTypeFactory& types,
    const NQumir::NAst::TStructType& leftType,
    const NQumir::NAst::TStructType& rightType,
    const std::vector<TJoinKey>& keys,
    EJoinType type,
    const NQumir::NAst::TExprPtr& residualPredicate = nullptr);

// A keyless (nested-loop) join. The residual decides matches, so it is given
// only to joins other than Inner, whose residual is a filter over the product.
TOperatorKernelSpec BuildCrossJoinKernelSpec(
    NQumir::NAst::TTypeFactory& types,
    const NQumir::NAst::TStructType& leftType,
    const NQumir::NAst::TStructType& rightType,
    EJoinType type = EJoinType::Inner,
    const NQumir::NAst::TExprPtr& residualPredicate = nullptr);

void PrintKernelSpec(std::ostream& out, const TOperatorKernelSpec& spec);

} // namespace NKernel
} // namespace NQdb
