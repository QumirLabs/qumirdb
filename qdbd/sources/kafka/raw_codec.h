#pragma once

#include <qumir/parser/type.h>

#include <cstddef>
#include <cstdint>
#include <expected>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace NQdb {
namespace NKafka {

// The codec "raw": a message value holds whole rows, each the columns packed little-endian in
// schema order, without padding or nulls. Columns are integers, f32, f64, <named DATE [i32]>, an
// i32 of days since 1970-01-01 as Parquet DATE32, or <named TIMESTAMP [i64]>, an i64 of
// microseconds since 1970-01-01T00:00:00Z.
class TRawCodec {
public:
    // The row layout of `fields`; an error names a column of another type.
    static std::expected<TRawCodec, std::string> Make(
        const std::vector<std::pair<std::string, NQumir::NAst::TTypePtr>>& fields);

    // The rows of `value`; an error when its length is not a whole number of rows.
    std::expected<size_t, std::string> Rows(std::string_view value) const;
    // The bytes of a value of `field` in a column.
    size_t Width(size_t field) const;
    // Copies `field` of each row of `values` to `out`.
    void Decode(size_t field, std::span<const std::string> values, uint8_t* out) const;

private:
    struct TField {
        size_t Offset = 0;
        size_t Width = 0;
    };

    std::vector<TField> Fields_;
    size_t RowSize_ = 0;
};

} // namespace NKafka
} // namespace NQdb
