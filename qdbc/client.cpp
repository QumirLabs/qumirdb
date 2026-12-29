#include <qdbc/client.h>

#include <qdbc/csv.h>
#include <qdbc/events.h>

#include <coroio/all.hpp>
#include <coroio/dns/resolver.hpp>
#include <coroio/http/httpd.hpp>

#include <arpa/inet.h>

#include <charconv>
#include <stdexcept>
#include <string_view>
#include <system_error>
#include <utility>

namespace NQdb {
namespace NClient {

namespace {

// The largest body read; qdbd writes an answer in chunks of up to 64 KiB.
constexpr size_t ReadBytes = 64 << 10;

// qdbd sends the timing headers with an executed answer only.
constexpr std::string_view PlanningHeader = "X-Qdb-Planning-Seconds";

// An HTTP exchange over a connected socket of the client's poller.
class IConnection {
public:
    virtual ~IConnection() = default;
    virtual NNet::TFuture<NNet::TResponse> Do(const NNet::TRequest& request) = 0;
};

template <class TSocket>
class TConnection final : public IConnection {
public:
    explicit TConnection(TSocket&& socket)
        : Http_(std::move(socket))
    {}

    NNet::TFuture<NNet::TResponse> Do(const NNet::TRequest& request) override {
        return Http_.Do(request);
    }

private:
    NNet::THttpClient<TSocket> Http_;
};

// The sockets of the client's poller: the rest of the client does not depend on the poller type,
// and a response reads its body through coroio's own virtual call, once per read.
class ISockets {
public:
    virtual ~ISockets() = default;
    virtual NNet::TFuture<std::unique_ptr<IConnection>> Connect(NNet::TAddress address, NNet::TTime deadline) = 0;
    virtual std::unique_ptr<NNet::TResolver> MakeResolver() = 0;
};

template <class TPoller>
class TSockets final : public ISockets {
public:
    explicit TSockets(TPoller& poller)
        : Poller_(poller)
    {}

    NNet::TFuture<std::unique_ptr<IConnection>> Connect(NNet::TAddress address, NNet::TTime deadline) override {
        using TSocket = typename TPoller::TSocket;
        TSocket socket(Poller_, address.Domain());
        co_await socket.Connect(address, deadline);
        co_return std::make_unique<TConnection<TSocket>>(std::move(socket));
    }

    std::unique_ptr<NNet::TResolver> MakeResolver() override {
        return std::make_unique<NNet::TResolver>(Poller_);
    }

private:
    TPoller& Poller_;
};

bool IsIpLiteral(const std::string& host) {
    in6_addr address;
    return inet_pton(AF_INET, host.c_str(), &address) == 1 || inet_pton(AF_INET6, host.c_str(), &address) == 1;
}

// "host:port", an IPv6 literal in brackets, as the Host header takes it.
std::string EndpointName(const TEndpoint& endpoint) {
    const bool ipv6 = endpoint.Host.find(':') != std::string::npos;
    return (ipv6 ? "[" + endpoint.Host + "]" : endpoint.Host) + ":" + std::to_string(endpoint.Port);
}

NNet::TRequest Request(const std::string& host, const std::string& sql, const TQueryOptions& options) {
    NNet::TResponseHeaders headers = {
        {"Host", host},
        {"Accept", "text/event-stream"},
        {"Connection", "close"},
    };
    if (options.PlanWidth) {
        headers.emplace("X-Qdb-Plan-Width", std::to_string(*options.PlanWidth));
    }
    return NNet::TRequest("POST", "/api/run", headers, sql);
}

// A timing header of an executed answer; 0 without it.
std::optional<double> HeaderSeconds(const NNet::TResponseHeaders& headers, std::string_view name) {
    const auto header = headers.find(name);
    if (header == headers.end()) {
        return 0.0;
    }
    double seconds = 0;
    const char* end = header->second.data() + header->second.size();
    const auto [ptr, ec] = std::from_chars(header->second.data(), end, seconds);
    if (ec != std::errc() || ptr != end) {
        return std::nullopt;
    }
    return seconds;
}

std::string_view KindName(EErrorKind kind) {
    switch (kind) {
        case EErrorKind::Server:
            return "Server";
        case EErrorKind::Unavailable:
            return "Unavailable";
        case EErrorKind::Transport:
            return "Transport";
        case EErrorKind::Protocol:
            return "Protocol";
        case EErrorKind::Cancelled:
            return "Cancelled";
        case EErrorKind::Timeout:
            return "Timeout";
        case EErrorKind::Unsupported:
            return "Unsupported";
    }
    return "Unknown";
}

} // namespace

std::string ToString(const TError& error) {
    std::string text(KindName(error.Kind));
    if (error.Status != 0) {
        text += " " + std::to_string(error.Status);
    }
    return text + ": " + error.Message;
}

class TQuery::TImpl {
public:
    TImpl(std::string endpoint, std::unique_ptr<IConnection> connection, const NNet::TRequest& request)
        : Endpoint_(std::move(endpoint))
        , Connection_(std::move(connection))
        , Head_(Connection_->Do(request))
    {}

    NNet::TFuture<std::expected<TEvent, TError>> Next() {
        TPending pending(*this);
        auto event = co_await Read();
        pending.Finish(event);
        co_return event;
    }

    bool Busy = false;
    bool Ended = false;

private:
    // Marks a Next() pending. One destroyed while pending, as destroying its future does, closes
    // the connection, and qdbd cancels a query whose client hangs up.
    class TPending {
    public:
        explicit TPending(TImpl& query)
            : Query_(query)
        {
            Query_.Busy = true;
        }

        ~TPending() {
            Query_.Busy = false;
            if (!Finished_) {
                Query_.Close();
                Query_.Abandoned_ = true;
            }
        }

        void Finish(const std::expected<TEvent, TError>& event) {
            Finished_ = true;
            Query_.Ended = !event || std::holds_alternative<TEnd>(*event);
        }

    private:
        TImpl& Query_;
        bool Finished_ = false;
    };

    NNet::TFuture<std::expected<TEvent, TError>> Read() {
        if (Abandoned_) {
            co_return std::unexpected(TError{.Kind = EErrorKind::Cancelled, .Message = "a pending Next() was destroyed"});
        }
        try {
            if (Head_) {
                co_return co_await Start();
            }
            co_return co_await Continue();
        } catch (const std::system_error& error) {
            Close();
            co_return std::unexpected(Fail(EErrorKind::Transport, error.what(), error.code()));
        } catch (const std::exception& error) {
            // coroio reports both a connection that closed too early and bad HTTP as std::runtime_error.
            const bool closed = std::string_view(error.what()).starts_with("Connection closed");
            const bool head = static_cast<bool>(Head_);
            Close();
            if (!closed) {
                co_return std::unexpected(Fail(EErrorKind::Protocol, std::string("bad HTTP: ") + error.what()));
            }
            co_return std::unexpected(Fail(EErrorKind::Transport, head
                ? "the connection closed before the answer"
                : "the answer ended before its end event"));
        }
    }

    // The headers and the first event: the schema of an executed query.
    NNet::TFuture<std::expected<TEvent, TError>> Start() {
        Response_.emplace(co_await *Head_);
        Head_.reset();
        Status_ = Response_->StatusCode();
        if (Status_ != 200) {
            auto body = co_await ReadBody();
            Close();
            const auto kind = Status_ == 400
                ? EErrorKind::Server
                : Status_ == 503 ? EErrorKind::Unavailable : EErrorKind::Protocol;
            co_return std::unexpected(Fail(kind, std::move(body)));
        }
        const auto& headers = Response_->Headers();
        const auto contentType = headers.find("Content-Type");
        if (contentType == headers.end() || !contentType->second.starts_with("text/event-stream")) {
            Close();
            co_return std::unexpected(Fail(EErrorKind::Protocol, "the answer is not an event stream"));
        }
        const auto planning = HeaderSeconds(headers, PlanningHeader);
        const auto kernelBuild = HeaderSeconds(headers, "X-Qdb-KernelBuild-Seconds");
        const auto jit = HeaderSeconds(headers, "X-Qdb-JitLLVM-Seconds");
        if (!planning || !kernelBuild || !jit) {
            Close();
            co_return std::unexpected(Fail(EErrorKind::Protocol, "a timing header is not a number"));
        }
        TStart start{
            .Endpoint = Endpoint_,
            .PlanningSeconds = *planning,
            .KernelBuildSeconds = *kernelBuild,
            .JitLLVMSeconds = *jit,
        };
        auto first = co_await ReadEvent();
        if (first && first->Name == "schema") {
            auto columns = ParseSchema(first->Data);
            if (!columns) {
                Close();
                co_return std::unexpected(Fail(EErrorKind::Protocol, "the schema event: " + columns.error()));
            }
            Batches_ = TBatchReader::Csv(std::move(*columns));
        } else if (!first || first->Name == "error") {
            co_return co_await Last(std::move(first));
        } else if (headers.contains(PlanningHeader)) {
            Close();
            co_return std::unexpected(Fail(EErrorKind::Protocol, "an executed answer without a schema event"));
        } else {
            // An answer without execution (EXPLAIN) has neither a schema nor timings; its rows are plan text.
            start.Executed = false;
            Batches_ = TBatchReader::Plan();
            Deferred_ = std::move(first);
        }
        start.Columns = Batches_->Columns();
        co_return TEvent(std::move(start));
    }

    NNet::TFuture<std::expected<TEvent, TError>> Continue() {
        auto event = std::exchange(Deferred_, std::nullopt);
        if (!event) {
            event = co_await ReadEvent();
        }
        if (event && event->Name == "rows") {
            auto batch = Batches_->Read(event->Data);
            if (!batch) {
                Close();
                co_return std::unexpected(Fail(EErrorKind::Protocol, "a rows event: " + batch.error()));
            }
            co_return TEvent(std::move(*batch));
        }
        co_return co_await Last(std::move(event));
    }

    // The event that ends the answer: `end` or `error`, or none at the end of the body.
    NNet::TFuture<std::expected<TEvent, TError>> Last(std::optional<TStreamEvent> event) {
        if (event && event->Name == "end") {
            auto end = ParseEnd(event->Data);
            if (end) {
                co_await Drain();
            }
            Close();
            if (!end) {
                co_return std::unexpected(Fail(EErrorKind::Protocol, "the end event: " + end.error()));
            }
            co_return TEvent(*end);
        }
        Close();
        if (!event) {
            co_return std::unexpected(Fail(EErrorKind::Transport, "the answer ended before its end event"));
        }
        if (event->Name == "error") {
            co_return std::unexpected(Fail(EErrorKind::Server, std::move(event->Data)));
        }
        co_return std::unexpected(Fail(EErrorKind::Protocol, "a schema event after the first event"));
    }

    // The rest of the body after the end event: qdbd writes the last chunk after it, and fails
    // that write if the connection has closed.
    NNet::TFuture<void> Drain() {
        try {
            ssize_t size = 0;
            do {
                size = co_await Response_->ReadBodySome(Buffer_.data(), Buffer_.size());
            } while (size > 0);
        } catch (const std::exception&) {
            // The answer is whole once its end event has come.
        }
    }

    // The next event of a kind this client reads; others, such as `progress`, pass.
    NNet::TFuture<std::optional<TStreamEvent>> ReadEvent() {
        while (true) {
            while (auto event = Events_.Next()) {
                const auto& name = event->Name;
                if (name == "schema" || name == "rows" || name == "end" || name == "error") {
                    co_return std::move(event);
                }
            }
            const ssize_t size = co_await Response_->ReadBodySome(Buffer_.data(), Buffer_.size());
            if (size == 0) {
                co_return std::nullopt;
            }
            Events_.Feed(std::string_view(Buffer_.data(), static_cast<size_t>(size)));
        }
    }

    // The text of an answer other than 200.
    NNet::TFuture<std::string> ReadBody() {
        std::string body;
        while (const ssize_t size = co_await Response_->ReadBodySome(Buffer_.data(), Buffer_.size())) {
            body.append(Buffer_.data(), static_cast<size_t>(size));
        }
        co_return body;
    }

    TError Fail(EErrorKind kind, std::string message, std::error_code code = {}) const {
        return TError{
            .Kind = kind,
            .Status = Status_,
            .Message = std::move(message),
            .Code = code,
            .Endpoint = Endpoint_,
        };
    }

    void Close() {
        Head_.reset();
        Response_.reset();
        Connection_.reset();
    }

    const std::string Endpoint_;
    // Declared first, so that it goes last: the exchange and the response read through it.
    std::unique_ptr<IConnection> Connection_;
    std::optional<NNet::TResponse> Response_;
    // The exchange that Query() started, until its headers have come.
    std::optional<NNet::TFuture<NNet::TResponse>> Head_;
    int Status_ = 0;
    bool Abandoned_ = false;
    std::vector<char> Buffer_ = std::vector<char>(ReadBytes);
    TEventReader Events_;
    std::optional<TBatchReader> Batches_;
    // The first event of an answer without a schema, for the Next() after TStart.
    std::optional<TStreamEvent> Deferred_;
};

TQuery::TQuery(std::unique_ptr<TImpl> impl)
    : Impl_(std::move(impl))
{}

TQuery::TQuery(TQuery&& other) noexcept = default;

TQuery& TQuery::operator=(TQuery&& other) noexcept = default;

TQuery::~TQuery() = default;

NNet::TFuture<std::expected<TEvent, TError>> TQuery::Next() {
    if (!Impl_) {
        throw std::logic_error("TQuery::Next: the query was moved from");
    }
    if (Impl_->Busy) {
        throw std::logic_error("TQuery::Next: another Next() is pending");
    }
    if (Impl_->Ended) {
        throw std::logic_error("TQuery::Next: the query has ended");
    }
    return Impl_->Next();
}

class TClient::TImpl {
public:
    TImpl(std::unique_ptr<ISockets> sockets, TClientOptions options)
        : Options(std::move(options))
        , Sockets_(std::move(sockets))
    {
        if (Options.Endpoints.empty()) {
            throw std::invalid_argument("TClient: no endpoints");
        }
    }

    NNet::TFuture<std::unique_ptr<IConnection>> Connect(const TEndpoint& endpoint) {
        const auto deadline = NNet::TClock::now() + Options.ConnectTimeout;
        auto address = co_await Resolve(endpoint);
        co_return co_await Sockets_->Connect(std::move(address), deadline);
    }

    const TClientOptions Options;

private:
    NNet::TFuture<NNet::TAddress> Resolve(const TEndpoint& endpoint) {
        if (IsIpLiteral(endpoint.Host)) {
            co_return NNet::TAddress(endpoint.Host, endpoint.Port);
        }
        // Made for the first DNS name, so that a client of IP literals opens no UDP socket.
        if (!Resolver_) {
            Resolver_ = Sockets_->MakeResolver();
        }
        co_return co_await NNet::THostPort(endpoint.Host, endpoint.Port).Resolve(*Resolver_);
    }

    std::unique_ptr<ISockets> Sockets_;
    std::unique_ptr<NNet::TResolver> Resolver_;
};

template <class TPoller>
TClient::TClient(TPoller& poller, TClientOptions options)
    : Impl_(std::make_shared<TImpl>(std::make_unique<TSockets<TPoller>>(poller), std::move(options)))
{}

template TClient::TClient(NNet::TSelect&, TClientOptions);
template TClient::TClient(NNet::TPoll&, TClientOptions);
#ifdef HAVE_EPOLL
template TClient::TClient(NNet::TEPoll&, TClientOptions);
#endif
#ifdef HAVE_URING
template TClient::TClient(NNet::TUring&, TClientOptions);
#endif
#ifdef HAVE_KQUEUE
template TClient::TClient(NNet::TKqueue&, TClientOptions);
#endif

TClient::~TClient() = default;

NNet::TFuture<std::expected<TQuery, TError>> TClient::Query(std::string sql, TQueryOptions options) {
    // Taken before the first suspension: the client may go while the query connects.
    const auto impl = Impl_;
    if (impl->Options.Credentials) {
        co_return std::unexpected(TError{
            .Kind = EErrorKind::Unsupported,
            .Message = "credentials: qdbd has no authentication yet; nothing was sent",
        });
    }
    if (options.Language == ELanguage::SExpression) {
        co_return std::unexpected(TError{
            .Kind = EErrorKind::Unsupported,
            .Message = "s-expressions: qdbd parses SQL only; nothing was sent",
        });
    }
    TError error;
    std::string tried;
    for (const auto& endpoint : impl->Options.Endpoints) {
        const auto name = EndpointName(endpoint);
        try {
            auto connection = co_await impl->Connect(endpoint);
            co_return TQuery(std::make_unique<TQuery::TImpl>(name, std::move(connection), Request(name, sql, options)));
        } catch (const std::system_error& e) {
            const bool timedOut = e.code() == std::errc::timed_out;
            error = TError{
                .Kind = timedOut ? EErrorKind::Timeout : EErrorKind::Transport,
                .Message = timedOut
                    ? "the connect timeout of " + std::to_string(impl->Options.ConnectTimeout.count()) + " ms ran out"
                    : e.what(),
                .Code = e.code(),
                .Endpoint = name,
            };
        } catch (const std::exception& e) {
            error = TError{.Kind = EErrorKind::Transport, .Message = e.what(), .Endpoint = name};
        }
        tried += (tried.empty() ? "" : "; ") + name + ": " + error.Message;
    }
    error.Message = "no endpoint connects: " + tried;
    co_return std::unexpected(std::move(error));
}

} // namespace NClient
} // namespace NQdb
