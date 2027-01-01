#pragma once

#include <qumir/parser/ast.h>

namespace NQdb {
namespace NKernel {

// Every SQL CAST is a row of one table in cast_rules.cpp. A rule only converts a plain
// (non-nullable) value; the nullability of the operand is handled around it by the rewrite
// that applies it.
//
// `from` is the operand's value type and `to` the target, planner types without nullability:
// they tell a DATE from an integer and the scale of a DECIMAL, which kernels do not see.

// The conversion of `operand`, nullptr when Qumir's own `cast` or a `cast` operator of
// qumirdb.oz performs it. Throws a TError that names the SQL types when nothing does: Qumir
// would report it only when the kernel is compiled.
NQumir::NAst::TExprPtr ApplyCastRule(
    NQumir::NAst::TTypeFactory& types,
    const NQumir::NAst::TTypePtr& from,
    const NQumir::NAst::TTypePtr& to,
    const NQumir::NAst::TExprPtr& operand,
    NQumir::TLocation loc);

} // namespace NKernel
} // namespace NQdb
