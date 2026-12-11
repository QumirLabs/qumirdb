#pragma once

#include <cstddef>
#include <string>

namespace NQdb {

// Passes recurse once per tree level, so the depth of a query tree is bounded (sql:max_nesting)
// to keep hostile input from overflowing the stack (an ASan frame is the largest).
#ifdef __APPLE__
// qdbd compiles on a 512 KB secondary thread here: every construct gets the error at 96, a chain
// of heavy CTEs overflows it at 112; 64 keeps a margin of 1.5.
inline constexpr size_t DefaultMaxNesting = 64;
#else
inline constexpr size_t DefaultMaxNesting = 256;
#endif

inline std::string NestingTooDeepMessage(size_t limit)
{
    return "query nesting is too deep (limit " + std::to_string(limit) + ")";
}

} // namespace NQdb
