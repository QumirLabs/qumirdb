#include <qdbc/events.h>

#include <qdb/plan/types/type_text.h>

#include <qumir/parser/json/lexer.h>
#include <qumir/parser/json/parser.h>
#include <qumir/parser/type.h>
#include <qumir/parser/type_factory.h>

#include <sstream>
#include <utility>
#include <vector>

namespace NQdb {
namespace NClient {

namespace {

using namespace NQumir::NAst;

// The schema of an answer and what it views: the factory of its types and the column names.
struct TOwnedSchema {
    TTypeFactory Types;
    std::vector<std::string> Names;
    NQdb::TSchema Schema;
};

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
    // The names go in first: a column views its name, which then no longer moves.
    const auto& fields = row.Cast()->Fields;
    for (const auto& [name, field] : fields) {
        owned->Names.push_back(name);
    }
    for (size_t i = 0; i < fields.size(); ++i) {
        owned->Schema.Columns.push_back({.Name = owned->Names[i], .Type = fields[i].second});
    }
    return std::shared_ptr<const NQdb::TSchema>(owned, &owned->Schema);
}

std::shared_ptr<const NQdb::TSchema> PlanSchema() {
    auto owned = std::make_shared<TOwnedSchema>();
    owned->Names.push_back("plan");
    owned->Schema.Columns.push_back({.Name = owned->Names.front(), .Type = owned->Types.Make<TStringType>()});
    return std::shared_ptr<const NQdb::TSchema>(owned, &owned->Schema);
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
