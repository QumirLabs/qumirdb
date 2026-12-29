#include <qdbc/csv.h>

#include <qdbc/events.h>

#include <qdb/io/row_layouts.h>
#include <qdb/utils/time_text.h>

#include <algorithm>
#include <charconv>
#include <cstring>
#include <stdexcept>
#include <utility>

namespace NQdb {
namespace NClient {

namespace {

constexpr unsigned __int128 One128 = 1;

template <class T>
std::optional<T> ParseChars(std::string_view text) {
    T value{};
    const char* end = text.data() + text.size();
    const auto [ptr, ec] = std::from_chars(text.data(), end, value);
    if (ec != std::errc() || ptr != end) {
        return std::nullopt;
    }
    return value;
}

// Appends `digits` to `value` in pieces of 19 digits, as from_chars has no 128-bit overload.
bool AccumulateDigits(std::string_view digits, unsigned __int128& value) {
    while (!digits.empty()) {
        const size_t count = std::min<size_t>(digits.size(), 19);
        const auto piece = ParseChars<uint64_t>(digits.substr(0, count));
        if (!piece) {
            return false;
        }
        unsigned __int128 scale = 1;
        for (size_t i = 0; i < count; ++i) {
            scale *= 10;
        }
        if (value > (~static_cast<unsigned __int128>(0) - *piece) / scale) {
            return false;
        }
        value = value * scale + *piece;
        digits.remove_prefix(count);
    }
    return true;
}

// A signed integer of `bits` bits from its sign and magnitude, if it fits.
std::optional<__int128> SignedValue(bool negative, unsigned __int128 magnitude, int bits) {
    const unsigned __int128 limit = (One128 << (bits - 1)) - (negative ? 0 : 1);
    if (magnitude > limit) {
        return std::nullopt;
    }
    return static_cast<__int128>(negative ? 0 - magnitude : magnitude);
}

std::optional<unsigned __int128> ParseUInt128(std::string_view text) {
    unsigned __int128 value = 0;
    if (text.empty() || !AccumulateDigits(text, value)) {
        return std::nullopt;
    }
    return value;
}

// `-12.34`: exactly `scale` digits after the point, none and no point for scale 0; the unscaled
// value, if it fits `bits` bits.
std::optional<__int128> ParseDecimal(std::string_view text, int32_t scale, int bits) {
    const bool negative = text.starts_with('-');
    if (negative) {
        text.remove_prefix(1);
    }
    const size_t digits = text.size() - (scale > 0 ? static_cast<size_t>(scale) + 1 : 0);
    if (text.size() <= static_cast<size_t>(scale) || (scale > 0 && text[digits] != '.')) {
        return std::nullopt;
    }
    unsigned __int128 magnitude = 0;
    if (digits == 0 || !AccumulateDigits(text.substr(0, digits), magnitude)
        || !AccumulateDigits(text.substr(text.size() - scale), magnitude))
    {
        return std::nullopt;
    }
    return SignedValue(negative, magnitude, bits);
}

std::optional<int32_t> ParseDate32(std::string_view text) {
    const auto days = ParseDateText(text);
    if (!days || *days < INT32_MIN || *days > INT32_MAX) {
        return std::nullopt;
    }
    return static_cast<int32_t>(*days);
}

// Bit `index` of a bitmap that grows a byte at a time, as Arrow numbers its bits.
void AppendBit(std::vector<uint8_t>& bits, size_t index, bool value) {
    if (index % 8 == 0) {
        bits.push_back(0);
    }
    bits.back() |= static_cast<uint8_t>(value ? 1u << (index % 8) : 0u);
}

template <class T>
void AppendValue(std::vector<uint8_t>& data, T value) {
    const size_t size = data.size();
    data.resize(size + sizeof(T));
    std::memcpy(data.data() + size, &value, sizeof(T));
}

// Appends the value that `parse` reads from `text`, or 0 for NULL; false if it reads none.
template <class T, class TParse>
bool Append(std::vector<uint8_t>& data, std::string_view text, bool isNull, TParse parse) {
    if (isNull) {
        AppendValue(data, T{});
        return true;
    }
    const std::optional<T> value = parse(text);
    if (!value) {
        return false;
    }
    AppendValue(data, *value);
    return true;
}

bool AppendInteger(std::vector<uint8_t>& data, int32_t width, bool isSigned, std::string_view text, bool isNull) {
    switch (width) {
        case 1:
            return isSigned
                ? Append<int8_t>(data, text, isNull, ParseChars<int8_t>)
                : Append<uint8_t>(data, text, isNull, ParseChars<uint8_t>);
        case 2:
            return isSigned
                ? Append<int16_t>(data, text, isNull, ParseChars<int16_t>)
                : Append<uint16_t>(data, text, isNull, ParseChars<uint16_t>);
        case 4:
            return isSigned
                ? Append<int32_t>(data, text, isNull, ParseChars<int32_t>)
                : Append<uint32_t>(data, text, isNull, ParseChars<uint32_t>);
        case 8:
            return isSigned
                ? Append<int64_t>(data, text, isNull, ParseChars<int64_t>)
                : Append<uint64_t>(data, text, isNull, ParseChars<uint64_t>);
        case 16:
            return isSigned
                ? Append<__int128>(data, text, isNull, [](std::string_view value) {
                    return ParseDecimal(value, 0, 128);
                })
                : Append<unsigned __int128>(data, text, isNull, ParseUInt128);
    }
    throw std::logic_error("AppendInteger: an integer of " + std::to_string(width) + " bytes");
}

// Appends a value of a fixed-width column at the width of its value type.
bool AppendFixed(std::vector<uint8_t>& data, const TValueType& value, std::string_view text, bool isNull) {
    switch (value.Kind) {
        case EValueKind::Signed:
        case EValueKind::Unsigned:
            return AppendInteger(data, value.Width, value.Kind == EValueKind::Signed, text, isNull);
        case EValueKind::Float:
            return value.Width == sizeof(float)
                ? Append<float>(data, text, isNull, ParseChars<float>)
                : Append<double>(data, text, isNull, ParseChars<double>);
        case EValueKind::Decimal:
            if (value.Width == sizeof(int64_t)) {
                return Append<int64_t>(data, text, isNull, [&](std::string_view field) -> std::optional<int64_t> {
                    return ParseDecimal(field, value.Scale, 64);
                });
            }
            return Append<__int128>(data, text, isNull, [&](std::string_view field) {
                return ParseDecimal(field, value.Scale, 128);
            });
        case EValueKind::Date:
            return value.Width == sizeof(int64_t)
                ? Append<int64_t>(data, text, isNull, ParseDateText)
                : Append<int32_t>(data, text, isNull, ParseDate32);
        case EValueKind::Timestamp:
            return Append<int64_t>(data, text, isNull, ParseTimestampText);
        case EValueKind::Interval:
            return Append<int64_t>(data, text, isNull, ParseIntervalText);
        case EValueKind::Bool:
        case EValueKind::String:
        case EValueKind::DictString:
            break;
    }
    throw std::logic_error("AppendFixed: not a fixed-width column");
}

} // namespace

TBatchReader::TBatchReader(std::shared_ptr<const NQdb::TSchema> schema, bool csv)
    : Schema_(std::move(schema))
    , Csv_(csv)
{
    std::string header;
    for (const auto& column : Schema_->Columns) {
        if (!Values_.empty()) {
            header += ',';
        }
        header += column.Name;
        auto value = ValueTypeOf(column.Type);
        // The sinks print "?" for dictionary codes too; no answer has them.
        if (value && value->Kind == EValueKind::DictString) {
            value.reset();
        }
        Values_.push_back(value);
    }
    if (csv) {
        Header_ = header + "\n";
    }
}

TBatchReader TBatchReader::Csv(std::shared_ptr<const NQdb::TSchema> schema) {
    if (schema->Columns.empty()) {
        throw std::logic_error("TBatchReader::Csv: no columns");
    }
    return TBatchReader(std::move(schema), true);
}

TBatchReader TBatchReader::Plan() {
    return TBatchReader(PlanSchema(), false);
}

const std::shared_ptr<const NQdb::TSchema>& TBatchReader::Schema() const {
    return Schema_;
}

std::expected<TBatch, std::string> TBatchReader::Read(std::string_view text) {
    if (Header_) {
        // Compared as text, so a name with a comma or a line end needs no unescaping.
        if (!text.starts_with(*Header_)) {
            return std::unexpected("the rows do not begin with the column names of the schema");
        }
        text.remove_prefix(Header_->size());
        Header_.reset();
    }
    TBatch batch(Schema_);
    batch.Buffers_.resize(Values_.size());
    for (size_t c = 0; c < Values_.size(); ++c) {
        if (Values_[c] && Values_[c]->Kind == EValueKind::String) {
            batch.Buffers_[c].Offsets.push_back(0);
        }
    }
    size_t rows = 0;
    std::vector<bool> nulls(Values_.size());
    if (!Csv_) {
        ReadLines(text, batch, rows);
    } else if (auto read = ReadCsv(text, batch, rows, nulls); !read) {
        return std::unexpected(read.error());
    }
    RowsBefore_ += rows;
    for (size_t c = 0; c < Values_.size(); ++c) {
        auto& buffers = batch.Buffers_[c];
        const bool strings = !buffers.Offsets.empty();
        batch.Columns_.push_back(NQdb::TColumn{
            .Data = reinterpret_cast<char*>(buffers.Data.data()),
            .Mask = nulls[c] ? buffers.Mask.data() : nullptr,
            .Offsets = strings ? buffers.Offsets.data() : nullptr,
            .OffsetWidth = static_cast<uint8_t>(strings ? sizeof(int64_t) : 0),
        });
    }
    batch.RowSet_ = NQdb::TRowSet{
        .ColumnCount = static_cast<int64_t>(Values_.size()),
        .RowCount = static_cast<int64_t>(rows),
        .Columns = batch.Columns_.data(),
        .Selection = nullptr,
        .Hash = nullptr,
        .Destroy = nullptr,
        .Private = nullptr,
        .RefCount = 1,
    };
    return batch;
}

// Rows end at LF outside quotes and fields at a comma; a bare NULL is SQL NULL, and only a string
// is quoted, its quotes doubled.
std::expected<void, std::string> TBatchReader::ReadCsv(std::string_view text, TBatch& batch, size_t& rows,
    std::vector<bool>& nulls) const
{
    std::string unquoted;
    size_t pos = 0;
    while (pos < text.size()) {
        for (size_t c = 0; c < Values_.size(); ++c) {
            std::string_view field;
            bool quoted = false;
            if (text[pos] == '"') {
                quoted = true;
                unquoted.clear();
                ++pos;
                while (true) {
                    const size_t quote = text.find('"', pos);
                    if (quote == std::string_view::npos) {
                        return std::unexpected(Where(rows, c) + "a quoted field does not end");
                    }
                    unquoted.append(text.substr(pos, quote - pos));
                    pos = quote + 1;
                    if (pos == text.size() || text[pos] != '"') {
                        break;
                    }
                    unquoted += '"';
                    ++pos;
                }
                field = unquoted;
            } else {
                const size_t end = std::min(text.find_first_of(",\n", pos), text.size());
                field = text.substr(pos, end - pos);
                pos = end;
            }
            const bool last = c + 1 == Values_.size();
            if (pos == text.size()) {
                return std::unexpected(Where(rows, c) + "the row has no line end");
            }
            if (text[pos] != (last ? '\n' : ',')) {
                return std::unexpected(Where(rows, c) + "the row has " + (last ? "more" : "fewer")
                    + " fields than columns");
            }
            ++pos;
            const bool isNull = !quoted && field == "NULL";
            auto& buffers = batch.Buffers_[c];
            AppendBit(buffers.Mask, rows, !isNull);
            nulls[c] = nulls[c] || isNull;
            const auto& value = Values_[c];
            bool read = true;
            if (!value) {
                read = isNull || field == "?";
            } else if (value->Kind == EValueKind::String) {
                if (!isNull) {
                    buffers.Data.insert(buffers.Data.end(), field.begin(), field.end());
                }
                buffers.Offsets.push_back(static_cast<int64_t>(buffers.Data.size()));
            } else if (value->Kind == EValueKind::Bool) {
                read = isNull || field == "true" || field == "false";
                AppendBit(buffers.Data, rows, !isNull && field == "true");
            } else {
                read = AppendFixed(buffers.Data, *value, field, isNull);
            }
            if (!read) {
                constexpr size_t shown = 40;
                const std::string shownValue = field.size() > shown
                    ? std::string(field.substr(0, shown)) + "..."
                    : std::string(field);
                return std::unexpected(Where(rows, c) + "cannot read '" + shownValue + "'");
            }
        }
        ++rows;
    }
    return {};
}

void TBatchReader::ReadLines(std::string_view text, TBatch& batch, size_t& rows) {
    auto& buffers = batch.Buffers_.front();
    while (!text.empty()) {
        const size_t end = std::min(text.find('\n'), text.size());
        buffers.Data.insert(buffers.Data.end(), text.begin(), text.begin() + end);
        buffers.Offsets.push_back(static_cast<int64_t>(buffers.Data.size()));
        ++rows;
        text.remove_prefix(std::min(end + 1, text.size()));
    }
}

std::string TBatchReader::Where(size_t row, size_t column) const {
    return "row " + std::to_string(RowsBefore_ + row + 1) + ", column '" + std::string(Schema_->Columns[column].Name)
        + "': ";
}

} // namespace NClient
} // namespace NQdb
