#include "raw_codec.h"

#include <qdb/plan/types/date.h>
#include <qdb/plan/types/type_text.h>

#include <bit>
#include <cstring>
#include <format>
#include <optional>
#include <stdexcept>

namespace NQdb {
namespace NKafka {

namespace {

using NQumir::NAst::TFloatType;
using NQumir::NAst::TIntegerType;
using NQumir::NAst::TMaybeType;
using NQumir::NAst::TTypePtr;

// Values are copied as they are: every target of qdb is little-endian, as the codec is.
static_assert(std::endian::native == std::endian::little);

// The bytes of a column of `type`: an integer, a float, a DATE or a TIMESTAMP, which scans read
// as fixed-width values; none for any other type.
std::optional<size_t> ColumnWidth(const TTypePtr& type) {
    if (const auto* date = DateStorageType(type)) {
        return date->Width == TIntegerType::I32
            ? std::optional<size_t>(4)
            : std::nullopt;
    }
    // The type text admits only an i64 TIMESTAMP.
    if (NamedStorageType(type, "TIMESTAMP")) {
        return 8;
    }
    if (auto maybeInteger = TMaybeType<TIntegerType>(type)) {
        const auto bits = static_cast<size_t>(maybeInteger.Cast()->BitWidth());
        return bits <= 64
            ? std::optional<size_t>(bits / 8)
            : std::nullopt;
    }
    if (auto maybeFloat = TMaybeType<TFloatType>(type)) {
        return static_cast<size_t>(maybeFloat.Cast()->BitWidth()) / 8;
    }
    return std::nullopt;
}

// A constant width makes each copy one load and one store.
template <size_t Width>
void Gather(uint8_t* out, const char* in, size_t rows, size_t rowSize) {
    for (size_t row = 0; row < rows; ++row) {
        std::memcpy(out + row * Width, in + row * rowSize, Width);
    }
}

void GatherColumn(uint8_t* out, const char* in, size_t rows, size_t rowSize, size_t width) {
    switch (width) {
        case 1:
            Gather<1>(out, in, rows, rowSize);
            break;
        case 2:
            Gather<2>(out, in, rows, rowSize);
            break;
        case 4:
            Gather<4>(out, in, rows, rowSize);
            break;
        case 8:
            Gather<8>(out, in, rows, rowSize);
            break;
        default:
            throw std::logic_error(std::format("raw codec: a column of {} bytes", width));
    }
}

} // namespace

std::expected<TRawCodec, std::string> TRawCodec::Make(
    const std::vector<std::pair<std::string, TTypePtr>>& fields)
{
    TRawCodec codec;
    for (const auto& [name, type] : fields) {
        const auto width = ColumnWidth(type);
        if (!width) {
            return std::unexpected(std::format(
                "column '{}' has type {}; a raw column is a non-nullable integer, f32, f64, <named DATE [i32]> or "
                "<named TIMESTAMP [i64]>",
                name, PrintTypeText(type)));
        }
        codec.Fields_.push_back({.Offset = codec.RowSize_, .Width = *width});
        codec.RowSize_ += *width;
    }
    return codec;
}

std::expected<size_t, std::string> TRawCodec::Rows(std::string_view value) const {
    if (value.size() % RowSize_ != 0) {
        return std::unexpected(std::format(
            "a message value of {} bytes is not a whole number of {}-byte rows", value.size(), RowSize_));
    }
    return value.size() / RowSize_;
}

size_t TRawCodec::Width(size_t field) const {
    return Fields_[field].Width;
}

void TRawCodec::Decode(size_t field, std::span<const std::string> values, uint8_t* out) const {
    const auto& layout = Fields_[field];
    for (const auto& value : values) {
        const size_t rows = value.size() / RowSize_;
        GatherColumn(out, value.data() + layout.Offset, rows, RowSize_, layout.Width);
        out += rows * layout.Width;
    }
}

} // namespace NKafka
} // namespace NQdb
