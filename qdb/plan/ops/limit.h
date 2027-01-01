#pragma once

#include <qdb/plan/ops/operator.h>

#include <cstdint>

namespace NQdb {

class TLimitOperator : public TOperatorBase<TLimitOperator> {
public:
    static constexpr const char* OpId = "limit";

    TLimitOperator(NQumir::NAst::TTypeFactory& types, TOperatorPtr input, int64_t limit);

    std::vector<TColumnReference> ColumnReferences() const override { return {}; }
    const std::string ToString() const override;

    int64_t Limit() const { return Limit_; }

private:
    int64_t Limit_ = 0;
};

// Drops the first rows of its input: OFFSET.
class TSkipOperator : public TOperatorBase<TSkipOperator> {
public:
    static constexpr const char* OpId = "skip";

    TSkipOperator(NQumir::NAst::TTypeFactory& types, TOperatorPtr input, int64_t rows);

    std::vector<TColumnReference> ColumnReferences() const override { return {}; }
    const std::string ToString() const override;

    int64_t Rows() const { return Rows_; }

private:
    int64_t Rows_ = 0;
};

} // namespace NQdb
