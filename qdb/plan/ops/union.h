#pragma once

#include <qdb/plan/ops/operator.h>

#include <string>
#include <utility>
#include <vector>

namespace NQdb {

// UNION ALL: concatenates the rows of N branches, which must agree on column
// count and types. Output schema is the first branch's (its column names).
// Logical-only - the scheduler lowers it away into a plain fan-in (no task).
class TUnionAllOperator : public TOperatorBase<TUnionAllOperator, std::vector<TOperatorPtr>> {
public:
    static constexpr const char* OpId = "union-all";

    explicit TUnionAllOperator(NQumir::NAst::TTypeFactory& types, std::vector<TOperatorPtr> inputs);

    std::vector<TColumnReference> ColumnReferences() const override { return {}; }
    // Each branch defines its own schema, so parent-required names (in the first
    // branch's namespace) do not translate; keep every column the branch produces.
    std::unordered_set<std::string> RequiredColumnsForChild(
        size_t childIdx, const std::unordered_set<std::string>& needed) const override;

    const std::string ToString() const override;

    void SetInputs(std::vector<TOperatorPtr> inputs) {
        Inputs_ = std::move(inputs);
    }
};

} // namespace NQdb
