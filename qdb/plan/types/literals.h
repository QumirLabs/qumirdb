#pragma once

#include <qumir/location.h>
#include <qumir/parser/ast.h>
#include <qumir/parser/type_factory.h>

#include <cstdint>
#include <expected>
#include <string>
#include <string_view>

// SQL literals of the qdb types (date.h). Parsing their text is compiler work on the
// runtime's parsers, so these stay in qumirdb, out of the runtime-free qumirdb_data.

namespace NQdb {

// A DATE constant: its day count, typed DATE.
NQumir::NAst::TExprPtr MakeDateLiteral(NQumir::NAst::TTypeFactory& types, NQumir::TLocation loc, int32_t days);

// A TIMESTAMP or INTERVAL constant: its microseconds, typed TIMESTAMP or INTERVAL.
NQumir::NAst::TExprPtr MakeTimestampLiteral(NQumir::NAst::TTypeFactory& types, NQumir::TLocation loc, int64_t micros);
NQumir::NAst::TExprPtr MakeIntervalLiteral(NQumir::NAst::TTypeFactory& types, NQumir::TLocation loc, int64_t micros);

// The microseconds of a timestamp string (qdb_try_parse_timestamp), or the error.
std::expected<int64_t, std::string> ParseTimestamp(std::string_view text);

// The TIMESTAMP constant of a timestamp string, or the error.
std::expected<NQumir::NAst::TExprPtr, std::string> ParseTimestampLiteral(
    NQumir::NAst::TTypeFactory& types, NQumir::TLocation loc, std::string_view text);

// The DATE constant of a date string, or the error PostgreSQL reports for an invalid one.
std::expected<NQumir::NAst::TExprPtr, std::string> ParseDateLiteral(
    NQumir::NAst::TTypeFactory& types, NQumir::TLocation loc, std::string_view text);

// The BOOLEAN constant of a string as PostgreSQL's boolin reads it, or its error for
// other text.
std::expected<NQumir::NAst::TExprPtr, std::string> ParseBoolLiteral(
    NQumir::NAst::TTypeFactory& types, NQumir::TLocation loc, std::string_view text);

// The literal the parser writes for a quoted string, else null; a CAST to VARCHAR is typed
// and stays one. PostgreSQL types such a literal by the operand it meets.
const NQumir::NAst::TStringLiteralExpr* QuotedLiteral(const NQumir::NAst::TExprPtr& expr);

} // namespace NQdb
