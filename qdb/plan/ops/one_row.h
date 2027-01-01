#pragma once

#include <qdb/plan/ops/operator.h>

namespace NQdb {

// The relation of one row and no columns: the input of a SELECT without FROM.
class TOneRowOperator : public TOperatorBase<TOneRowOperator, std::array<TOperatorPtr, 0>> {
public:
    static constexpr const char* OpId = "one-row";

    TOneRowOperator(NQumir::NAst::TTypeFactory& types);

    std::vector<TColumnReference> ColumnReferences() const override { return {}; }
    const std::string ToString() const override;
};

} // namespace NQdb
