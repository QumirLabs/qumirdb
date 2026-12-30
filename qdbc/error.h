#pragma once

#include <cstdint>
#include <string>
#include <system_error>

namespace NQdb {
namespace NClient {

enum class EErrorKind : uint8_t {
    // The server failed the query: a 400 before the rows or an `error` event after them.
    Server,
    // 503: the cluster has no compute nodes yet; the same query may succeed later.
    Unavailable,
    // DNS, connect, or a connection that ended before the answer did.
    Transport,
    // An answer this client cannot read: another status, bad HTTP, events, CSV, JSON or the schema.
    Protocol,
    // Cancel(), or a pending Next() was destroyed.
    Cancelled,
    // TClientOptions::ConnectTimeout, TQueryOptions::Timeout or IdleTimeout ran out; the query was
    // cancelled.
    Timeout,
    // A part of this API that the version does not implement yet: credentials, s-expressions.
    Unsupported,
};

struct TError {
    EErrorKind Kind = EErrorKind::Server;
    // The answer's HTTP status: 400, 503 or another before the rows, 200 after them; 0 without one.
    int Status = 0;
    // The server's text as it sent it, else the client's description.
    std::string Message;
    // The system error of a Transport or Timeout failure, if there is one.
    std::error_code Code;
    // "host:port" of the endpoint that produced the error; empty for Cancelled and Unsupported.
    std::string Endpoint;
};

// "<kind> <status>: <message>", for logs; without a status, "<kind>: <message>".
std::string ToString(const TError& error);

} // namespace NClient
} // namespace NQdb
