#pragma once

#include <qdb/plan/ops/operator.h>
#include <qdb/plan/passes/join_order.h>
#include <qdb/plan/passes/late_materialization.h>
#include <qdb/plan/passes/typing.h>
#include <qdb/utils/nesting.h>

#include <iosfwd>
#include <memory>

namespace NQdb {

class TExternalCatalogSnapshot;

struct TPlanPassDiagnostics {
    TJoinReorderDiagnostics JoinReorder;
    TLateMaterializationDiagnostics LateMaterialization;
};

struct TPlanPassOptions {
    bool EnableCbo = true;
    bool EnableRuntimeFilters = true;
    // Measurement switch; see AttachRuntimeFilters.
    bool ForceRuntimeFilters = false;
    TLateMaterializationSettings LateMaterialization;
    TPlanPassDiagnostics* Diagnostics = nullptr;
    // The query's context (MakeAnnotationContext); required.
    NKernel::TAnnotationContext Annotation;
    // The query's folder, the one of BuildPlan, so that a query folds each constant once.
    // Unset, as for a plan built without BuildPlan, the passes make their own.
    TConstFolder* Folder = nullptr;
    // When set, the plan is dumped here after each pass (debugging).
    std::ostream* DumpPasses = nullptr;
    // sql:max_nesting: TQueryCompiler gives it to the parser and the annotation context.
    size_t MaxNesting = DefaultMaxNesting;
};

void ApplyPlanPasses(NQumir::NAst::TTypeFactory& types, TOperatorPtr& plan, TPlanPassOptions options);

} // namespace NQdb
