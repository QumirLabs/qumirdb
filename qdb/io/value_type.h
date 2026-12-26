#pragma once

#include <cstdint>

namespace NQdb {

enum class EValueKind : uint8_t {
    Signed,
    Unsigned,
    Float,
    // Bit-packed.
    Bool,
    String,
    // A day count since 1970-01-01.
    Date,
    // An unscaled signed integer.
    Decimal,
    // An int32 code into the column's TStringDictionary.
    DictString,
    // An int64 of microseconds since 1970-01-01T00:00:00Z.
    Timestamp,
    // An exact duration, an int64 of microseconds.
    Interval,
};

// How host code on a task reads the values of a column. It is computed from
// the column type before execution, so tasks never read AST types.
struct TValueType {
    EValueKind Kind = EValueKind::Signed;
    // Bytes of one value; 0 for Bool and String.
    int32_t Width = 0;
    // Digits after the point of a Decimal.
    int32_t Scale = 0;
    bool Nullable = false;

    void Fields(this auto& self, auto& v)
    {
        v(self.Kind);
        v(self.Width);
        v(self.Scale);
        v(self.Nullable);
    }
};

} // namespace NQdb
