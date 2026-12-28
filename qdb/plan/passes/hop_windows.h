#pragma once

#include <qdb/kernel/annotate_type.h>
#include <qdb/plan/ops/join.h>
#include <qdb/plan/ops/operator.h>

#include <qumir/error.h>

#include <expected>
#include <optional>
#include <string>

namespace NQdb {

// The stream property of `plan`, from those of its inputs and of the CTE definitions it
// references: set in the plan (IOperator::Stream) by the first call, read by the next.
const TStreamProperty& Windowing(const TOperatorPtr& plan);

// $window_end over $window_start, as the projection over the HOP that `plan` reads
// computes it (BuildHop); null without HOP. Does not see through CTE references.
NQumir::NAst::TExprPtr WindowEnd(const TOperatorPtr& plan);

// The input that `join` builds whatever the statistics say when the other one is
// a stream, which never ends; nullopt without a stream.
std::optional<EJoinFilterSide> StreamJoinBuildSide(const TJoinOperator& join);

// Makes an aggregate over windowed rows group by $window_start first and retypes the
// plan; refuses the joins that would give a row two windows or none, or wait for a
// stream to end (wiki HOP-windows). Over a stream it allows only an aggregate over HOP
// whose time traces to the stream, and only filters and projections above it.
std::expected<void, NQumir::TError> GroupByHopWindows(
    NQumir::NAst::TTypeFactory& types,
    TOperatorPtr& plan,
    const NKernel::TAnnotationContext& context);

} // namespace NQdb
