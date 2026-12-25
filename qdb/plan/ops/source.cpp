#include <qdb/plan/ops/source.h>
#include <qdb/io/io.h>
#include <qdb/io/table.h>
#include <qdb/plan/ops/filter.h>
#include <qdb/plan/ops/project.h>
#include <qdb/plan/passes/unbound_vars.h>

#include <qumir/parser/type.h>

#include <functional>

namespace NQdb {

namespace {

std::string QualifiedName(const std::string& alias, std::string_view column)
{
    return alias.empty() ? std::string(column) : alias + "." + std::string(column);
}

NQumir::NAst::TTypePtr SourceOutputType(
    NQumir::NAst::TTypeFactory& types,
    const TSchema& schema,
    const std::string& alias,
    bool emitRowId)
{
    using namespace NQumir::NAst;
    std::vector<std::pair<std::string, TTypePtr>> fields;
    const auto& columns = schema.Columns;
    fields.reserve(columns.size() + (emitRowId ? 1 : 0));
    for (const auto& col : columns) {
        fields.emplace_back(QualifiedName(alias, col.Name), col.Type);
    }
    if (emitRowId) {
        fields.emplace_back(QualifiedName(alias, InternalRowIdColumnName), types.MakeInteger(TIntegerType::U64));
    }
    return types.MakeStruct(std::move(fields));
}

} // namespace

NQumir::NAst::TTypePtr StructTypeFromSchema(NQumir::NAst::TTypeFactory& types, const TSchema& schema) {
    std::vector<std::pair<std::string, NQumir::NAst::TTypePtr>> fields;
    fields.reserve(schema.Columns.size());
    for (const auto& col : schema.Columns) {
        fields.emplace_back(std::string(col.Name), col.Type);
    }
    return types.MakeStruct(std::move(fields));
}

TSourceOperator::TSourceOperator(NQumir::NAst::TTypeFactory& types, std::shared_ptr<const ITable> table, std::string path)
    : Table_(std::move(table))
    , TableSchema_(Table_->Schema(types))
    , SourcePath_(std::move(path))
{
    Type = types.MakeFunction(
        std::vector<NQumir::NAst::TTypePtr>{},
        StructTypeFromSchema(types, TableSchema_));
}

void TSourceOperator::SetAlias(NQumir::NAst::TTypeFactory& types, std::string alias) {
    Alias_ = std::move(alias);
    if (auto* fun = static_cast<const NQumir::NAst::TFunctionType*>(Type)) {
        Type = types.MakeFunction(
            std::vector(fun->ParamTypes), SourceOutputType(types, TableSchema_, Alias_, EmitRowId_));
    }
}

void TSourceOperator::EnableRowId(NQumir::NAst::TTypeFactory& types) {
    EmitRowId_ = true;
    if (auto* fun = static_cast<const NQumir::NAst::TFunctionType*>(Type)) {
        Type = types.MakeFunction(
            std::vector(fun->ParamTypes), SourceOutputType(types, TableSchema_, Alias_, true));
    }
}

std::string TSourceOperator::OutputColumnName(std::string_view column) const {
    return QualifiedName(Alias_, column);
}

std::string TSourceOperator::RowIdColumn() const {
    return OutputColumnName(InternalRowIdColumnName);
}

void TSourceOperator::RestrictColumns(const std::unordered_set<std::string>& names) {
    RestrictedColumns_ = std::vector<std::string>(names.begin(), names.end());
    std::sort(RestrictedColumns_->begin(), RestrictedColumns_->end());
}

std::optional<std::vector<std::string>> TSourceOperator::RestrictedColumns() const {
    return RestrictedColumns_;
}

const std::string TSourceOperator::ToString() const {
    return "(rel source)";
}

} // namespace NQdb
