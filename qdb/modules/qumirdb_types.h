#pragma once

#include <cstdint>
#include <type_traits>

namespace NQdb {

struct TStringView {
    uint8_t* Data = nullptr;
    int64_t Size = 0;
};

struct TOwnedString {
    uint8_t* Data = nullptr;
    int64_t Size = 0;
};

static_assert(std::is_trivially_copyable_v<TStringView>);
static_assert(std::is_standard_layout_v<TStringView>);

static_assert(std::is_trivially_copyable_v<TOwnedString>);
static_assert(std::is_standard_layout_v<TOwnedString>);

} // namespace NQdb
