#include <coroio/http/httpd.hpp>
#include <coroio/actors/actor.hpp>

#include <qdbd/actors.h>
#include <qdbd/messages.h>
#include <qdbd/serialization.h>

#include "router.h"

#include <algorithm>
#include <cctype>
#include <charconv>
#include <chrono>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

using namespace NNet;
using namespace NNet::NActors;

using namespace NQdb::NRemote;

namespace NQdb {
namespace NHttp {

namespace {

constexpr std::string_view PlanWidthHeader = "X-Qdb-Plan-Width";
constexpr size_t MaxPlanWidth = 4096;
// A part (up to the sink's window) goes out in chunks of this size, each with its own write
// timeout: the clock then counts the client's progress, so a slow but steady reader keeps its query.
constexpr size_t WriteSliceBytes = 64 << 10;

// Whether an Accept header names text/event-stream; media types are case-insensitive.
bool AcceptsEventStream(std::string_view accept) {
    std::string lower(accept);
    std::ranges::transform(lower, lower.begin(), [](unsigned char c) {
        return static_cast<char>(std::tolower(c));
    });
    return lower.find("text/event-stream") != std::string::npos;
}

// An event of a text/event-stream (WHATWG HTML, "Server-sent events"): a data line per line of
// `data`, which ends at CR, LF or CRLF as a line of the stream does. The client joins them with LF,
// so `data` without a CR comes back as it is.
std::string Event(std::string_view name, std::string_view data) {
    std::string event = "event: ";
    event += name;
    event += '\n';
    for (;;) {
        const auto end = data.find_first_of("\r\n");
        event += "data: ";
        event += data.substr(0, end);
        event += '\n';
        if (end == std::string_view::npos) {
            break;
        }
        data.remove_prefix(data.substr(end, 2) == "\r\n" ? end + 2 : end + 1);
    }
    event += '\n';
    return event;
}

// Microseconds as milliseconds with three decimals.
std::string Milliseconds(uint64_t micros) {
    auto fraction = std::to_string(micros % 1000);
    fraction.insert(0, 3 - fraction.size(), '0');
    return std::to_string(micros / 1000) + "." + fraction;
}

std::string DroppedJson(const TDroppedRows& dropped) {
    return "\"late_rows\":" + std::to_string(dropped.Late)
        + ",\"late_window_rows\":" + std::to_string(dropped.LateWindow)
        + ",\"duplicate_rows\":" + std::to_string(dropped.Duplicate);
}

std::string ProgressJson(const TQueryProgress& progress) {
    std::string json = "{\"window_bound\":" + std::to_string(progress.WindowBound) + ","
        + DroppedJson(progress.Dropped) + ",\"closed_windows\":[";
    for (size_t i = 0; i < progress.Closed.size(); ++i) {
        json += i ? ",{" : "{";
        json += "\"window_start\":" + std::to_string(progress.Closed[i].Start)
            + ",\"delay_ms\":" + Milliseconds(progress.Closed[i].Micros) + "}";
    }
    return json + "]}";
}

// The totals the plain answer sends as trailers; an answer without execution has none.
std::string EndJson(const std::optional<TQueryTiming>& timing) {
    if (!timing) {
        return "{}";
    }
    return "{\"rows\":" + std::to_string(timing->Rows) + ",\"execute_seconds\":" + std::to_string(timing->Execute)
        + "," + DroppedJson(timing->Dropped) + "}";
}

std::optional<size_t> ParsePlanWidth(std::string_view text) {
    while (!text.empty() && (text.back() == ' ' || text.back() == '\t')) {
        text.remove_suffix(1);
    }
    size_t width = 0;
    const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), width);
    if (error != std::errc() || end != text.data() + text.size() || width == 0 || width > MaxPlanWidth) {
        return std::nullopt;
    }
    return width;
}

struct TRouter final : public IRouter {
    explicit TRouter(IActorRuntime* runtime, TActorId gatewayId, std::chrono::milliseconds writeTimeout,
        std::function<void(const std::string&)> logger)
        : Runtime(runtime)
        , GatewayId(gatewayId)
        , WriteTimeout(writeTimeout)
        , Logger(std::move(logger))
    {
    }

    TFuture<void> HandleRequest(TRequest& request, TResponse& response) override {
        if (request.Method() == "OPTIONS") {
            response.SetStatus(200);
            response.SetHeader("Access-Control-Allow-Origin", "*");
            response.SetHeader("Access-Control-Allow-Methods", "GET, POST, OPTIONS");
            response.SetHeader("Access-Control-Allow-Headers", "Content-Type, X-Qdb-Plan-Width");
            response.SetHeader("Content-Length", "0");
            co_await response.SendHeaders();
            co_return;
        }

        if (request.Method() == "POST") {
            co_return co_await Post(request, response);
        }

        co_await SendText(response, "Not Found", "text/plain; charset=utf-8", 404);
    }

    TFuture<void> Post(TRequest& request, TResponse& response) {
        const auto& path = request.Uri().Path();
        if (path == "/api/run") {
            std::string body = co_await request.ReadBodyFull();
            // The width the client plans for, e.g. nodes x workers of the cluster.
            std::optional<size_t> planWidth;
            if (const auto header = request.Headers().find(PlanWidthHeader); header != request.Headers().end()) {
                planWidth = ParsePlanWidth(header->second);
                if (!planWidth) {
                    co_return co_await SendText(response,
                        "X-Qdb-Plan-Width must be an integer in [1, " + std::to_string(MaxPlanWidth) + "]",
                        "text/plain; charset=utf-8", 400);
                }
            }

            const auto accept = request.Headers().find("Accept");
            const bool events = accept != request.Headers().end() && AcceptsEventStream(accept->second);

            const auto query = (co_await Runtime->Ask<TSpawnQueryActorResponse>(
                GatewayId, TSpawnQueryActor{})).ActorId;
            auto reply = Runtime->Ask<TExecuteQueryResponse>(query, TExecuteQuery {
                .Query = std::move(body),
                .PlanWidth = planWidth,
                .Progress = events,
            });
            const auto cancel = CancelOnHangUp(request, query);
            auto part = co_await reply;
            if (!part.Response) {
                // A failed query is the client's error; only a lack of compute nodes asks to retry.
                co_return co_await SendText(response, part.Response.error().ToString(), "text/plain; charset=utf-8",
                    part.Unavailable ? 503 : 400);
            }
            co_return co_await SendAnswer(response, query, std::move(part), request.Version() != "HTTP/1.0", events);
        }

        co_await SendText(response, "Not Found", "text/plain; charset=utf-8", 404);
    }

    // A client that hangs up cancels its query, whose answer then ends the request. A poller
    // without hang-up reports (select, uring) lets the query run to its end.
    TFuture<void> CancelOnHangUp(TRequest& request, TActorId query) {
        try {
            co_await request.WaitHangUp();
        } catch (const std::system_error&) {
            co_return;
        }
        Runtime->Send<TCancelQuery>(TActorId{}, query, TCancelQuery{});
    }

    // Each part is a chunk as soon as it comes; the row count, the execution time and the dropped rows
    // are known only at the end, so they are trailers. A late error omits the last chunk to abort the body.
    // HTTP/1.0 has no chunks (RFC 9112, section 6.1): its body ends with the connection. With `events`
    // the body is server-sent events (WritePart), and the totals are its `end` event.
    TFuture<void> SendAnswer(TResponse& response, TActorId query, TExecuteQueryResponse part, bool chunked,
        bool events)
    {
        response.SetStatus(200);
        response.SetHeader("Access-Control-Allow-Origin", "*");
        response.SetHeader("Content-Type", events ? "text/event-stream; charset=utf-8" : "text/plain; charset=utf-8");
        if (events) {
            response.SetHeader("Cache-Control", "no-cache");
        }
        if (chunked) {
            response.SetHeader("Transfer-Encoding", "chunked");
        }
        if (part.Timing) {
            response.SetHeader("X-Qdb-Planning-Seconds", std::to_string(part.Timing->Planning));
            response.SetHeader("X-Qdb-KernelBuild-Seconds", std::to_string(part.Timing->KernelBuild));
            response.SetHeader("X-Qdb-JitLLVM-Seconds", std::to_string(part.Timing->JitLLVM));
            if (chunked && !events) {
                response.SetHeader("Trailer", "X-Qdb-Rows, X-Qdb-Execute-Seconds, X-Qdb-Late-Rows, "
                    "X-Qdb-Late-Window-Rows, X-Qdb-Duplicate-Rows");
            }
        }
        bool clientReads = true;
        while (part.More) {
            // Asked before the write: the query answers it even when the write fails.
            auto next = Runtime->Ask<TExecuteQueryResponse>(query, TFetchQueryResult{});
            if (clientReads) {
                clientReads = co_await WritePart(response, part, events, false);
                // The written rows let the sink send more; a client that is gone or stalls stops the query.
                if (clientReads) {
                    Runtime->Send<TDataConfirm>(TActorId{}, query, TDataConfirm{.LastApplied = part.Seq});
                } else {
                    Runtime->Send<TCancelQuery>(TActorId{}, query, TCancelQuery{});
                }
            }
            part = co_await next;
        }
        if (!clientReads) {
            co_return;
        }
        if (!part.Response) {
            const auto error = part.Response.error().ToString();
            co_await WriteChunk(response, events ? Event("error", error) : error);
            co_return;
        }
        if (co_await WritePart(response, part, events, true) && chunked) {
            TResponseHeaders trailers;
            if (part.Timing && !events) {
                trailers["X-Qdb-Rows"] = std::to_string(part.Timing->Rows);
                trailers["X-Qdb-Execute-Seconds"] = std::to_string(part.Timing->Execute);
                trailers["X-Qdb-Late-Rows"] = std::to_string(part.Timing->Dropped.Late);
                trailers["X-Qdb-Late-Window-Rows"] = std::to_string(part.Timing->Dropped.LateWindow);
                trailers["X-Qdb-Duplicate-Rows"] = std::to_string(part.Timing->Dropped.Duplicate);
            }
            co_await response.WriteLastChunk(trailers);
        }
    }

    // The rows of a part as they are, or as server-sent events: a `rows` event with them, a `progress`
    // event when the window bound rose, and after the last part an `end` event. False if the client is
    // gone or stalls, or after an `error` event for rows with a CR, which the client would read as LF.
    TFuture<bool> WritePart(TResponse& response, const TExecuteQueryResponse& part, bool events, bool last) {
        if (!events) {
            co_return co_await WriteChunk(response, *part.Response);
        }
        if (part.Response->find('\r') != std::string::npos) {
            co_await WriteChunk(response, Event("error", "the answer has a carriage return, which an event stream "
                "cannot carry; ask without Accept: text/event-stream"));
            co_return false;
        }
        std::string body;
        if (!part.Response->empty()) {
            body += Event("rows", *part.Response);
        }
        if (part.Progress) {
            body += Event("progress", ProgressJson(*part.Progress));
        }
        if (last) {
            body += Event("end", EndJson(part.Timing));
        }
        co_return co_await WriteChunk(response, body);
    }

    // Sends the headers once and `text` in chunks of WriteSliceBytes; false if the client is gone, or
    // leaves a chunk unread for WriteTimeout. The clock runs only while a write waits, not while the
    // query computes.
    TFuture<bool> WriteChunk(TResponse& response, const std::string& text) {
        std::string_view rest = text;
        do {
            const auto slice = rest.substr(0, WriteSliceBytes);
            rest.remove_prefix(slice.size());
            auto write = TryWriteChunk(response, slice);
            bool written = false;
            if (write.done() || WriteTimeout == std::chrono::milliseconds::zero()) {
                written = co_await write;
            } else {
                std::vector<TFuture<bool>> race;
                race.push_back(std::move(write));
                race.push_back(WriteExpiry());
                written = co_await Any(std::move(race));
            }
            if (!written) {
                co_return false;
            }
        } while (!rest.empty());
        co_return true;
    }

    static TFuture<bool> TryWriteChunk(TResponse& response, std::string_view text) {
        try {
            co_await response.SendHeaders();
            co_await response.WriteBodyChunk(text.data(), text.size());
        } catch (const std::exception&) {
            co_return false;
        }
        co_return true;
    }

    // Any drops the write it outruns, which leaves the body without its last chunk: the server
    // then closes the connection.
    TFuture<bool> WriteExpiry() {
        co_await Runtime->Sleep(WriteTimeout);
        Logger("HTTP: a client left a part of its answer unread for " + std::to_string(WriteTimeout.count())
            + " ms; closing the connection");
        co_return false;
    }

    TFuture<void> SendText(
        TResponse& response,
        const std::string& body,
        const std::string& contentType,
        int status)
    {
        response.SetStatus(status);
        response.SetHeader("Access-Control-Allow-Origin", "*");
        response.SetHeader("Content-Type", contentType);
        response.SetHeader("Content-Length", std::to_string(body.size()));
        co_await response.SendHeaders();
        co_await response.WriteBodyFull(body);
    }

    IActorRuntime* Runtime;
    TActorId GatewayId;
    std::chrono::milliseconds WriteTimeout;
    std::function<void(const std::string&)> Logger;
};

} // namespace

std::unique_ptr<IRouter> CreateRouter(IActorRuntime* runtime, TActorId actorId, std::chrono::milliseconds writeTimeout,
    std::function<void(const std::string&)> logger)
{
    return std::unique_ptr<IRouter>(new TRouter(runtime, actorId, writeTimeout, std::move(logger)));
}

} // namespace NHttp
} // namespace NQdb
