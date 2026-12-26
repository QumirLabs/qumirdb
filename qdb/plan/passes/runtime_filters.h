#pragma once

#include <qdb/plan/ops/operator.h>

#include <cstddef>
#include <cstdint>
#include <string>
#include <unordered_map>
#include <vector>

namespace NQdb {

class TCteRef;
class TJoinOperator;
class TSourceOperator;

// Share nextId across plan roots to keep filter ids unique.
// Select each join's filter and consumer placement together. `force` bypasses
// cost and size estimates for measurements while retaining join semantic rules
// and placing the consumer at the deepest safe boundary.
void AttachRuntimeFilters(
    const TOperatorPtr& root, uint32_t& nextId, bool force = false);

// Place consumers for hand-written or parsed emit-filter plans that do not
// already carry a use-filter annotation. Idempotent during lowering.
void PlaceRuntimeFilterConsumers(const TOperatorPtr& root);

// The share of the rows of `input` that a filter the join publishes into it lets
// through: the others skip the join's work without an enclosing join's filter.
// The join's filter is decided later, so its estimate stands for it.
double OwnFilterPassFraction(const TJoinOperator& join, const TOperatorPtr& input);

// A runtime filter inside an inlined CTE reference: the share of rows it keeps
// by the key NDVs and the operators of the definition's plan it tests.
struct TRuntimeFilterReach {
    double PassFraction = 1.0;
    std::vector<TOperatorPtr> Targets;
};

using TReferenceRuntimeFilters =
    std::unordered_map<const TCteRef*, std::vector<TRuntimeFilterReach>>;

// For each CTE reference in `root`, the runtime filters that AttachRuntimeFilters
// would place inside it, had it been inlined: the targets that a join of `root`
// chooses there and those that the copy's own joins chain from them. A reference
// inside the definition is a target, not entered. Run before ApplyCteReuse;
// filters without an NDV estimate are left out.
TReferenceRuntimeFilters InlinedReferenceRuntimeFilters(const TOperatorPtr& root);

// A file column of a source whose values a runtime filter's probe key Key carries.
struct TRuntimeFilterScanKey {
    const TSourceOperator* Source = nullptr;
    size_t Key = 0;
    std::string Column;
};

// The source columns of the probe keys of a filter used at `consumer`, at the
// deepest consumer placement: the scans that may skip rows the filter rejects.
std::vector<TRuntimeFilterScanKey> RuntimeFilterScanKeys(
    const TOperatorPtr& consumer, const std::vector<std::string>& probeKeys);

} // namespace NQdb
