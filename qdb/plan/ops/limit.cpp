#include <qdb/plan/ops/limit.h>

#include <qumir/parser/type.h>

#include <memory>
#include <utility>

namespace NQdb {

using namespace NQumir::NAst;

TLimitOperator::TLimitOperator(NQumir::NAst::TTypeFactory& types, TOperatorPtr input, int64_t limit)
    : TOperatorBase({std::move(input)})
    , Limit_(limit)
{
    auto inputSchema = Input()->OutputColumns();
    Type = types.MakeFunction(
        std::vector<TTypePtr>{inputSchema},
        inputSchema);
}

const std::string TLimitOperator::ToString() const {
    return "(rel limit " + Input()->ToString() + " " + std::to_string(Limit_) + ")";
}

TSkipOperator::TSkipOperator(NQumir::NAst::TTypeFactory& types, TOperatorPtr input, int64_t rows)
    : TOperatorBase({std::move(input)})
    , Rows_(rows)
{
    auto inputSchema = Input()->OutputColumns();
    Type = types.MakeFunction(
        std::vector<TTypePtr>{inputSchema},
        inputSchema);
}

const std::string TSkipOperator::ToString() const {
    return "(rel skip " + Input()->ToString() + " " + std::to_string(Rows_) + ")";
}

} // namespace NQdb
