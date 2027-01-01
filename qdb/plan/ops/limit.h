#pragma once

#include <qdb/plan/ops/operator.h>

#include <cstdint>

namespace NQdb {

class TLimitOperator : public IOperator {
public:
    static constexpr const char* OpId = "limit";

    TLimitOperator(NQumir::NAst::TTypeFactory& types, TOperatorPtr input, int64_t limit);

    std::string_view RelName() const override { return OpId; }
    std::vector<TColumnReference> ColumnReferences() const override { return {}; }
    const std::string ToString() const override;

    TOperatorPtr Input() const { return Input_; }
    TOperatorPtr& MutableInput() { return Input_; }
    int64_t Limit() const { return Limit_; }

    std::span<const TOperatorPtr> Inputs() const override {
        return std::span<const TOperatorPtr>(&Input_, 1);
    }

    std::span<TOperatorPtr> MutableInputs() override {
        return std::span<TOperatorPtr>(&Input_, 1);
    }

private:
    TOperatorPtr Input_;
    int64_t Limit_ = 0;
};

// Drops the first rows of its input: OFFSET.
class TSkipOperator : public IOperator {
public:
    static constexpr const char* OpId = "skip";

    TSkipOperator(NQumir::NAst::TTypeFactory& types, TOperatorPtr input, int64_t rows);

    std::string_view RelName() const override { return OpId; }
    std::vector<TColumnReference> ColumnReferences() const override { return {}; }
    const std::string ToString() const override;

    TOperatorPtr Input() const { return Input_; }
    TOperatorPtr& MutableInput() { return Input_; }
    int64_t Rows() const { return Rows_; }

    std::span<const TOperatorPtr> Inputs() const override {
        return std::span<const TOperatorPtr>(&Input_, 1);
    }

    std::span<TOperatorPtr> MutableInputs() override {
        return std::span<TOperatorPtr>(&Input_, 1);
    }

private:
    TOperatorPtr Input_;
    int64_t Rows_ = 0;
};

} // namespace NQdb
