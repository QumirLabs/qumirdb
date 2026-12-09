#include <qdb/plan/types/date.h>

#include <qdb/modules/qumirdb_runtime.h>

namespace NQdb {

NQumir::NAst::TExprPtr MakeDateLiteral(NQumir::NAst::TTypeFactory& types, NQumir::TLocation loc, int32_t days) {
    auto literal = NQumir::MakeIntrusive<NQumir::NAst::TNumberExpr>(loc, static_cast<int64_t>(days), types);
    literal->Type = MakeDateType(types);
    return literal;
}

std::expected<NQumir::NAst::TExprPtr, std::string> ParseDateLiteral(
    NQumir::NAst::TTypeFactory& types, NQumir::TLocation loc, std::string_view text)
{
    int32_t days = 0;
    const qdb_string_view view{reinterpret_cast<const uint8_t*>(text.data()), static_cast<int64_t>(text.size())};
    if (!qdb_try_parse_date(view, &days)) {
        return std::unexpected("invalid input syntax for type date: \"" + std::string(text) + "\"");
    }
    return MakeDateLiteral(types, loc, days);
}

} // namespace NQdb
