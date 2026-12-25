#pragma once

#include <algorithm>
#include <string>
#include <string_view>

namespace NQdb {

// Columns the engine makes for itself start with this byte. SQL identifiers and table
// columns cannot contain it, so an internal name never equals a user's name.
inline constexpr char InternalNameMarker = '\x01';

inline std::string InternalName(std::string_view stem) {
    return InternalNameMarker + std::string(stem);
}

// `name` as EXPLAIN and errors show it: the marker reads as '$'.
inline std::string PrintableName(std::string_view name) {
    std::string printable(name);
    std::ranges::replace(printable, InternalNameMarker, '$');
    return printable;
}

} // namespace NQdb
