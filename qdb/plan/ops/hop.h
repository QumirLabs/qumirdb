#pragma once

#include <qdb/plan/internal_names.h>
#include <qdb/plan/ops/operator.h>

#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_set>
#include <vector>

namespace NQdb {

class THopOperator : public IOperator {
public:
    static constexpr const char* OpId = "hop";

    static inline const std::string WindowStartColumn = InternalName("window_start");
    // Not an output of HOP: a projection over it computes $window_start + size
    // (BuildHop), so that nothing computes it when nothing reads it.
    static inline const std::string WindowEndColumn = InternalName("window_end");

    THopOperator(
        NQumir::NAst::TTypeFactory& types,
        TOperatorPtr input,
        const std::string& timeColumn,
        uint64_t slide,
        uint64_t size,
        std::optional<uint64_t> offset = std::nullopt);

    std::string_view RelName() const override { return OpId; }

    // Sets Type from the input's schema: the input columns plus the window
    // start. The constructor calls it, and the typing pass again once the
    // input's types are final. Column pruning then narrows the output to the
    // columns read above HOP, which may leave out the time column and the window start.
    void AnnotateType(NQumir::NAst::TTypeFactory& types);
    // The rows of a HOP task: the output columns, with their types in the lowered `input`.
    NQumir::NAst::TTypePtr TaskRowType(
        NQumir::NAst::TTypeFactory& types, const NQumir::NAst::TStructType& input) const;
    // The input columns that HOP outputs, in order; $window_start follows them when
    // OutputsWindowStart().
    std::vector<std::string> CarriedColumns() const;
    bool OutputsWindowStart() const;
    std::vector<TColumnReference> ColumnReferences() const override;
    std::unordered_set<std::string> RequiredColumnsForChild(
        size_t childIdx, const std::unordered_set<std::string>& needed) const override;
    const std::string ToString() const override;

    std::span<const TOperatorPtr> Inputs() const override {
        return std::span<const TOperatorPtr>(&Input_, 1);
    }

    std::span<TOperatorPtr> MutableInputs() override {
        return std::span<TOperatorPtr>(&Input_, 1);
    }

    TOperatorPtr Input() const { return Input_; }
    TOperatorPtr& MutableInput() { return Input_; }
    const std::string& TimeColumn() const { return TimeColumn_; }
    std::string& MutableTimeColumn() { return TimeColumn_; }
    uint64_t Slide() const { return Slide_; }
    uint64_t Size() const { return Size_; }
    std::optional<uint64_t> Offset() const { return Offset_; }

private:
    TOperatorPtr Input_;
    std::string TimeColumn_;
    uint64_t Slide_;
    uint64_t Size_;
    std::optional<uint64_t> Offset_;
};

} // namespace NQdb
