#include <qdb/plan/ops/hop.h>

#include <qdb/plan/types/nullable.h>

#include <qumir/parser/type.h>

#include <stdexcept>
#include <utility>

namespace NQdb {

using namespace NQumir::NAst;

THopOperator::THopOperator(
    TTypeFactory& types,
    TOperatorPtr input,
    const std::string& timeColumn,
    uint64_t slide,
    uint64_t size,
    std::optional<uint64_t> offset)
    : Input_(std::move(input))
    , TimeColumn_(timeColumn)
    , Slide_(slide)
    , Size_(size)
    , Offset_(offset)
{
    AnnotateType(types);
}

namespace {

// The input fields, then $window_start of the type of the time.
std::vector<std::pair<std::string, TTypePtr>> WindowStartFields(const TStructType& input, const std::string& time) {
    auto timeType = FieldType(&input, time);
    if (!timeType) {
        // The builder checks the column; a miss here is a bug.
        throw std::logic_error("hop: no time column " + time + " in the input");
    }
    // Rows with a NULL time are dropped, so the window bounds are never NULL.
    auto fields = input.Fields;
    fields.emplace_back(std::string(THopOperator::WindowStartColumn), UnwrapNullableType(timeType));
    return fields;
}

} // namespace

void THopOperator::AnnotateType(TTypeFactory& types) {
    auto inputSchema = Input_->OutputColumns();
    auto fields = WindowStartFields(*inputSchema, TimeColumn_);
    fields.emplace_back(std::string(WindowEndColumn), fields.back().second);

    Type = types.MakeFunction(
        std::vector<TTypePtr>{inputSchema},
        types.MakeStruct(std::move(fields)));
}

TTypePtr THopOperator::TaskRowType(TTypeFactory& types, const TStructType& input) const {
    return types.MakeStruct(WindowStartFields(input, TimeColumn_));
}

std::vector<TColumnReference> THopOperator::ColumnReferences() const {
    return {{.Name = TimeColumn_}};
}

std::unordered_set<std::string> THopOperator::RequiredColumnsForChild(
    size_t /*childIdx*/, const std::unordered_set<std::string>& needed) const
{
    auto inputSchema = Input_->OutputColumns();
    std::unordered_set<std::string> required;
    for (const auto& [name, _] : inputSchema->Fields) {
        if (needed.contains(name)) {
            required.insert(name);
        }
    }
    required.insert(TimeColumn_);
    return required;
}

const std::string THopOperator::ToString() const {
    std::string s = "(rel hop " + Input_->ToString() + " " + TimeColumn_ + " " +
        std::to_string(Slide_) + " " + std::to_string(Size_);
    if (Offset_) {
        s += " " + std::to_string(*Offset_);
    }
    return s + ")";
}

} // namespace NQdb
