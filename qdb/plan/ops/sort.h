#pragma once

#include <qdb/plan/ops/operator.h>
#include <qdb/plan/ops/sort_key.h>

#include <string>
#include <vector>

namespace NQdb {

class TSortOperator : public TOperatorBase<TSortOperator> {
public:
    static constexpr const char* OpId = "sort";

    TSortOperator(NQumir::NAst::TTypeFactory& types, TOperatorPtr input, std::vector<TSortKey> keys);

    std::vector<TColumnReference> ColumnReferences() const override;
    const std::string ToString() const override;

    const std::vector<TSortKey>& Keys() const { return Keys_; }
    std::vector<TSortKey>& MutableKeys() { return Keys_; }

private:
    std::vector<TSortKey> Keys_;
};

class TTopSortOperator : public TOperatorBase<TTopSortOperator> {
public:
    static constexpr const char* OpId = "top-sort";

    TTopSortOperator(NQumir::NAst::TTypeFactory& types, TOperatorPtr input, std::vector<TSortKey> keys, int64_t limit);

    std::vector<TColumnReference> ColumnReferences() const override;
    const std::string ToString() const override;

    const std::vector<TSortKey>& Keys() const { return Keys_; }
    std::vector<TSortKey>& MutableKeys() { return Keys_; }
    int64_t Limit() const { return Limit_; }

private:
    std::vector<TSortKey> Keys_;
    int64_t Limit_ = 0;
};

std::string_view SortDirectionName(ESortDirection direction);
std::string_view SortNullsName(ESortNulls nulls);

} // namespace NQdb
