#pragma once

#include <qdb/kernel/annotate_type.h>
#include <qdb/plan/ops/join.h>
#include <qdb/plan/ops/operator.h>

#include <qumir/error.h>

#include <expected>
#include <optional>
#include <string>

namespace NQdb {

class THopOperator;
class TSourceOperator;

// How the rows of a plan come from streams (ITable::IsStream) and HOP windows.
enum class EWindowing {
    // A table: no stream or HOP below.
    None,
    // The rows of HOP over a table, through filters, projections and joins with a table.
    Windowed,
    // The groups of an aggregate over windowed rows, through the same operators.
    Aggregated,
    // The rows of a stream, through the same operators.
    Stream,
    // The rows of HOP over a stream, through the same operators. Told apart from
    // Stream only by HOP over it, which is refused.
    WindowedStream,
    // The windows of an aggregate over a windowed stream, through filters and projections:
    // its watermarks pass only row-by-row operators, so nothing else reads its windows.
    AggregatedStream,
};

// Sees through CTE references.
EWindowing Windowing(const TOperatorPtr& plan);

// The HOP whose windows the rows of `plan`, a windowed stream, are. Sees through CTE references.
const THopOperator& StreamHop(const TOperatorPtr& plan);

// The stream column that the event time of HOP's windows comes from.
struct TEventTime {
    const TSourceOperator* Scan = nullptr;
    // A column of Scan's table.
    std::string Column;
};

// Traces HOP's time column down through filters, plain renames and CTE references to a
// column of a stream scan (wiki Watermarks-plan, stage 6); the error says what stops it.
std::expected<TEventTime, NQumir::TError> TraceEventTime(const THopOperator& hop);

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
