#pragma once

#include <qdbc/batch.h>
#include <qdbc/error.h>

#include <qdb/io/schema.h>

#include <coroio/corochain.hpp>

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <memory>
#include <optional>
#include <string>
#include <variant>
#include <vector>

namespace NQdb {
namespace NClient {

struct TEndpoint {
    // An IP literal or a DNS name of a qdbd node.
    std::string Host = "127.0.0.1";
    uint16_t Port = 8080;
};

struct TCredentials {
    std::string User;
    std::string Password;
};

struct TClientOptions {
    // Interchangeable endpoints, in list order; a query takes the next one only when it cannot
    // connect to the current one. An empty list is a std::invalid_argument.
    std::vector<TEndpoint> Endpoints = {TEndpoint{}};
    // Not implemented: qdbd has no authentication yet, so every query fails with Unsupported.
    std::optional<TCredentials> Credentials;
    // Per endpoint attempt, from the start of name resolution to the TCP connect; its expiry is
    // EErrorKind::Timeout. It does not cut a resolution short: coroio's resolver ends one in 2 s.
    std::chrono::milliseconds ConnectTimeout{10'000};
};

enum class ELanguage : uint8_t {
    Sql,
    // Not implemented: qdbd parses SQL only, so such a query fails with Unsupported.
    SExpression,
};

struct TQueryOptions {
    ELanguage Language = ELanguage::Sql;
    // X-Qdb-Plan-Width: the workers to plan for, 1..4096; the server's setting without it.
    std::optional<size_t> PlanWidth;
    // From Query() to the end event, connects included; none by default, as a stream has no end.
    // Its expiry is EErrorKind::Timeout, and the query is cancelled. It does not cut a name
    // resolution short, as ConnectTimeout does not.
    std::optional<std::chrono::milliseconds> Timeout;
    // The longest wait of a Next() for the headers or for the next bytes; none by default: qdbd
    // sends nothing while it runs a query up to its first rows, nor while a stream is quiet. Its
    // expiry is EErrorKind::Timeout, and the query is cancelled.
    std::optional<std::chrono::milliseconds> IdleTimeout;
};

// The answer's headers and columns: the first event of a query that runs.
struct TStart {
    // "host:port" of the endpoint that serves the query.
    std::string Endpoint;
    // The columns with the server's types; the query and its batches share them.
    std::shared_ptr<const NQdb::TSchema> Schema;
    // False for an answer without execution (EXPLAIN): one string column "plan", a row per line.
    bool Executed = true;
    double PlanningSeconds = 0;
    double KernelBuildSeconds = 0;
    double JitLLVMSeconds = 0;
};

// Rows that the stream scans and the windowed aggregates dropped.
struct TDroppedRows {
    uint64_t Late = 0;
    uint64_t LateWindow = 0;
    uint64_t Duplicate = 0;
};

// A `progress` event, which only a query with an aggregate over HOP of a stream has. It follows
// the batches of the windows that it closes.
struct TProgress {
    // HOP's W' at the result sink, in the units of the stream's time column (microseconds for a
    // TIMESTAMP); never 0, and qdbd sends rising bounds. Every window that starts below it is in
    // the batches before this event.
    int64_t WindowBound = 0;
    // From the stream scans reaching the bound's event time to the result sink sending the bound.
    std::chrono::microseconds CloseDelay{0};
    // The totals so far.
    TDroppedRows Dropped;
};

// The `end` event; zeros for EXPLAIN.
struct TEnd {
    uint64_t Rows = 0;
    double ExecuteSeconds = 0;
    TDroppedRows Dropped;
};

using TEvent = std::variant<TStart, TBatch, TProgress, TEnd>;

// One query and its connection. Move-only.
class TQuery {
public:
    TQuery(TQuery&& other) noexcept;
    TQuery& operator=(TQuery&& other) noexcept;
    // Closes the connection, so qdbd cancels the query if its end has not come. A pending Next()
    // must be done or destroyed first.
    ~TQuery();

    // The next event in the server's order: TStart, then the batches and the progress, then TEnd.
    // An error ends the query. One Next() at a time; a Next() after TEnd or an error is a
    // std::logic_error. Destroying a pending Next() cancels the query, and the next Next() gets
    // EErrorKind::Cancelled.
    NNet::TFuture<std::expected<TEvent, TError>> Next();

    // Cancels the query: the connection closes, so qdbd frees it, and the pending or the next
    // Next() gets EErrorKind::Cancelled. A pending Next() ends at the next step of the loop and
    // closes the connection then. Does nothing after the end or an error.
    void Cancel();

private:
    friend class TClient;
    class TImpl;
    explicit TQuery(std::unique_ptr<TImpl> impl);

    std::unique_ptr<TImpl> Impl_;
};

// A qdbd endpoint for the coroutines of one poller.
class TClient {
public:
    // Every socket of the client and of its queries lives on `poller`; call the client and its
    // queries on that poller's thread only. Defined for coroio's TEPoll, TUring, TKqueue, TPoll
    // and TSelect, as the build has them.
    template <class TPoller>
    TClient(TPoller& poller, TClientOptions options);
    ~TClient();

    TClient(const TClient&) = delete;
    TClient& operator=(const TClient&) = delete;

    // Connects and sends `sql`. The server compiles meanwhile; the first Next() waits for the
    // answer's headers, so a 400 or a 503 comes from it.
    NNet::TFuture<std::expected<TQuery, TError>> Query(std::string sql, TQueryOptions options = {});

private:
    class TImpl;
    // Shared with a pending Query(), which may outlive the client.
    std::shared_ptr<TImpl> Impl_;
};

} // namespace NClient
} // namespace NQdb
