#pragma once

#include <qumir/parser/ast.h>

namespace NQdb {
namespace NKernel {

// SQL CASTs that neither Qumir nor a `cast` operator of qumirdb.oz converts (integer ->
// VARCHAR, VARCHAR -> DATE, number <-> DECIMAL, ...) are rows of one table in cast_rules.cpp. A
// rule only converts a plain (non-nullable) value; the nullability of the operand is
// handled around it by the rewrite that applies it.
//
// `from` is the operand's value type and `to` the target, planner types without nullability:
// they tell a DATE from an integer and the scale of a DECIMAL, which kernels do not see.

// The conversion of `operand` when a rule covers the cast, else nullptr: Qumir's own `cast`
// or a `cast` operator of qumirdb.oz applies then. Throws a TError naming the SQL types for a
// cast that nothing implements, which Qumir would report only when the kernel is compiled,
// and for a DECIMAL conversion a rule covers but cannot perform (a scale down, an integer
// width that is not a SQL type).
NQumir::NAst::TExprPtr ApplyCastRule(
    NQumir::NAst::TTypeFactory& types,
    const NQumir::NAst::TTypePtr& from,
    const NQumir::NAst::TTypePtr& to,
    const NQumir::NAst::TExprPtr& operand,
    NQumir::TLocation loc);

} // namespace NKernel
} // namespace NQdb
