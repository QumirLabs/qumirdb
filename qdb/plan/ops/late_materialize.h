#pragma once

#include <qdb/plan/ops/operator.h>

#include <string>
#include <vector>

namespace NQdb {

class TSourceOperator;

struct TLateMaterializeColumn {
    std::string PhysicalName;
    std::string OutputName;
    NQumir::NAst::TTypePtr Type = nullptr;
};

class TLateMaterializeOperator final : public TOperatorBase<TLateMaterializeOperator> {
public:
    static constexpr const char* OpId = "late-materialize";

    TLateMaterializeOperator(
        NQumir::NAst::TTypeFactory& types,
        TOperatorPtr input,
        std::string locatorColumn,
        std::vector<TLateMaterializeColumn> columns);

    std::vector<TColumnReference> ColumnReferences() const override;
    std::unordered_set<std::string> RequiredColumnsForChild(
        size_t childIdx,
        const std::unordered_set<std::string>& needed) const override;

    const std::string& LocatorColumn() const { return LocatorColumn_; }
    const std::vector<TLateMaterializeColumn>& Columns() const { return Columns_; }

    const std::string ToString() const override;

private:
    std::string LocatorColumn_;
    std::vector<TLateMaterializeColumn> Columns_;
};

// The single input source; it must support physical row lookup.
TSourceOperator& ResolveLateMaterializationSource(const TLateMaterializeOperator& late);

} // namespace NQdb
