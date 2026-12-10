#pragma once

#include <qdb/kernel/annotate_type.h>
#include <qdb/plan/ops/operator.h>

namespace NQdb {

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

// Inserts cast projections on UNION ALL branches so every branch produces the unified
// column layout. Run after AnnotateTypes (needs the union's unified output type), then
// re-annotate.
void CoerceSetOpBranches(
    NQumir::NAst::TTypeFactory& types,
    const TOperatorPtr& root,
    const NKernel::TAnnotationContext& context);

// Equi-join keys compare equal bytes, so INTEGER = BIGINT or DECIMAL(10,2) = DECIMAL(10,3)
// cannot share a key. Casts the narrower key of each join to the common integer or
// decimal type (an integer against a decimal counts as DECIMAL(digits,0)) in a projection below
// that side and re-points the key at the casted column. Run after AnnotateTypes, then
// re-annotate. A semi or anti join (INTERSECT, EXCEPT, IN) keeps its original output columns.
void CoerceJoinKeys(NQumir::NAst::TTypeFactory& types, TOperatorPtr& root);

// Whether `expr`, of `type` over the rows of `input`, holds a day count: a DATE, or an
// INTEGER computed by a cast to TIMESTAMP, which only that cast tells apart (#958).
bool HoldsDayCount(
    const NQumir::NAst::TTypePtr& type, const NQumir::NAst::TExprPtr& expr, const TOperatorPtr& input);

// PostgreSQL gives a quoted literal the type of the operand it is compared with; the parser
// types it VARCHAR. A string literal compared with a DATE or a BOOLEAN, an IN-list item of
// one, or a string literal cast to DATE becomes its constant, so estimates and kernels see
// a constant, not a string parsed per row. Run after AnnotateTypes, which reports invalid
// text, as PostgreSQL does.
void CoerceStringLiterals(
    NQumir::NAst::TTypeFactory& types,
    const TOperatorPtr& root,
    const NKernel::TAnnotationContext& context);

} // namespace NQdb
