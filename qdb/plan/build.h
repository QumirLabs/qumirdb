#pragma once

#include <qdb/kernel/annotate_type.h>
#include <qdb/plan/ops/operator.h>
#include <qdb/sql/ast.h>

#include <qumir/error.h>

#include <expected>
#include <functional>
#include <string_view>

namespace NQdb {

class TConstFolder;

// Makes the source operator of a table in the query's type factory.
using TTableSourceFactory = std::function<std::expected<TOperatorPtr, NQumir::TError>(
    NQumir::NAst::TTypeFactory& types, std::string_view table)>;

// Builds a typed logical plan from a parsed SQL query. SQL names are bound while
// the plan is built: every expression references columns by physical name. The
// plan shares expression nodes with `query` and binds them in place, so a query
// is built once. `folder` is the query's (TConstFolder), for ApplyPlanPasses to share.
std::expected<TOperatorPtr, NQumir::TError> BuildPlan(
    NQumir::NAst::TTypeFactory& types,
    const NKernel::TAnnotationContext& annotation,
    TConstFolder& folder,
    const NQdb::NSql::TSqlNodePtr& query,
    const TTableSourceFactory& sources);

} // namespace NQdb
