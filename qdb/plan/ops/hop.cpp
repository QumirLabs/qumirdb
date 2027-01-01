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
    : TOperatorBase({std::move(input)})
    , TimeColumn_(timeColumn)
    , Slide_(slide)
    , Size_(size)
    , Offset_(offset)
{
    AnnotateType(types);
}

void THopOperator::AnnotateType(TTypeFactory& types) {
    auto inputSchema = Input()->OutputColumns();
    auto timeType = FieldType(inputSchema, TimeColumn_);
    if (!timeType) {
        // The builder checks the column; a miss here is a bug.
        throw std::logic_error("hop: no time column " + TimeColumn_ + " in the input");
    }

    // Rows with a NULL time are dropped, so the window start is never NULL.
    auto fields = inputSchema->Fields;
    fields.emplace_back(WindowStartColumn, UnwrapNullableType(timeType));

    Type = types.MakeFunction(
        std::vector<TTypePtr>{inputSchema},
        types.MakeStruct(std::move(fields)));
}

TTypePtr THopOperator::TaskRowType(TTypeFactory& types, const TStructType& input) const {
    auto fields = OutputColumns()->Fields;
    for (auto& [name, type] : fields) {
        if (name == WindowStartColumn) {
            continue;
        }
        type = FieldType(&input, name);
        if (!type) {
            // A pipeline below HOP keeps the columns HOP outputs; a miss here is a bug.
            throw std::logic_error("hop: no column " + name + " in the lowered input");
        }
    }
    return types.MakeStruct(std::move(fields));
}

std::vector<std::string> THopOperator::CarriedColumns() const {
    std::vector<std::string> carried;
    for (const auto& [name, _] : OutputColumns()->Fields) {
        if (name != WindowStartColumn) {
            carried.push_back(name);
        }
    }
    return carried;
}

bool THopOperator::OutputsWindowStart() const {
    const auto& fields = OutputColumns()->Fields;
    return !fields.empty() && fields.back().first == WindowStartColumn;
}

std::vector<TColumnReference> THopOperator::ColumnReferences() const {
    return {{.Name = TimeColumn_}};
}

std::unordered_set<std::string> THopOperator::RequiredColumnsForChild(
    size_t /*childIdx*/, const std::unordered_set<std::string>& needed) const
{
    auto inputSchema = Input()->OutputColumns();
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
    std::string s = "(rel hop " + Input()->ToString() + " " + TimeColumn_ + " " +
        std::to_string(Slide_) + " " + std::to_string(Size_);
    if (Offset_) {
        s += " " + std::to_string(*Offset_);
    }
    return s + ")";
}

} // namespace NQdb
