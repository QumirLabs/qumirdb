#pragma once

#include <qdb/plan/ops/operator.h>

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace NQdb {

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
