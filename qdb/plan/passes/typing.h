#pragma once

#include <qdb/kernel/annotate_type.h>
#include <qdb/plan/ops/operator.h>

namespace NQdb {

class TConstEvaluator;

// Bottom-up pass: assigns TFunctionType([required], output) to every operator.
//   Source : fun()          -> struct(all columns from schema)
//   Filter : fun(input_schema) -> input_schema
//   Project: fun(input_schema) -> struct(projection specs)
//
// ParamTypes[0] = full input schema initially; narrowed by ApplyColumnPushdown.
// The first call fixes projection output names; later calls keep them, so it is
// safe to call again after plan modifications.
void AnnotateTypes(
    NQumir::NAst::TTypeFactory& types,
    const TOperatorPtr& root,
    const NKernel::TAnnotationContext& context);

// Applies the same type rules to one node whose inputs are already typed.
void AnnotateOperatorType(
    NQumir::NAst::TTypeFactory& types,
    const TOperatorPtr& root,
    const NKernel::TAnnotationContext& context);

// `context` for expressions over the rows of `input`: it tells the columns of untyped
// NULLs (TAnnotationContext::IsNullColumn).
NKernel::TAnnotationContext InputContext(const NKernel::TAnnotationContext& context, const TOperatorPtr& input);

// Gives every branch of a UNION ALL the column names and types of the union, in the projection of
// the branch. Runs without `nullable` before conditions move into the branches, and with it on the
// final plan, as only then it is known which columns can be NULL. Returns whether a branch changed.
// Run after AnnotateTypes, then re-annotate.
bool AlignSetOpBranches(NQumir::NAst::TTypeFactory& types, const TOperatorPtr& root, bool nullable);

// Equi-join keys compare equal bytes, so INTEGER = BIGINT or DECIMAL(10,2) = DECIMAL(10,3)
// cannot share a key. Casts the narrower key of each join to the common integer or
// decimal type (an integer against a decimal counts as DECIMAL(digits,0)) in a projection below
// that side and re-points the key at the casted column. Two numbers whose common type would
// need more than 38 digits are not a key: the residual compares them. Run after AnnotateTypes,
// then re-annotate. A semi or anti join (INTERSECT, EXCEPT, IN) keeps its original output columns.
void CoerceJoinKeys(NQumir::NAst::TTypeFactory& types, TOperatorPtr& root);

// A quoted literal beside a DATE, TIMESTAMP or BOOLEAN, or cast to DATE or TIMESTAMP, becomes
// its constant (AnnotateTypes, run before, checks the text). A DATE compared with a TIMESTAMP
// is cast to one; an INTERVAL added to a DATE must fold to whole days and becomes the day count.
void CoerceStringLiterals(
    NQumir::NAst::TTypeFactory& types,
    const TOperatorPtr& root,
    const NKernel::TAnnotationContext& context,
    TConstEvaluator& evaluator);

} // namespace NQdb
