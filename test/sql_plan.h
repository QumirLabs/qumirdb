#pragma once

#include "expected_result.h"
#include "test_types.h"

#include <qdb/io/rowset.h>
#include <qdb/plan/build.h>
#include <qdb/plan/ops/source.h>
#include <qdb/plan/passes/const_fold.h>
#include <qdb/sql/lexer.h>
#include <qdb/sql/parser.h>

#include <expected>
#include <sstream>
#include <stdexcept>
#include <utility>
#include <string>
#include <string_view>

namespace NQdb {

// The logical plan of `sql`, built by the SQL front end without any plan pass.
inline std::expected<TOperatorPtr, NQumir::TError> TryBuildSqlPlan(
    std::string_view sql, const TTableSourceFactory& sources)
{
    std::istringstream input{std::string(sql)};
    NSql::TTokenStream tokens(input);
    NSql::TParser parser(TestTypes(), TestMaxNesting);
    auto parsed = parser.Parse(tokens);
    if (!parsed) {
        return std::unexpected(parsed.error());
    }
    const auto annotation = TestAnnotation();
    TConstFolder folder(TestTypes(), annotation);
    return BuildPlan(TestTypes(), annotation, folder, *parsed, sources);
}

// Every table of `sql` is `source`.
inline std::expected<TOperatorPtr, NQumir::TError> TryBuildSqlPlan(std::string_view sql, ITable& source)
{
    return TryBuildSqlPlan(sql, [&](NQumir::NAst::TTypeFactory& types, std::string_view table)
        -> std::expected<TOperatorPtr, NQumir::TError>
    {
        return NQumir::MakeIntrusive<TSourceOperator>(types, Borrow(source), std::string(table));
    });
}

// The tables of `sql` by name, in a map of ITable pointers.
template <class TTables>
    requires requires(const TTables& tables) { tables.find(std::string()); }
std::expected<TOperatorPtr, NQumir::TError> TryBuildSqlPlan(std::string_view sql, const TTables& tables)
{
    return TryBuildSqlPlan(sql, [&](NQumir::NAst::TTypeFactory& types, std::string_view table)
        -> std::expected<TOperatorPtr, NQumir::TError>
    {
        auto it = tables.find(std::string(table));
        if (it == tables.end()) {
            return std::unexpected(NQumir::TError("unknown table: " + std::string(table)));
        }
        return NQumir::MakeIntrusive<TSourceOperator>(types, Borrow(*it->second), std::string(table));
    });
}

// The same, and a failure throws.
template <class TSources>
TOperatorPtr BuildSqlPlan(std::string_view sql, TSources&& sources)
{
    return Unwrap(TryBuildSqlPlan(sql, std::forward<TSources>(sources)));
}

} // namespace NQdb
