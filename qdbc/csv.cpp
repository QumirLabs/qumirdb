#include <qdbc/csv.h>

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

bool IsText(EType type) {
    return type == EType::String || type == EType::Unknown;
}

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

std::optional<uint8_t> ParseBool(std::string_view text) {
    if (text == "true") {
        return 1;
    }
    if (text == "false") {
        return 0;
    }
    return std::nullopt;
}

template <class T>
void AppendValue(std::vector<std::byte>& values, T value) {
    const size_t size = values.size();
    values.resize(size + sizeof(T));
    std::memcpy(values.data() + size, &value, sizeof(T));
}

// Appends the value that `parse` reads from `text`, or 0 for NULL; false if it reads none.
template <class T, class TParse>
bool Append(std::vector<std::byte>& values, std::string_view text, bool isNull, TParse parse) {
    if (isNull) {
        AppendValue(values, T{});
        return true;
    }
    const std::optional<T> value = parse(text);
    if (!value) {
        return false;
    }
    AppendValue(values, *value);
    return true;
}

// Appends a value of a fixed-width column at its storage width.
bool AppendFixed(std::vector<std::byte>& values, const TColumnType& type, std::string_view text, bool isNull) {
    switch (type.Type) {
        case EType::Bool:
            return Append<uint8_t>(values, text, isNull, ParseBool);
        case EType::Int8:
            return Append<int8_t>(values, text, isNull, ParseChars<int8_t>);
        case EType::Int16:
            return Append<int16_t>(values, text, isNull, ParseChars<int16_t>);
        case EType::Int32:
            return Append<int32_t>(values, text, isNull, ParseChars<int32_t>);
        case EType::Int64:
            return Append<int64_t>(values, text, isNull, ParseChars<int64_t>);
        case EType::Int128:
            return Append<__int128>(values, text, isNull, [](std::string_view value) {
                return ParseDecimal(value, 0, 128);
            });
        case EType::UInt8:
            return Append<uint8_t>(values, text, isNull, ParseChars<uint8_t>);
        case EType::UInt16:
            return Append<uint16_t>(values, text, isNull, ParseChars<uint16_t>);
        case EType::UInt32:
            return Append<uint32_t>(values, text, isNull, ParseChars<uint32_t>);
        case EType::UInt64:
            return Append<uint64_t>(values, text, isNull, ParseChars<uint64_t>);
        case EType::UInt128:
            return Append<unsigned __int128>(values, text, isNull, ParseUInt128);
        case EType::Float32:
            return Append<float>(values, text, isNull, ParseChars<float>);
        case EType::Float64:
            return Append<double>(values, text, isNull, ParseChars<double>);
        case EType::Decimal64:
            return Append<int64_t>(values, text, isNull, [&](std::string_view value) -> std::optional<int64_t> {
                return ParseDecimal(value, type.Scale, 64);
            });
        case EType::Decimal128:
            return Append<__int128>(values, text, isNull, [&](std::string_view value) {
                return ParseDecimal(value, type.Scale, 128);
            });
        case EType::Date:
            return Append<int32_t>(values, text, isNull, [](std::string_view value) -> std::optional<int32_t> {
                const auto days = ParseDateText(value);
                if (!days || *days < INT32_MIN || *days > INT32_MAX) {
                    return std::nullopt;
                }
                return static_cast<int32_t>(*days);
            });
        case EType::Timestamp:
            return Append<int64_t>(values, text, isNull, ParseTimestampText);
        case EType::Interval:
            return Append<int64_t>(values, text, isNull, ParseIntervalText);
        case EType::String:
        case EType::Unknown:
            break;
    }
    throw std::logic_error("AppendFixed: a text column");
}

} // namespace

TBatchReader::TBatchReader(std::vector<TColumnInfo> columns, bool csv)
    : Csv_(csv)
{
    std::string header;
    for (auto& column : columns) {
        if (!Columns_.empty()) {
            header += ',';
        }
        header += column.Name;
        Columns_.push_back(std::make_shared<const TColumnInfo>(std::move(column)));
    }
    if (csv) {
        Header_ = header + "\n";
    }
}

TBatchReader TBatchReader::Csv(std::vector<TColumnInfo> columns) {
    if (columns.empty()) {
        throw std::logic_error("TBatchReader::Csv: no columns");
    }
    return TBatchReader(std::move(columns), true);
}

TBatchReader TBatchReader::Plan() {
    return TBatchReader({{.Name = "plan", .Type = {.Type = EType::String}}}, false);
}

std::vector<TColumnInfo> TBatchReader::Columns() const {
    std::vector<TColumnInfo> columns;
    for (const auto& column : Columns_) {
        columns.push_back(*column);
    }
    return columns;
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
    TBatch batch = NewBatch();
    if (!Csv_) {
        ReadLines(text, batch);
    } else if (auto read = ReadCsv(text, batch); !read) {
        return std::unexpected(read.error());
    }
    RowsBefore_ += batch.RowCount_;
    for (auto& column : batch.Columns_) {
        column.Size_ = batch.RowCount_;
    }
    return batch;
}

TBatch TBatchReader::NewBatch() const {
    TBatch batch;
    for (const auto& info : Columns_) {
        TColumn column;
        column.Info_ = info;
        if (IsText(info->Type.Type)) {
            column.Offsets_.push_back(0);
        }
        batch.Columns_.push_back(std::move(column));
    }
    return batch;
}

// Rows end at LF outside quotes and fields at a comma; a bare NULL is SQL NULL, and only a string
// is quoted, its quotes doubled.
std::expected<void, std::string> TBatchReader::ReadCsv(std::string_view text, TBatch& batch) {
    std::string unquoted;
    size_t pos = 0;
    while (pos < text.size()) {
        for (size_t c = 0; c < batch.Columns_.size(); ++c) {
            auto& column = batch.Columns_[c];
            std::string_view field;
            bool quoted = false;
            if (text[pos] == '"') {
                quoted = true;
                unquoted.clear();
                ++pos;
                while (true) {
                    const size_t quote = text.find('"', pos);
                    if (quote == std::string_view::npos) {
                        return std::unexpected(Where(batch, c) + "a quoted field does not end");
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
            const bool last = c + 1 == batch.Columns_.size();
            if (pos == text.size()) {
                return std::unexpected(Where(batch, c) + "the row has no line end");
            }
            if (text[pos] != (last ? '\n' : ',')) {
                return std::unexpected(Where(batch, c) + "the row has " + (last ? "more" : "fewer")
                    + " fields than columns");
            }
            ++pos;
            const bool isNull = !quoted && field == "NULL";
            if (isNull || !column.Nulls_.empty()) {
                column.Nulls_.resize(batch.RowCount_, 0);
                column.Nulls_.push_back(isNull ? 1 : 0);
            }
            if (IsText(column.Info().Type.Type)) {
                if (!isNull) {
                    column.Chars_.append(field);
                }
                column.Offsets_.push_back(column.Chars_.size());
            } else if (!AppendFixed(column.Values_, column.Info().Type, field, isNull)) {
                constexpr size_t shown = 40;
                const std::string value = field.size() > shown
                    ? std::string(field.substr(0, shown)) + "..."
                    : std::string(field);
                return std::unexpected(Where(batch, c) + "cannot read '" + value + "'");
            }
        }
        ++batch.RowCount_;
    }
    return {};
}

void TBatchReader::ReadLines(std::string_view text, TBatch& batch) {
    auto& column = batch.Columns_.front();
    while (!text.empty()) {
        const size_t end = std::min(text.find('\n'), text.size());
        column.Chars_.append(text.substr(0, end));
        column.Offsets_.push_back(column.Chars_.size());
        ++batch.RowCount_;
        text.remove_prefix(std::min(end + 1, text.size()));
    }
}

std::string TBatchReader::Where(const TBatch& batch, size_t column) const {
    return "row " + std::to_string(RowsBefore_ + batch.RowCount_ + 1) + ", column '" + Columns_[column]->Name + "': ";
}

} // namespace NClient
} // namespace NQdb
