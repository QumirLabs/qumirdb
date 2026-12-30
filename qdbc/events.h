#pragma once

#include <qdbc/client.h>

#include <qdb/io/schema.h>

#include <cstddef>
#include <expected>
#include <memory>
#include <optional>
#include <string>
#include <string_view>

namespace NQdb {
namespace NClient {

// An event of an event stream: its type and its data lines joined with LF.
struct TStreamEvent {
    std::string Name;
    std::string Data;
};

// Splits an event stream (WHATWG HTML, "Server-sent events") into events as its bytes come;
// a line may be cut anywhere, a CRLF too.
class TEventReader {
public:
    void Feed(std::string_view bytes);
    // The next event that the bytes fed so far complete.
    std::optional<TStreamEvent> Next();

private:
    // Takes a line without its end; at the empty line that ends an event, returns the event.
    std::optional<TStreamEvent> TakeLine(std::string_view line);

    std::string Buffer_;
    // The start of the first line not taken, and where the search for its end goes on.
    size_t LineStart_ = 0;
    size_t Scanned_ = 0;
    std::string Name_;
    std::string Data_;
    bool HasData_ = false;
};

// The columns of the `schema` event, the result row type that PrintTypeText writes, with the
// types that the engine's TypeParsers build. The schema owns their factory and its names.
std::expected<std::shared_ptr<const NQdb::TSchema>, std::string> ParseSchema(std::string_view text);

// The schema of an answer without execution: one string column "plan".
std::shared_ptr<const NQdb::TSchema> PlanSchema();

// The `progress` event: the window bound, the close delay and the totals so far, as JSON.
std::expected<TProgress, std::string> ParseProgress(std::string_view json);

// The `end` event: the totals as JSON, `{}` for an answer without execution.
std::expected<TEnd, std::string> ParseEnd(std::string_view json);

} // namespace NClient
} // namespace NQdb
