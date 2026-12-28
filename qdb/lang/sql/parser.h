#pragma once

#include "lexer.h"
#include "ast.h"

#include <expected>
#include <vector>

#include <qdb/utils/nesting.h>

#include <qumir/error.h>

namespace NQdb {
namespace NSql {

class TParser {
public:
    TParser(NQumir::NAst::TTypeFactory& types, size_t maxNesting)
        : Types_(types)
        , MaxNesting_(maxNesting)
    { }

    std::expected<TSqlNodePtr, NQumir::TError> Parse(TTokenStream& stream);
    std::expected<std::vector<TSqlNodePtr>, NQumir::TError> ParseAll(
        TTokenStream& stream);

private:
    NQumir::NAst::TTypeFactory& Types_;
    size_t MaxNesting_;
};

} // namespace NSql
} // namespace NQdb
