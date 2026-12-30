#include <qdbc/events.h>

#include <qdb/plan/types/type_text.h>

#include <qumir/parser/json/lexer.h>
#include <qumir/parser/json/parser.h>
#include <qumir/parser/type.h>
#include <qumir/parser/type_factory.h>

#include <cmath>
#include <sstream>
#include <utility>

namespace NQdb {
namespace NClient {

namespace {

using namespace NQumir::NAst;

// The schema of an answer and the factory of its types; the columns view the names in the row type.
struct TOwnedSchema {
    TTypeFactory Types;
    NQdb::TSchema Schema;
};

// A count of the `progress` or the `end` event; 0 when it is absent.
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

// A number of an event; 0 when it is absent.
std::expected<double, std::string> Number(const NJson::TObject& object, const std::string& key) {
    auto* value = object.Get(key);
    if (!value) {
        return 0.0;
    }
    if (const auto* real = value->As<NJson::TFloat>()) {
        return real->Value;
    }
    if (const auto* integer = value->As<NJson::TInteger>()) {
        return static_cast<double>(integer->Value);
    }
    return std::unexpected("\"" + key + "\" is not a number");
}

// The JSON object of an event's data.
std::expected<NJson::TJson, std::string> ParseObject(std::string_view text) {
    std::istringstream input{std::string(text)};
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
    if (!root || !root->As<NJson::TObject>()) {
        return std::unexpected("not a JSON object");
    }
    return std::move(*parsed);
}

// The dropped-row totals of a `progress` or an `end` event.
std::expected<TDroppedRows, std::string> Dropped(const NJson::TObject& object) {
    TDroppedRows dropped;
    for (auto [key, count] : {
        std::pair{"late_rows", &dropped.Late},
        std::pair{"late_window_rows", &dropped.LateWindow},
        std::pair{"duplicate_rows", &dropped.Duplicate},
    }) {
        auto value = Count(object, key);
        if (!value) {
            return std::unexpected(value.error());
        }
        *count = *value;
    }
    return dropped;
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

std::expected<std::shared_ptr<const NQdb::TSchema>, std::string> ParseSchema(std::string_view text) {
    auto owned = std::make_shared<TOwnedSchema>();
    TTypePtr type = nullptr;
    // ParseTypeText throws on bad text, its lexer on a bad token.
    try {
        type = NQdb::ParseTypeText(owned->Types, text);
    } catch (const std::exception& error) {
        return std::unexpected(error.what());
    }
    const auto row = TMaybeType<TStructType>(type);
    if (!row || row.Cast()->Fields.empty()) {
        return std::unexpected("the row type is not a struct of columns");
    }
    for (const auto& [name, field] : row.Cast()->Fields) {
        owned->Schema.Columns.push_back({.Name = name, .Type = field});
    }
    return std::shared_ptr<const NQdb::TSchema>(owned, &owned->Schema);
}

std::shared_ptr<const NQdb::TSchema> PlanSchema() {
    auto owned = std::make_shared<TOwnedSchema>();
    owned->Schema.Columns.push_back({.Name = "plan", .Type = owned->Types.Make<TStringType>()});
    return std::shared_ptr<const NQdb::TSchema>(owned, &owned->Schema);
}

std::expected<TProgress, std::string> ParseProgress(std::string_view json) {
    auto parsed = ParseObject(json);
    if (!parsed) {
        return std::unexpected(parsed.error());
    }
    const auto& object = *parsed->Root()->As<NJson::TObject>();
    auto* bound = object.Get("window_bound");
    const auto* integer = bound ? bound->As<NJson::TInteger>() : nullptr;
    if (!integer || integer->Value == 0) {
        return std::unexpected("\"window_bound\" is not a bound");
    }
    const auto delay = Number(object, "close_delay_ms");
    if (!delay || *delay < 0) {
        return std::unexpected("\"close_delay_ms\" is not a delay");
    }
    auto dropped = Dropped(object);
    if (!dropped) {
        return std::unexpected(dropped.error());
    }
    return TProgress{
        .WindowBound = integer->Value,
        // The server writes milliseconds with three decimals.
        .CloseDelay = std::chrono::microseconds(std::llround(*delay * 1000)),
        .Dropped = *dropped,
    };
}

std::expected<TEnd, std::string> ParseEnd(std::string_view json) {
    auto parsed = ParseObject(json);
    if (!parsed) {
        return std::unexpected(parsed.error());
    }
    const auto& object = *parsed->Root()->As<NJson::TObject>();
    const auto seconds = Number(object, "execute_seconds");
    const auto rows = Count(object, "rows");
    auto dropped = Dropped(object);
    if (!seconds || !rows || !dropped) {
        return std::unexpected(!seconds ? seconds.error() : !rows ? rows.error() : dropped.error());
    }
    return TEnd{.Rows = *rows, .ExecuteSeconds = *seconds, .Dropped = *dropped};
}

} // namespace NClient
} // namespace NQdb
