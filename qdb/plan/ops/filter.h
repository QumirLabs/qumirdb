#pragma once

#include <qdb/plan/ops/operator.h>

#include <qumir/error.h>

#include <expected>
#include <string>

namespace NQdb {

class TFilterOperator : public TOperatorBase<TFilterOperator> {
public:
    static constexpr const char* OpId = "filter";

    TFilterOperator(NQumir::NAst::TTypeFactory& types, TOperatorPtr input, NQumir::NAst::TExprPtr predicate);

    std::vector<TColumnReference> ColumnReferences() const override;
    const std::string ToString() const override;

    const NQumir::NAst::TExprPtr& Predicate() const { return Predicate_; }
    NQumir::NAst::TExprPtr& MutablePredicate() { return Predicate_; }
    std::vector<NQumir::NAst::TExprPtr*> MutableExprs() override {
        return {&Predicate_};
    }

private:
    NQumir::NAst::TExprPtr Predicate_; // parsed, unannotated
};

std::expected<TOperatorPtr, NQumir::TError>
MakeFilter(NQumir::NAst::TTypeFactory& types, TOperatorPtr input, const std::string& predicate);

} // namespace NQdb
