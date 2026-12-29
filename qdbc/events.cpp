#include <qdbc/events.h>

#include <qumir/parser/core/lexer.h>
#include <qumir/parser/core/parser.h>
#include <qumir/parser/json/lexer.h>
#include <qumir/parser/json/parser.h>
#include <qumir/parser/type.h>
#include <qumir/parser/type_factory.h>

#include <charconv>
#include <sstream>
#include <utility>

namespace NQdb {
namespace NClient {

namespace {

using namespace NQumir::NAst;

std::optional<int32_t> ValueArg(const TGenericArg& arg) {
    if (arg.Kind != TGenericArg::EKind::Value) {
        return std::nullopt;
    }
    int32_t value = 0;
    const char* end = arg.Value.data() + arg.Value.size();
    const auto [ptr, ec] = std::from_chars(arg.Value.data(), end, value);
    if (ec != std::errc() || ptr != end) {
        return std::nullopt;
    }
    return value;
}

EType IntegerType(const TIntegerType& integer) {
    switch (integer.Width) {
        case TIntegerType::I8:
            return EType::Int8;
        case TIntegerType::I16:
            return EType::Int16;
        case TIntegerType::I32:
            return EType::Int32;
        case TIntegerType::I64:
            return EType::Int64;
        case TIntegerType::I128:
            return EType::Int128;
        case TIntegerType::U8:
            return EType::UInt8;
        case TIntegerType::U16:
            return EType::UInt16;
        case TIntegerType::U32:
            return EType::UInt32;
        case TIntegerType::U64:
            return EType::UInt64;
        case TIntegerType::U128:
            return EType::UInt128;
    }
    return EType::Unknown;
}

// By the rules of the sink's TValueType (qdb/io/row_layouts.cpp); a type without a value type,
// which the sink prints as "?", is Unknown.
std::expected<TColumnType, std::string> ColumnType(TTypePtr type) {
    TColumnType column;
    auto named = TMaybeType<TNamedType>(type);
    if (named && named.Cast()->Name == "Nullable") {
        const auto& args = named.Cast()->TypeArgs;
        if (args.size() != 1 || args[0].Kind != TGenericArg::EKind::Type) {
            return std::unexpected("a Nullable without its value type");
        }
        column.Nullable = true;
        type = args[0].Type;
        named = TMaybeType<TNamedType>(type);
    }
    if (const auto integer = TMaybeType<TIntegerType>(type)) {
        column.Type = IntegerType(*integer.Cast());
    } else if (const auto floating = TMaybeType<TFloatType>(type)) {
        column.Type = floating.Cast()->Width == TFloatType::F32 ? EType::Float32 : EType::Float64;
    } else if (TMaybeType<TBoolType>(type)) {
        column.Type = EType::Bool;
    } else if (TMaybeType<TStringType>(type)) {
        column.Type = EType::String;
    } else if (named && named.Cast()->Name == "DECIMAL") {
        const auto& args = named.Cast()->TypeArgs;
        const auto precision = args.size() == 2 ? ValueArg(args[0]) : std::nullopt;
        const auto scale = args.size() == 2 ? ValueArg(args[1]) : std::nullopt;
        if (!precision || !scale || *precision < 1 || *precision > 38 || *scale < 0 || *scale > *precision) {
            return std::unexpected("a DECIMAL without a precision in [1, 38] and a scale in [0, precision]");
        }
        // The engine stores up to 18 digits in 64 bits.
        column.Type = *precision <= 18 ? EType::Decimal64 : EType::Decimal128;
        column.Scale = *scale;
    } else if (named && named.Cast()->Name == "DATE") {
        column.Type = EType::Date;
    } else if (named && named.Cast()->Name == "TIMESTAMP") {
        column.Type = EType::Timestamp;
    } else if (named && named.Cast()->Name == "INTERVAL") {
        column.Type = EType::Interval;
    } else {
        column.Type = EType::Unknown;
    }
    return column;
}

// A count of the `end` event; 0 when it is absent.
std::expected<uint64_t, std::string> Count(const NJson::TObject& object, const std::string& key) {
    auto* value = object.Get(key);
    if (!value) {
        return 0;
    }
    const auto* integer = value->As<NJson::TInteger>();
    if (!integer || integer->Value < 0) {
        return std::unexpected("\"" + key + "\" is not a count");
    }
    return static_cast<uint64_t>(integer->Value);
}

} // namespace

void TEventReader::Feed(std::string_view bytes) {
    Buffer_.append(bytes);
}

std::optional<TStreamEvent> TEventReader::Next() {
    while (true) {
        const size_t end = Buffer_.find_first_of("\r\n", Scanned_);
        // A CR that ends the bytes may be the first half of a CRLF.
        if (end == std::string::npos || (Buffer_[end] == '\r' && end + 1 == Buffer_.size())) {
            // Keeps the line taken so far and goes on searching where this search stopped.
            Scanned_ = (end == std::string::npos ? Buffer_.size() : end) - LineStart_;
            Buffer_.erase(0, LineStart_);
            LineStart_ = 0;
            return std::nullopt;
        }
        const std::string_view line(Buffer_.data() + LineStart_, end - LineStart_);
        LineStart_ = end + (Buffer_.compare(end, 2, "\r\n") == 0 ? 2 : 1);
        Scanned_ = LineStart_;
        if (auto event = TakeLine(line)) {
            return event;
        }
    }
}

std::optional<TStreamEvent> TEventReader::TakeLine(std::string_view line) {
    if (line.empty()) {
        // An event without a data line is not dispatched.
        std::optional<TStreamEvent> event;
        if (HasData_) {
            event = TStreamEvent{.Name = Name_.empty() ? "message" : Name_, .Data = std::move(Data_)};
        }
        Name_.clear();
        Data_.clear();
        HasData_ = false;
        return event;
    }
    const size_t colon = line.find(':');
    // A line that starts with a colon is a comment.
    if (colon == 0) {
        return std::nullopt;
    }
    const std::string_view field = line.substr(0, colon);
    std::string_view value = colon == std::string_view::npos ? std::string_view() : line.substr(colon + 1);
    if (value.starts_with(' ')) {
        value.remove_prefix(1);
    }
    if (field == "event") {
        Name_ = value;
    } else if (field == "data") {
        if (HasData_) {
            Data_ += '\n';
        }
        Data_ += value;
        HasData_ = true;
    }
    return std::nullopt;
}

std::expected<std::vector<TColumnInfo>, std::string> ParseSchema(std::string_view text) {
    std::istringstream input{std::string(text)};
    NCore::TTokenStream tokens(input);
    TTypeFactory types;
    TTypePtr type = nullptr;
    // The lexer throws on a bad token.
    try {
        const auto parsed = NCore::ParseType(tokens, types);
        if (!parsed) {
            return std::unexpected(parsed.error().ToString());
        }
        if (!tokens.Next().IsEof()) {
            return std::unexpected("text after the row type");
        }
        type = *parsed;
    } catch (const std::exception& error) {
        return std::unexpected(error.what());
    }
    const auto row = TMaybeType<TStructType>(type);
    if (!row || row.Cast()->Fields.empty()) {
        return std::unexpected("the row type is not a struct of columns");
    }
    std::vector<TColumnInfo> columns;
    for (const auto& [name, field] : row.Cast()->Fields) {
        auto column = ColumnType(field);
        if (!column) {
            return std::unexpected("column '" + name + "': " + column.error());
        }
        columns.push_back({.Name = name, .Type = *column});
    }
    return columns;
}

std::expected<TEnd, std::string> ParseEnd(std::string_view json) {
    std::istringstream input{std::string(json)};
    NJson::TTokenStream tokens(input);
    std::expected<NJson::TJson, NQumir::TError> parsed;
    // The lexer throws on a bad token.
    try {
        parsed = NJson::TParser().Parse(tokens);
    } catch (const std::exception& error) {
        return std::unexpected(error.what());
    }
    if (!parsed) {
        return std::unexpected(parsed.error().ToString());
    }
    auto* root = parsed->Root();
    const auto* object = root ? root->As<NJson::TObject>() : nullptr;
    if (!object) {
        return std::unexpected("not a JSON object");
    }
    TEnd end;
    if (auto* seconds = object->Get("execute_seconds")) {
        if (const auto* real = seconds->As<NJson::TFloat>()) {
            end.ExecuteSeconds = real->Value;
        } else if (const auto* integer = seconds->As<NJson::TInteger>()) {
            end.ExecuteSeconds = static_cast<double>(integer->Value);
        } else {
            return std::unexpected("\"execute_seconds\" is not a number");
        }
    }
    for (auto [key, count] : {
        std::pair{"rows", &end.Rows},
        std::pair{"late_rows", &end.Dropped.Late},
        std::pair{"late_window_rows", &end.Dropped.LateWindow},
        std::pair{"duplicate_rows", &end.Dropped.Duplicate},
    }) {
        auto value = Count(*object, key);
        if (!value) {
            return std::unexpected(value.error());
        }
        *count = *value;
    }
    return end;
}

} // namespace NClient
} // namespace NQdb
