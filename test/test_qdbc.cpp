#include <qdbc/client.h>
#include <qdbc/csv.h>
#include <qdbc/events.h>

#include <qdb/io/row_layouts.h>
#include <qdb/io/rowset.h>
#include <qdb/io/schema.h>
#include <qdb/io/text/sink.h>
#include <qdb/plan/types/date.h>
#include <qdb/plan/types/decimal.h>
#include <qdb/plan/types/nullable.h>
#include <qdb/plan/types/type_text.h>
#include <qdb/utils/time_text.h>

#include <qumir/parser/json/lexer.h>
#include <qumir/parser/json/parser.h>
#include <qumir/parser/type_factory.h>

#include <coroio/all.hpp>
#include <coroio/http/httpd.hpp>

#include <gtest/gtest.h>

#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <signal.h>
#include <spawn.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <limits>
#include <map>
#include <sstream>
#include <stdexcept>
#include <thread>

extern char** environ;

using namespace NQdb::NClient;
namespace NJson = NQumir::NAst::NJson;

namespace {

using TPoller = NNet::TDefaultPoller;
using TSocket = TPoller::TSocket;
using TLoop = NNet::TLoop<TPoller>;

constexpr unsigned __int128 One128 = 1;
constexpr __int128 Int128Max = static_cast<__int128>((One128 << 127) - 1);

// The SSE sample of the wiki page "Chunked results" with a schema, a quoted LF, doubled quotes,
// a bare NULL and the string 'NULL', and a progress event.
const std::string Sample =
    "event: schema\n"
    "data: <struct (id i32) (s <named Nullable [string]>) (d <named Nullable [<named DECIMAL [9 2]>]>)>\n"
    "\n"
    "event: rows\n"
    "data: id,s,d\n"
    "data: 1,\"a\n"
    "data: b\",1.50\n"
    "data: 2,\"x,\"\"y\"\"\",NULL\n"
    "data: \n"
    "\n"
    "event: progress\n"
    "data: {\"window_bound\":1767225860000000,\"close_delay_ms\":0.046,\"late_rows\":0,"
    "\"late_window_rows\":0,\"duplicate_rows\":46727}\n"
    "\n"
    "event: rows\n"
    "data: 3,NULL,-0.05\n"
    "data: 4,\"NULL\",NULL\n"
    "data: \n"
    "\n"
    "event: end\n"
    "data: {\"rows\":4,\"execute_seconds\":0.055932,\"late_rows\":13,\"late_window_rows\":0,"
    "\"duplicate_rows\":181108}\n"
    "\n";

// The events of Sample after TStart, as Rest() prints them. The sink writes the NULL string of
// row 3 as an empty field (#711).
const std::string SampleRest = "batch:\n1|\"a\nb\"|1.50\n2|\"x,\"\"y\"\"\"|NULL\nprogress:1767225860000000\n"
    "batch:\n3||-0.05\n4|\"NULL\"|NULL\nend:4\n";

// The rows of a batch as the engine's CSV sink writes them, by '|', without the header line.
std::string BatchText(const TBatch& batch) {
    std::ostringstream out;
    NQdb::TCsvSink sink(batch.Schema(), out, '|');
    sink.Write(batch.RowSet());
    // The names as they are, a line end too, a separator between them and a line end after them.
    size_t header = batch.Schema().Columns.size();
    for (const auto& column : batch.Schema().Columns) {
        header += column.Name.size();
    }
    return out.str().substr(header);
}

bool IsNull(const NQdb::TColumn& column, size_t row) {
    return column.Mask && (column.Mask[row / 8] >> (row % 8) & 1) == 0;
}

template <class T>
T Value(const NQdb::TColumn& column, size_t row) {
    T value;
    std::memcpy(&value, column.Data + row * sizeof(T), sizeof(T));
    return value;
}

std::string_view String(const NQdb::TColumn& column, size_t row) {
    const auto* offsets = static_cast<const int64_t*>(column.Offsets);
    return std::string_view(column.Data + offsets[row], static_cast<size_t>(offsets[row + 1] - offsets[row]));
}

std::shared_ptr<const NQdb::TSchema> Schema(std::string_view text) {
    auto schema = ParseSchema(text);
    if (!schema) {
        throw std::logic_error(schema.error());
    }
    return *schema;
}

// The events of a stream fed in `pieces`, decoded as the client decodes them.
std::string Decode(const std::vector<std::string_view>& pieces) {
    TEventReader events;
    std::optional<TBatchReader> batches;
    std::string text;
    for (const auto piece : pieces) {
        events.Feed(piece);
        while (auto event = events.Next()) {
            text += event->Name + ":";
            if (event->Name == "schema") {
                auto schema = ParseSchema(event->Data);
                EXPECT_TRUE(schema.has_value()) << schema.error();
                batches = TBatchReader::Csv(*schema);
                text += std::to_string((*schema)->Columns.size()) + " columns";
            } else if (event->Name == "rows") {
                auto batch = batches->Read(event->Data);
                EXPECT_TRUE(batch.has_value()) << batch.error();
                text += "\n" + BatchText(*batch);
                continue;
            } else if (event->Name == "progress") {
                auto progress = ParseProgress(event->Data);
                EXPECT_TRUE(progress.has_value()) << progress.error();
                text += std::to_string(progress->WindowBound) + " " + std::to_string(progress->CloseDelay.count()) + " "
                    + std::to_string(progress->Dropped.Duplicate);
            } else if (event->Name == "end") {
                auto end = ParseEnd(event->Data);
                EXPECT_TRUE(end.has_value()) << end.error();
                text += std::to_string(end->Rows) + " " + std::to_string(end->ExecuteSeconds) + " "
                    + std::to_string(end->Dropped.Late) + " " + std::to_string(end->Dropped.Duplicate);
            }
            text += "\n";
        }
    }
    return text;
}

std::vector<TStreamEvent> Events(std::string_view stream) {
    TEventReader reader;
    reader.Feed(stream);
    std::vector<TStreamEvent> events;
    while (auto event = reader.Next()) {
        events.push_back(std::move(*event));
    }
    return events;
}

std::expected<TBatch, std::string> ReadCsv(std::string_view schema, std::string_view text) {
    auto reader = TBatchReader::Csv(Schema(schema));
    return reader.Read(text);
}

template <class T>
T Await(TLoop& loop, NNet::TFuture<T> future) {
    while (!future.done()) {
        loop.Step();
    }
    return future.await_resume();
}

template <class TDone>
void RunUntil(TLoop& loop, TDone done) {
    while (!done()) {
        loop.Step();
    }
}

// The events after TStart up to TEnd: "batch:" and its rows, "progress:" and the bound, then
// "end:" and the row count.
std::string Rest(TLoop& loop, TQuery& query) {
    std::string text;
    while (true) {
        auto event = Await(loop, query.Next());
        if (!event) {
            return text + "error: " + ToString(event.error());
        }
        if (const auto* end = std::get_if<TEnd>(&*event)) {
            return text + "end:" + std::to_string(end->Rows) + "\n";
        }
        if (const auto* progress = std::get_if<TProgress>(&*event)) {
            text += "progress:" + std::to_string(progress->WindowBound) + "\n";
            continue;
        }
        text += "batch:\n" + BatchText(std::get<TBatch>(*event));
    }
}

uint16_t LocalPort(int fd) {
    sockaddr_in address{};
    socklen_t size = sizeof(address);
    if (getsockname(fd, reinterpret_cast<sockaddr*>(&address), &size) != 0) {
        throw std::system_error(errno, std::generic_category(), "getsockname");
    }
    return ntohs(address.sin_port);
}

TEndpoint Loopback(uint16_t port) {
    return {.Host = "127.0.0.1", .Port = port};
}

std::string EndpointName(const TEndpoint& endpoint) {
    return endpoint.Host + ":" + std::to_string(endpoint.Port);
}

sockaddr_in LoopbackAddress(uint16_t port) {
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    address.sin_port = htons(port);
    return address;
}

// A loopback port that the system has just given and taken back, so a connect to it is refused.
// A socket that holds the port without listening would not do: macOS drops the SYN, and the
// connect times out.
uint16_t UnusedPort() {
    const int fd = socket(AF_INET, SOCK_STREAM, 0);
    sockaddr_in address = LoopbackAddress(0);
    if (fd < 0 || bind(fd, reinterpret_cast<sockaddr*>(&address), sizeof(address)) != 0) {
        throw std::system_error(errno, std::generic_category(), "bind");
    }
    const uint16_t port = LocalPort(fd);
    close(fd);
    return port;
}

// A loopback listener with a backlog of 1 (0 is the system's default on macOS) and connections it
// never accepts: its accept queue is full, so the system drops a new SYN, and a connect to it times
// out.
class TFullListener {
public:
    TFullListener()
        : Listener_(socket(AF_INET, SOCK_STREAM, 0))
    {
        sockaddr_in address = LoopbackAddress(0);
        if (Listener_ < 0 || bind(Listener_, reinterpret_cast<sockaddr*>(&address), sizeof(address)) != 0
            || listen(Listener_, 1) != 0)
        {
            throw std::system_error(errno, std::generic_category(), "listen");
        }
        // More than a queue of one takes on any system; the SYNs past it wait unanswered.
        address = LoopbackAddress(LocalPort(Listener_));
        for (int i = 0; i < 4; ++i) {
            const int fd = socket(AF_INET, SOCK_STREAM, 0);
            if (fd < 0 || fcntl(fd, F_SETFL, O_NONBLOCK) != 0) {
                throw std::system_error(errno, std::generic_category(), "socket");
            }
            Queued_.push_back(fd);
            if (connect(fd, reinterpret_cast<sockaddr*>(&address), sizeof(address)) != 0 && errno != EINPROGRESS) {
                throw std::system_error(errno, std::generic_category(), "connect");
            }
        }
    }

    TFullListener(const TFullListener&) = delete;
    TFullListener& operator=(const TFullListener&) = delete;

    ~TFullListener() {
        for (const int fd : Queued_) {
            close(fd);
        }
        close(Listener_);
    }

    TEndpoint Endpoint() const {
        return Loopback(LocalPort(Listener_));
    }

private:
    int Listener_;
    std::vector<int> Queued_;
};

// What a scripted server answers to every request.
struct TScript {
    int Status = 200;
    std::string ContentType = "text/event-stream; charset=utf-8";
    // The body of a 200 in chunks; of another status in one piece.
    std::vector<std::string> Chunks;
    // Without the last chunk the body is cut, as qdbd ends an answer after an `error` event.
    bool LastChunk = true;
    // X-Qdb-Planning-Seconds; with it come KernelBuild 0.125 and JitLLVM 0.5.
    std::string PlanningSeconds;
    // After the body, waits for the client to hang up.
    bool WaitHangUp = false;
};

// An HTTP server on a loopback port that answers by its script and keeps the last request.
class TScriptedServer : public NNet::IRouter {
public:
    explicit TScriptedServer(TLoop& loop, TScript script = {})
        : Script_(std::move(script))
    {
        TSocket listener(loop.Poller(), AF_INET);
        listener.Bind(NNet::TAddress("127.0.0.1", 0));
        listener.Listen();
        Endpoint_ = Loopback(LocalPort(listener.Fd()));
        Server_ = std::make_unique<NNet::TWebServer<TSocket>>(std::move(listener), *this);
        Server_->Start();
    }

    const TEndpoint& Endpoint() const {
        return Endpoint_;
    }

    NNet::TFuture<void> HandleRequest(NNet::TRequest& request, NNet::TResponse& response) override {
        ++Requests;
        Body = co_await request.ReadBodyFull();
        Headers.clear();
        for (const auto& [name, value] : request.Headers()) {
            Headers += std::string(name) + ": " + std::string(value) + "|";
        }
        response.SetStatus(Script_.Status);
        response.SetHeader("Content-Type", Script_.ContentType);
        if (Script_.Status != 200) {
            std::string body;
            for (const auto& chunk : Script_.Chunks) {
                body += chunk;
            }
            co_await response.WriteBodyFull(body);
            co_return;
        }
        if (!Script_.PlanningSeconds.empty()) {
            response.SetHeader("X-Qdb-Planning-Seconds", Script_.PlanningSeconds);
            response.SetHeader("X-Qdb-KernelBuild-Seconds", "0.125");
            response.SetHeader("X-Qdb-JitLLVM-Seconds", "0.5");
        }
        response.SetHeader("Transfer-Encoding", "chunked");
        co_await response.SendHeaders();
        for (const auto& chunk : Script_.Chunks) {
            co_await response.WriteBodyChunk(chunk.data(), chunk.size());
        }
        if (Script_.LastChunk) {
            co_await response.WriteLastChunk();
        }
        if (Script_.WaitHangUp) {
            Waiting = true;
            co_await request.WaitHangUp();
            HungUp = true;
        }
    }

    int Requests = 0;
    std::string Body;
    // "Name: value|" in name order.
    std::string Headers;
    // The answer is written, and the server waits for the hang-up.
    bool Waiting = false;
    bool HungUp = false;

private:
    TScript Script_;
    TEndpoint Endpoint_;
    std::unique_ptr<NNet::TWebServer<TSocket>> Server_;
};

std::string EndpointName(const TScriptedServer& server) {
    return EndpointName(server.Endpoint());
}

// A server that writes `reply` for the first request, whatever it is, and then closes. Without a
// reply it reads and never answers, as the actor port of qdbd.
class TRawServer {
public:
    TRawServer(TLoop& loop, std::optional<std::string> reply)
        : Listener_(loop.Poller(), AF_INET)
        , Reply_(std::move(reply))
    {
        Listener_.Bind(NNet::TAddress("127.0.0.1", 0));
        Listener_.Listen();
        Serving_ = Serve();
    }

    TEndpoint Endpoint() const {
        return Loopback(LocalPort(Listener_.Fd()));
    }

private:
    NNet::TFuture<void> Serve() {
        auto client = co_await Listener_.Accept();
        if (!client) {
            co_return;
        }
        if (Reply_) {
            co_await NNet::TByteReader(*client).ReadUntil("\r\n\r\n");
            co_await NNet::TByteWriter(*client).Write(Reply_->data(), Reply_->size());
            shutdown(client->Fd(), SHUT_WR);
        }
        // Reads up to the client's close, so the unread request body turns into no reset.
        char buffer[1024];
        ssize_t size = 0;
        do {
            size = co_await client->ReadSome(buffer, sizeof(buffer));
        } while (size > 0);
        Closed = true;
    }

public:
    // The client has closed the connection.
    bool Closed = false;

private:
    TSocket Listener_;
    std::optional<std::string> Reply_;
    // Last: a frame that still waits goes with the server, before the listener.
    NNet::TFuture<void> Serving_;
};

} // namespace

TEST(QdbcTimeText, ParsesWhatItFormats) {
    for (const int64_t days : std::vector<int64_t>{0, -1, 1, 19000, 2932896, 2932897, -719528, -719529, -100000000,
        INT32_MIN, INT32_MAX})
    {
        EXPECT_EQ(NQdb::ParseDateText(NQdb::FormatDate(days)), days) << NQdb::FormatDate(days);
    }
    for (const int64_t micros : std::vector<int64_t>{0, -1, 1, 1767225600000000, 253402300800000000,
        -62167219200000001, INT64_MIN, INT64_MAX})
    {
        EXPECT_EQ(NQdb::ParseTimestampText(NQdb::FormatTimestamp(micros)), micros) << NQdb::FormatTimestamp(micros);
    }
    for (const int64_t micros : std::vector<int64_t>{0, -1, 1, NQdb::MicrosPerDay, -3 * NQdb::MicrosPerDay - 5,
        INT64_MIN, INT64_MAX})
    {
        EXPECT_EQ(NQdb::ParseIntervalText(NQdb::FormatInterval(micros)), micros) << NQdb::FormatInterval(micros);
    }
    EXPECT_EQ(NQdb::ParseDateText("2024-02-29"), 19782);
    EXPECT_EQ(NQdb::ParseTimestampText("+10000-01-01T00:00:00.000000Z"), 253402300800000000);
    EXPECT_EQ(NQdb::ParseTimestampText("-00001-12-31T23:59:59.999999Z"), -62167219200000001);
}

TEST(QdbcTimeText, RejectsOtherText) {
    for (const auto text : {"", "2026-1-01", "026-01-01", "2026-13-01", "2026-00-10", "2025-02-29", "2024-02-30",
        "2026-01-01 ", " 2026-01-01", "+2026-01-01", "2026-01-0x", "2026/01/01"})
    {
        EXPECT_FALSE(NQdb::ParseDateText(text)) << text;
    }
    for (const auto text : {"2026-01-01T00:00:00Z", "2026-01-01T24:00:00.000000Z", "2026-01-01T00:60:00.000000Z",
        "2026-01-01T00:00:00.000000", "2026-01-01 00:00:00.000000Z", "2026-01-01T00:00:00.0000000Z",
        "+294248-01-01T00:00:00.000000Z", "-294248-01-01T00:00:00.000000Z"})
    {
        EXPECT_FALSE(NQdb::ParseTimestampText(text)) << text;
    }
    for (const auto text : {"P1D", "PT1H", "P0DT24H0M0.000000S", "P0DT0H60M0.000000S", "P0DT0H0M0.00000S",
        "P-1DT0H0M0.000000S", "P106751992DT0H0M0.000000S", "-P106751992DT0H0M0.000000S", "P0DT0H0M0.000000S "})
    {
        EXPECT_FALSE(NQdb::ParseIntervalText(text)) << text;
    }
}

// Lines and events end anywhere in the bytes, so every cut decodes alike, a cut CRLF too.
TEST(QdbcEvents, AStreamCutAnywhereDecodesAlike) {
    const std::string whole = Decode({Sample});
    EXPECT_EQ(whole,
        "schema:3 columns\n"
        "rows:\n1|\"a\nb\"|1.50\n2|\"x,\"\"y\"\"\"|NULL\n"
        "progress:1767225860000000 46 46727\n"
        "rows:\n3||-0.05\n4|\"NULL\"|NULL\n"
        "end:4 0.055932 13 181108\n");
    const std::string_view sample = Sample;
    for (size_t cut = 0; cut <= sample.size(); ++cut) {
        ASSERT_EQ(Decode({sample.substr(0, cut), sample.substr(cut)}), whole) << "cut at " << cut;
    }
    std::vector<std::string_view> bytes;
    for (size_t i = 0; i < sample.size(); ++i) {
        bytes.push_back(sample.substr(i, 1));
    }
    EXPECT_EQ(Decode(bytes), whole);

    std::string crlf;
    for (const char c : Sample) {
        crlf += c == '\n' ? std::string("\r\n") : std::string(1, c);
    }
    const std::string_view stream = crlf;
    for (size_t cut = 0; cut <= stream.size(); ++cut) {
        ASSERT_EQ(Decode({stream.substr(0, cut), stream.substr(cut)}), whole) << "CRLF, cut at " << cut;
    }
}

TEST(QdbcEvents, FollowsTheEventStreamRules) {
    const auto events = Events(
        ": a comment\n"
        "data:no space\r"
        "data\n"
        "\n"
        "event: lonely\n"
        "\n"
        "event: end\n"
        "data: {}\n"
        "\n"
        "event: rows\n"
        "data: cut short\n");
    ASSERT_EQ(events.size(), 2u);
    // No event field: "message". A field without a colon has an empty value.
    EXPECT_EQ(events[0].Name, "message");
    EXPECT_EQ(events[0].Data, "no space\n");
    // An event without data is not dispatched; one without its empty line has not ended.
    EXPECT_EQ(events[1].Name, "end");
    EXPECT_EQ(events[1].Data, "{}");
}

// The engine's types of the server, as it prints them, and the value types the sinks read.
TEST(QdbcSchema, BuildsTheServersTypes) {
    using NQdb::EValueKind;
    const std::vector<std::tuple<std::string, std::string, std::optional<NQdb::TValueType>>> columns{
        {"id", "i32", NQdb::TValueType{.Kind = EValueKind::Signed, .Width = 4}},
        {"d9", "<named Nullable [<named DECIMAL [9 2]>]>",
            NQdb::TValueType{.Kind = EValueKind::Decimal, .Width = 8, .Scale = 2, .Nullable = true}},
        {"s", "string", NQdb::TValueType{.Kind = EValueKind::String}},
        {"ts", "<named TIMESTAMP [i64]>", NQdb::TValueType{.Kind = EValueKind::Timestamp, .Width = 8}},
        {"a\"b,c\\d\t", "<named Nullable [<named DECIMAL [38 2]>]>",
            NQdb::TValueType{.Kind = EValueKind::Decimal, .Width = 16, .Scale = 2, .Nullable = true}},
        {"d18", "<named DECIMAL [18 0]>", NQdb::TValueType{.Kind = EValueKind::Decimal, .Width = 8}},
        {"d19", "<named DECIMAL [19 4]>", NQdb::TValueType{.Kind = EValueKind::Decimal, .Width = 16, .Scale = 4}},
        {"day", "<named DATE [i32]>", NQdb::TValueType{.Kind = EValueKind::Date, .Width = 4}},
        {"day64", "<named Nullable [<named DATE [i64]>]>",
            NQdb::TValueType{.Kind = EValueKind::Date, .Width = 8, .Nullable = true}},
        {"iv", "<named INTERVAL [i64]>", NQdb::TValueType{.Kind = EValueKind::Interval, .Width = 8}},
        {"b", "bool", NQdb::TValueType{.Kind = EValueKind::Bool}},
        {"f", "f32", NQdb::TValueType{.Kind = EValueKind::Float, .Width = 4}},
        {"g", "f64", NQdb::TValueType{.Kind = EValueKind::Float, .Width = 8}},
        {"i8", "i8", NQdb::TValueType{.Kind = EValueKind::Signed, .Width = 1}},
        {"i16", "i16", NQdb::TValueType{.Kind = EValueKind::Signed, .Width = 2}},
        {"i128", "i128", NQdb::TValueType{.Kind = EValueKind::Signed, .Width = 16}},
        {"u8", "u8", NQdb::TValueType{.Kind = EValueKind::Unsigned, .Width = 1}},
        {"u16", "u16", NQdb::TValueType{.Kind = EValueKind::Unsigned, .Width = 2}},
        {"u32", "u32", NQdb::TValueType{.Kind = EValueKind::Unsigned, .Width = 4}},
        {"u64", "u64", NQdb::TValueType{.Kind = EValueKind::Unsigned, .Width = 8}},
        {"u128", "u128", NQdb::TValueType{.Kind = EValueKind::Unsigned, .Width = 16}},
        {"p", "<ptr i8>", std::nullopt},
    };
    const auto schema = Schema("<struct (id i32) (d9 <named Nullable [<named DECIMAL [9 2]>]>) (s string) "
        "(ts <named TIMESTAMP [i64]>) (|a\"b,c\\\\d\\t| <named Nullable [<named DECIMAL [38 2]>]>) "
        "(d18 <named DECIMAL [18 0]>) (d19 <named DECIMAL [19 4]>) (day <named DATE [i32]>) "
        "(day64 <named Nullable [<named DATE [i64]>]>) (iv <named INTERVAL [i64]>) (b bool) (f f32) (g f64) "
        "(i8 i8) (i16 i16) (i128 i128) (u8 u8) (u16 u16) (u32 u32) (u64 u64) (u128 u128) (p <ptr i8>)>");
    ASSERT_EQ(schema->Columns.size(), columns.size());
    for (size_t i = 0; i < columns.size(); ++i) {
        const auto& [name, type, value] = columns[i];
        const auto& column = schema->Columns[i];
        EXPECT_EQ(column.Name, name);
        EXPECT_EQ(NQdb::PrintTypeText(column.Type), type) << name;
        const auto read = NQdb::ValueTypeOf(column.Type);
        ASSERT_EQ(read.has_value(), value.has_value()) << name;
        if (value) {
            EXPECT_EQ(read->Kind, value->Kind) << name;
            EXPECT_EQ(read->Width, value->Width) << name;
            EXPECT_EQ(read->Scale, value->Scale) << name;
            EXPECT_EQ(read->Nullable, value->Nullable) << name;
        }
    }
    // Complete types, as the engine builds them.
    EXPECT_EQ(NQdb::SqlTypeName(schema->Columns[1].Type), "DECIMAL(9,2)");
    EXPECT_EQ(NQdb::DateStorageType(NQdb::UnwrapNullableType(schema->Columns[8].Type))->Width,
        NQumir::NAst::TIntegerType::I64);
}

TEST(QdbcSchema, RejectsWhatIsNotARowType) {
    for (const auto text : {"i64", "<struct>", "<struct (a i64)> x", "<struct (a i64)", "", "<struct (|a i64)>",
        "<struct (a <named DECIMAL [40 2]>)>", "<struct (a <named DECIMAL [9 10]>)>", "<struct (a <named Nullable>)>",
        "<struct (a <named DATE [i16]>)>", "<struct (a <named TIMESTAMP [i32]>)>"})
    {
        EXPECT_FALSE(ParseSchema(text).has_value()) << text;
    }
}

TEST(QdbcEnd, ReadsTheTotals) {
    const auto end = ParseEnd(
        R"({"rows":101,"execute_seconds":0.055932,"late_rows":13,"late_window_rows":2,"duplicate_rows":181108})");
    ASSERT_TRUE(end.has_value()) << end.error();
    EXPECT_EQ(end->Rows, 101u);
    EXPECT_DOUBLE_EQ(end->ExecuteSeconds, 0.055932);
    EXPECT_EQ(end->Dropped.Late, 13u);
    EXPECT_EQ(end->Dropped.LateWindow, 2u);
    EXPECT_EQ(end->Dropped.Duplicate, 181108u);

    const auto empty = ParseEnd("{}");
    ASSERT_TRUE(empty.has_value()) << empty.error();
    EXPECT_EQ(empty->Rows, 0u);
    EXPECT_EQ(empty->ExecuteSeconds, 0);

    for (const auto text : {"", "[1]", R"({"rows":-1})", R"({"rows":1.5})", R"({"execute_seconds":"1"})", "{",
        R"({"rows":tru})"})
    {
        EXPECT_FALSE(ParseEnd(text).has_value()) << text;
    }
}

TEST(QdbcProgress, ReadsTheBoundTheDelayAndTheTotals) {
    const auto progress = ParseProgress(R"({"window_bound":1767225860000000,"close_delay_ms":12.345,"late_rows":13,)"
        R"("late_window_rows":2,"duplicate_rows":46727})");
    ASSERT_TRUE(progress.has_value()) << progress.error();
    EXPECT_EQ(progress->WindowBound, 1767225860000000);
    EXPECT_EQ(progress->CloseDelay, std::chrono::microseconds(12345));
    EXPECT_EQ(progress->Dropped.Late, 13u);
    EXPECT_EQ(progress->Dropped.LateWindow, 2u);
    EXPECT_EQ(progress->Dropped.Duplicate, 46727u);

    // A bound may be negative: an integer time column before its zero.
    const auto least = ParseProgress(R"({"window_bound":-5,"close_delay_ms":0})");
    ASSERT_TRUE(least.has_value()) << least.error();
    EXPECT_EQ(least->WindowBound, -5);
    EXPECT_EQ(least->CloseDelay.count(), 0);

    for (const auto text : {"", "{}", "[1]", R"({"window_bound":0})", R"({"window_bound":1.5})",
        R"({"window_bound":"1"})", R"({"window_bound":1,"close_delay_ms":-1})",
        R"({"window_bound":1,"close_delay_ms":"0"})", R"({"window_bound":1,"duplicate_rows":-1})"})
    {
        EXPECT_FALSE(ParseProgress(text).has_value()) << text;
    }
}

TEST(QdbcCsv, ChecksTheHeaderLineOnce) {
    const std::string_view schema = "<struct (|a,b| i64) (|c\\nd| i64)>";
    auto reader = TBatchReader::Csv(Schema(schema));
    // Names with a comma or a line end compare as text.
    const auto first = reader.Read("a,b,c\nd\n1,2\n");
    ASSERT_TRUE(first.has_value()) << first.error();
    EXPECT_EQ(BatchText(*first), "1|2\n");
    const auto second = reader.Read("3,4\n");
    ASSERT_TRUE(second.has_value()) << second.error();
    EXPECT_EQ(BatchText(*second), "3|4\n");

    EXPECT_FALSE(ReadCsv(schema, "a,b\n1,2\n").has_value());
    const auto empty = ReadCsv(schema, "a,b,c\nd\n");
    ASSERT_TRUE(empty.has_value()) << empty.error();
    EXPECT_EQ(empty->RowSet().RowCount, 0);
}

// The engine's layout: int64 string offsets from 0, a validity bitmap only where a NULL is, and
// no data in a column the sinks print as "?".
TEST(QdbcCsv, ReadsQuotesAndNulls) {
    const auto batch = ReadCsv("<struct (s <named Nullable [string]>) (n <named Nullable [i64]>) (u <ptr i8>) (m i64)>",
        "s,n,u,m\n\"a,\"\"b\"\"\nc\",1,?,5\nNULL,NULL,NULL,6\n\"NULL\",-2,?,7\n,3,?,8\n");
    ASSERT_TRUE(batch.has_value()) << batch.error();
    const auto& rows = batch->RowSet();
    ASSERT_EQ(rows.ColumnCount, 4);
    ASSERT_EQ(rows.RowCount, 4);
    EXPECT_EQ(rows.RefCount, 1);
    EXPECT_EQ(rows.Selection, nullptr);
    const auto& s = rows.Columns[0];
    EXPECT_EQ(s.OffsetWidth, sizeof(int64_t));
    const auto* offsets = static_cast<const int64_t*>(s.Offsets);
    EXPECT_EQ(std::vector<int64_t>(offsets, offsets + 5), (std::vector<int64_t>{0, 7, 7, 11, 11}));
    EXPECT_EQ(String(s, 0), "a,\"b\"\nc");
    EXPECT_TRUE(IsNull(s, 1));
    EXPECT_EQ(String(s, 2), "NULL");
    EXPECT_FALSE(IsNull(s, 2));
    EXPECT_EQ(String(s, 3), "");
    EXPECT_FALSE(IsNull(s, 3));
    const auto& n = rows.Columns[1];
    ASSERT_NE(n.Mask, nullptr);
    EXPECT_EQ(n.Mask[0], 0b1101);
    EXPECT_EQ(Value<int64_t>(n, 0), 1);
    EXPECT_EQ(Value<int64_t>(n, 1), 0);
    EXPECT_EQ(Value<int64_t>(n, 2), -2);
    const auto& u = rows.Columns[2];
    EXPECT_EQ(u.Data, nullptr);
    EXPECT_TRUE(IsNull(u, 1));
    EXPECT_EQ(rows.Columns[3].Mask, nullptr);
    EXPECT_EQ(Value<int64_t>(rows.Columns[3], 3), 8);
    // The sink writes the NULL string as an empty field (#711).
    EXPECT_EQ(BatchText(*batch), "\"a,\"\"b\"\"\nc\"|1|?|5\n|NULL|NULL|6\n\"NULL\"|-2|?|7\n|3|?|8\n");

    // Rows 8 and 9 start the second byte of both bitmaps of a nullable bool.
    const std::string bools = "true\nfalse\ntrue\nfalse\ntrue\nfalse\ntrue\nfalse\nNULL\ntrue\n";
    const auto many = ReadCsv("<struct (b <named Nullable [bool]>)>", "b\n" + bools);
    ASSERT_TRUE(many.has_value()) << many.error();
    const auto& b = many->RowSet().Columns[0];
    ASSERT_EQ(many->RowSet().RowCount, 10);
    ASSERT_NE(b.Mask, nullptr);
    EXPECT_EQ(static_cast<uint8_t>(b.Data[0]), 0b01010101);
    EXPECT_EQ(static_cast<uint8_t>(b.Data[1]), 0b10);
    EXPECT_EQ(b.Mask[0], 0xFF);
    EXPECT_EQ(b.Mask[1], 0b10);
    EXPECT_EQ(BatchText(*many), bools);
}

TEST(QdbcCsv, NamesTheRowAndTheColumnOfABadField) {
    auto reader = TBatchReader::Csv(Schema("<struct (a i32) (b <named DECIMAL [9 2]>) (c <ptr i8>)>"));
    ASSERT_TRUE(reader.Read("a,b,c\n1,1.00,?\n").has_value());
    const std::vector<std::pair<std::string, std::string>> cases{
        {"2,1.0,?\n", "row 2, column 'b': cannot read '1.0'"},
        {"x,1.00,?\n", "row 2, column 'a': cannot read 'x'"},
        {"2147483648,1.00,?\n", "row 2, column 'a': cannot read '2147483648'"},
        {"1,1.00,x\n", "row 2, column 'c': cannot read 'x'"},
        {"1,1.00,?\n2\n", "row 3, column 'a': the row has fewer fields than columns"},
        {"1,1.00,?,3\n", "row 2, column 'c': the row has more fields than columns"},
        {"1,1.00,?", "row 2, column 'c': the row has no line end"},
        {"\"1,1.00,?\n", "row 2, column 'a': a quoted field does not end"},
    };
    for (const auto& [text, error] : cases) {
        auto copy = reader;
        const auto batch = copy.Read(text);
        ASSERT_FALSE(batch.has_value()) << text;
        EXPECT_EQ(batch.error(), error);
    }
}

TEST(QdbcCsv, ReadsAPlanLineByLine) {
    auto reader = TBatchReader::Plan();
    ASSERT_EQ(reader.Schema()->Columns.size(), 1u);
    EXPECT_EQ(reader.Schema()->Columns[0].Name, "plan");
    EXPECT_EQ(NQdb::SqlTypeName(reader.Schema()->Columns[0].Type), "VARCHAR");
    const auto batch = reader.Read("Project a, b\n  Scan t\n\nlast");
    ASSERT_TRUE(batch.has_value()) << batch.error();
    EXPECT_EQ(BatchText(*batch), "Project a, b\n  Scan t\n\nlast\n");
}

// Every value kind through the server's sink and its schema printer: the batch holds the values
// at the widths of the server's types, and the sink writes it back as the server wrote it.
TEST(QdbcCsv, ReadsBackWhatTheSinkWrites) {
    using namespace NQumir::NAst;
    TTypeFactory types;
    std::vector<int8_t> i8{INT8_MIN, INT8_MAX, -1, 0};
    std::vector<int16_t> i16{INT16_MIN, INT16_MAX, 7, 0};
    std::vector<int32_t> i32{INT32_MIN, INT32_MAX, -7, 0};
    std::vector<int64_t> i64{INT64_MIN, INT64_MAX, 1, 0};
    std::vector<__int128> i128{-Int128Max - 1, Int128Max, -1, 0};
    std::vector<uint8_t> u8{0, UINT8_MAX, 1, 0};
    std::vector<uint16_t> u16{0, UINT16_MAX, 1, 0};
    std::vector<uint32_t> u32{0, UINT32_MAX, 1, 0};
    std::vector<uint64_t> u64{0, UINT64_MAX, 1, 0};
    std::vector<unsigned __int128> u128{0, ~static_cast<unsigned __int128>(0), 1, 0};
    std::vector<float> f32{
        std::numeric_limits<float>::denorm_min(), -std::numeric_limits<float>::infinity(),
        std::numeric_limits<float>::quiet_NaN(), 0};
    std::vector<double> f64{0.1, std::numeric_limits<double>::max(), -0.0, 0};
    std::vector<uint8_t> bools{0b0101};
    std::vector<int64_t> dec15{-999999999999999, 12345, -5, 0};
    std::vector<int64_t> dec18{999999999999999999, -999999999999999999, 0, 0};
    const __int128 big = Int128Max / 2;
    std::vector<__int128> dec38{-big, big, 1, 0};
    std::vector<__int128> dec38s0{-big, big, -1, 0};
    std::vector<int32_t> date32{-1000000, 2932897, INT32_MIN, 0};
    std::vector<int64_t> date64{-1, INT32_MAX, 0, 0};
    std::vector<int64_t> timestamps{INT64_MIN, INT64_MAX, -1, 0};
    std::vector<int64_t> intervals{INT64_MIN, INT64_MAX, -NQdb::MicrosPerDay - 1, 0};
    std::vector<int32_t> offsets{0, 3, 14, 18, 18};
    char text[] = "a,bq\"uote\nlineNULL";
    // The last row is NULL. A NULL string would be an empty field, as an empty one is (#711), so the
    // string column has none.
    const uint8_t valid = 0b0111;
    auto fixed = [&](auto& values) {
        return NQdb::TColumn{.Data = reinterpret_cast<char*>(values.data()), .Mask = &valid};
    };
    std::vector<NQdb::TColumn> rows{
        fixed(i8), fixed(i16), fixed(i32), fixed(i64), fixed(i128), fixed(u8), fixed(u16), fixed(u32), fixed(u64),
        fixed(u128), fixed(f32), fixed(f64), fixed(bools), fixed(dec15), fixed(dec18), fixed(dec38), fixed(dec38s0),
        fixed(date32), fixed(date64), fixed(timestamps), fixed(intervals),
        {.Data = text, .Mask = nullptr, .Offsets = offsets.data(), .OffsetWidth = 4},
        {},
    };
    const auto nullable = [&](TTypePtr type) {
        return NQdb::MakeNullableType(types, type);
    };
    std::vector<std::pair<std::string, TTypePtr>> fields{
        {"i8", nullable(types.MakeInteger(TIntegerType::I8))},
        {"i16", nullable(types.MakeInteger(TIntegerType::I16))},
        {"i32", nullable(types.MakeInteger(TIntegerType::I32))},
        {"i64", nullable(types.MakeInteger(TIntegerType::I64))},
        {"i128", nullable(types.MakeInteger(TIntegerType::I128))},
        {"u8", nullable(types.MakeInteger(TIntegerType::U8))},
        {"u16", nullable(types.MakeInteger(TIntegerType::U16))},
        {"u32", nullable(types.MakeInteger(TIntegerType::U32))},
        {"u64", nullable(types.MakeInteger(TIntegerType::U64))},
        {"u128", nullable(types.MakeInteger(TIntegerType::U128))},
        {"f32", nullable(types.MakeFloat(TFloatType::F32))},
        {"f64", nullable(types.MakeFloat(TFloatType::F64))},
        {"b", nullable(types.Make<TBoolType>())},
        {"dec15", nullable(NQdb::MakeDecimalType(types, {.Precision = 15, .Scale = 2}))},
        {"dec18", nullable(NQdb::MakeDecimalType(types, {.Precision = 18, .Scale = 0}))},
        {"dec38", nullable(NQdb::MakeDecimalType(types, {.Precision = 38, .Scale = 6}))},
        {"dec38s0", nullable(NQdb::MakeDecimalType(types, {.Precision = 38, .Scale = 0}))},
        {"date32", nullable(NQdb::MakeDateType(types))},
        {"date64", nullable(NQdb::MakeDateType(types, TIntegerType::I64))},
        {"ts", nullable(NQdb::MakeTimestampType(types))},
        {"iv", nullable(NQdb::MakeIntervalType(types))},
        {"s", types.Make<TStringType>()},
        // No value type: the sink prints "?".
        {"p", types.MakePointer(types.MakeInteger(TIntegerType::I8))},
    };
    std::vector<NQdb::TColumnSchema> schemaColumns;
    for (const auto& [name, type] : fields) {
        schemaColumns.push_back({.Name = name, .Type = type});
    }
    const NQdb::TSchema schema{schemaColumns};
    std::ostringstream csv;
    NQdb::TCsvSink sink(schema, csv);
    sink.Write(NQdb::TRowSet{
        .ColumnCount = static_cast<int64_t>(rows.size()),
        .RowCount = 4,
        .Columns = rows.data(),
        .RefCount = 1,
    });

    auto reader = TBatchReader::Csv(Schema(NQdb::PrintTypeText(types.MakeStruct(std::vector(fields)))));
    const auto batch = reader.Read(csv.str());
    ASSERT_TRUE(batch.has_value()) << batch.error() << "\n" << csv.str();
    std::ostringstream back;
    NQdb::TCsvSink backSink(batch->Schema(), back);
    backSink.Write(batch->RowSet());
    EXPECT_EQ(back.str(), csv.str());

    const auto& read = batch->RowSet();
    ASSERT_EQ(read.RowCount, 4);
    size_t index = 0;
    const auto expect = [&](const auto& values) {
        using T = std::decay_t<decltype(values[0])>;
        const auto& [name, type] = fields[index];
        EXPECT_EQ(NQdb::PrintTypeText(batch->Schema().Columns[index].Type), NQdb::PrintTypeText(type)) << name;
        const auto& column = read.Columns[index++];
        ASSERT_NE(column.Mask, nullptr) << name;
        EXPECT_EQ(column.Mask[0], valid) << name;
        for (size_t row = 0; row < 3; ++row) {
            const T value = Value<T>(column, row);
            if constexpr (std::is_floating_point_v<T>) {
                EXPECT_EQ(std::isnan(value), std::isnan(values[row])) << name << " " << row;
                if (!std::isnan(values[row])) {
                    EXPECT_EQ(value, values[row]) << name << " " << row;
                    EXPECT_EQ(std::signbit(value), std::signbit(values[row])) << name << " " << row;
                }
            } else {
                EXPECT_TRUE(value == values[row]) << name << " " << row;
            }
        }
        EXPECT_TRUE(Value<T>(column, 3) == T{}) << name;
    };
    expect(i8);
    expect(i16);
    expect(i32);
    expect(i64);
    expect(i128);
    expect(u8);
    expect(u16);
    expect(u32);
    expect(u64);
    expect(u128);
    expect(f32);
    expect(f64);
    // Bit-packed; the NULL row's bit is 0.
    const auto& b = read.Columns[index++];
    EXPECT_EQ(static_cast<uint8_t>(b.Data[0]), bools[0]);
    EXPECT_EQ(b.Mask[0], valid);
    expect(dec15);
    expect(dec18);
    expect(dec38);
    expect(dec38s0);
    expect(date32);
    expect(date64);
    expect(timestamps);
    expect(intervals);
    const auto& strings = read.Columns[index++];
    EXPECT_EQ(strings.OffsetWidth, sizeof(int64_t));
    EXPECT_EQ(String(strings, 0), "a,b");
    EXPECT_EQ(String(strings, 1), "q\"uote\nline");
    EXPECT_EQ(String(strings, 2), "NULL");
    EXPECT_FALSE(IsNull(strings, 2));
    EXPECT_EQ(strings.Mask, nullptr);
    EXPECT_EQ(String(strings, 3), "");
    const auto& unknown = read.Columns[index++];
    EXPECT_EQ(unknown.Data, nullptr);
    EXPECT_EQ(unknown.Mask, nullptr);
}

TEST(QdbcClient, NeedsAnEndpoint) {
    TLoop loop;
    EXPECT_THROW(TClient(loop.Poller(), {.Endpoints = {}}), std::invalid_argument);
}

TEST(QdbcClient, SendsNothingItCannotServe) {
    TLoop loop;
    TScriptedServer server(loop);
    TClient withCredentials(loop.Poller(), {.Endpoints = {server.Endpoint()}, .Credentials = TCredentials{"u", "p"}});
    const auto credentials = Await(loop, withCredentials.Query("SELECT 1"));
    ASSERT_FALSE(credentials.has_value());
    EXPECT_EQ(credentials.error().Kind, EErrorKind::Unsupported);
    TClient client(loop.Poller(), {.Endpoints = {server.Endpoint()}});
    const auto sexp = Await(loop, client.Query("(select 1)", {.Language = ELanguage::SExpression}));
    ASSERT_FALSE(sexp.has_value());
    EXPECT_EQ(ToString(sexp.error()), "Unsupported: s-expressions: qdbd parses SQL only; nothing was sent");
    EXPECT_EQ(server.Requests, 0);
}

// The answer of a server that speaks the protocol: the request, the headers, the events in order.
TEST(QdbcClient, ReadsAnAnswer) {
    TLoop loop;
    TScriptedServer server(loop, {.Chunks = {Sample.substr(0, 100), Sample.substr(100)}, .PlanningSeconds = "0.25"});
    TClient client(loop.Poller(), {.Endpoints = {server.Endpoint()}});
    auto query = Await(loop, client.Query("SELECT 1", {.PlanWidth = 3}));
    ASSERT_TRUE(query.has_value()) << ToString(query.error());
    const auto start = Await(loop, query->Next());
    ASSERT_TRUE(start.has_value()) << ToString(start.error());
    const auto& info = std::get<TStart>(*start);
    EXPECT_EQ(info.Endpoint, EndpointName(server));
    EXPECT_TRUE(info.Executed);
    ASSERT_EQ(info.Schema->Columns.size(), 3u);
    EXPECT_EQ(info.Schema->Columns[2].Name, "d");
    EXPECT_EQ(NQdb::PrintTypeText(info.Schema->Columns[2].Type), "<named Nullable [<named DECIMAL [9 2]>]>");
    EXPECT_DOUBLE_EQ(info.PlanningSeconds, 0.25);
    EXPECT_DOUBLE_EQ(info.KernelBuildSeconds, 0.125);
    EXPECT_DOUBLE_EQ(info.JitLLVMSeconds, 0.5);
    EXPECT_EQ(Rest(loop, *query), SampleRest);
    EXPECT_THROW(query->Next(), std::logic_error);
    EXPECT_EQ(server.Body, "SELECT 1");
    EXPECT_EQ(server.Headers, "Accept: text/event-stream|Connection: close|Content-Length: 8|Host: "
        + EndpointName(server) + "|X-Qdb-Plan-Width: 3|");
}

TEST(QdbcClient, ReadsAnAnswerWithoutExecution) {
    TLoop loop;
    TScriptedServer server(loop, {.Chunks = {"event: rows\ndata: Project x\ndata:   Scan t\ndata: \n\n",
        "event: end\ndata: {}\n\n"}});
    TClient client(loop.Poller(), {.Endpoints = {server.Endpoint()}});
    auto query = Await(loop, client.Query("EXPLAIN SELECT x FROM t"));
    ASSERT_TRUE(query.has_value()) << ToString(query.error());
    const auto start = Await(loop, query->Next());
    ASSERT_TRUE(start.has_value()) << ToString(start.error());
    const auto& info = std::get<TStart>(*start);
    EXPECT_FALSE(info.Executed);
    ASSERT_EQ(info.Schema->Columns.size(), 1u);
    EXPECT_EQ(info.Schema->Columns[0].Name, "plan");
    EXPECT_EQ(Rest(loop, *query), "batch:\nProject x\n  Scan t\nend:0\n");
}

// Each way an answer fails gives its kind, the status and the text.
TEST(QdbcClient, ReportsEachFailure) {
    const std::string schema = "event: schema\ndata: <struct (x i64)>\n\nevent: rows\ndata: x\ndata: 1\ndata: \n\n";
    struct TCase {
        std::string Name;
        TScript Script;
        // The events before the error.
        std::string Events;
        EErrorKind Kind;
        int Status;
        std::string Message;
    };
    const std::vector<TCase> cases{
        {"400", {.Status = 400, .ContentType = "text/plain", .Chunks = {"syntax error at 1:8\n"}}, "",
            EErrorKind::Server, 400, "syntax error at 1:8\n"},
        {"503", {.Status = 503, .ContentType = "text/plain", .Chunks = {"no compute nodes"}}, "",
            EErrorKind::Unavailable, 503, "no compute nodes"},
        {"404", {.Status = 404, .ContentType = "text/plain", .Chunks = {"Not Found"}}, "",
            EErrorKind::Protocol, 404, "Not Found"},
        {"plain text", {.ContentType = "text/plain", .Chunks = {"x\n1\n"}}, "",
            EErrorKind::Protocol, 200, "the answer is not an event stream"},
        {"error event", {.Chunks = {schema, "event: error\ndata: division by zero\ndata: in row 7\n\n"},
            .LastChunk = false}, "start batch ", EErrorKind::Server, 200, "division by zero\nin row 7"},
        {"error first", {.Chunks = {"event: error\ndata: the answer has a carriage return\n\n"}, .LastChunk = false},
            "", EErrorKind::Server, 200, "the answer has a carriage return"},
        {"cut", {.Chunks = {schema}, .LastChunk = false}, "start batch ",
            EErrorKind::Transport, 200, "the answer ended before its end event"},
        {"no end event", {.Chunks = {schema}}, "start batch ",
            EErrorKind::Transport, 200, "the answer ended before its end event"},
        {"bad schema", {.Chunks = {"event: schema\ndata: <struct>\n\n"}}, "",
            EErrorKind::Protocol, 200, "the schema event: the row type is not a struct of columns"},
        {"bad rows", {.Chunks = {"event: schema\ndata: <struct (x i64)>\n\nevent: rows\ndata: y\ndata: 1\ndata: \n\n"}},
            "start ", EErrorKind::Protocol, 200, "a rows event: the rows do not begin with the column names of the schema"},
        {"bad end", {.Chunks = {schema, "event: end\ndata: {\"rows\":-1}\n\n"}}, "start batch ",
            EErrorKind::Protocol, 200, "the end event: \"rows\" is not a count"},
        {"bad progress", {.Chunks = {schema, "event: progress\ndata: {\"window_bound\":0}\n\n"}}, "start batch ",
            EErrorKind::Protocol, 200, "a progress event: \"window_bound\" is not a bound"},
        {"second schema", {.Chunks = {schema, "event: schema\ndata: <struct (x i64)>\n\n"}}, "start batch ",
            EErrorKind::Protocol, 200, "a schema event after the first event"},
        {"bad timing", {.Chunks = {schema}, .PlanningSeconds = "fast"}, "",
            EErrorKind::Protocol, 200, "a timing header is not a number"},
        // The timing headers mark an executed answer, which begins with its schema.
        {"no schema", {.Chunks = {"event: rows\ndata: x\ndata: 1\ndata: \n\n"}, .PlanningSeconds = "0.25"}, "",
            EErrorKind::Protocol, 200, "an executed answer without a schema event"},
    };
    for (const auto& c : cases) {
        TLoop loop;
        TScriptedServer server(loop, c.Script);
        TClient client(loop.Poller(), {.Endpoints = {server.Endpoint()}});
        auto query = Await(loop, client.Query("SELECT x"));
        ASSERT_TRUE(query.has_value()) << c.Name << ": " << ToString(query.error());
        std::string events;
        while (true) {
            const auto event = Await(loop, query->Next());
            if (!event) {
                EXPECT_EQ(events, c.Events) << c.Name;
                EXPECT_EQ(event.error().Kind, c.Kind) << c.Name << ": " << ToString(event.error());
                EXPECT_EQ(event.error().Status, c.Status) << c.Name;
                EXPECT_EQ(event.error().Message, c.Message) << c.Name;
                EXPECT_EQ(event.error().Endpoint, EndpointName(server)) << c.Name;
                break;
            }
            ASSERT_FALSE(std::holds_alternative<TEnd>(*event)) << c.Name;
            events += std::holds_alternative<TStart>(*event) ? "start " : "batch ";
        }
        EXPECT_THROW(query->Next(), std::logic_error) << c.Name;
    }
}

// coroio reports bad HTTP and a closed connection alike; the client tells them apart.
TEST(QdbcClient, TellsBadHttpFromAClosedConnection) {
    const std::vector<std::tuple<std::string, EErrorKind, std::string>> cases{
        {"SSH-2.0-OpenSSH_9.9\r\n\r\n", EErrorKind::Protocol,
            "bad HTTP: Invalid HTTP status line: 'SSH-2.0-OpenSSH_9.9'"},
        {"HTTP/1.1 200 OK\r\n", EErrorKind::Transport, "the connection closed before the answer"},
    };
    for (const auto& [reply, kind, message] : cases) {
        TLoop loop;
        TRawServer server(loop, reply);
        TClient client(loop.Poller(), {.Endpoints = {server.Endpoint()}});
        auto query = Await(loop, client.Query("SELECT 1"));
        ASSERT_TRUE(query.has_value()) << ToString(query.error());
        const auto event = Await(loop, query->Next());
        ASSERT_FALSE(event.has_value());
        EXPECT_EQ(event.error().Kind, kind) << ToString(event.error());
        EXPECT_EQ(event.error().Status, 0);
        EXPECT_EQ(event.error().Message, message);
    }
}

// Destroying a pending Next() closes the connection: the server sees the hang-up, by which qdbd
// cancels the query, and the next Next() reports the cancel.
TEST(QdbcClient, ADestroyedNextCancelsTheQuery) {
    TLoop loop;
    TScriptedServer server(loop, {.Chunks = {"event: schema\ndata: <struct (x i64)>\n\n"}, .LastChunk = false, .WaitHangUp = true});
    TClient client(loop.Poller(), {.Endpoints = {server.Endpoint()}});
    auto query = Await(loop, client.Query("SELECT x"));
    ASSERT_TRUE(query.has_value()) << ToString(query.error());
    ASSERT_TRUE(Await(loop, query->Next()).has_value());
    {
        const auto pending = query->Next();
        ASSERT_FALSE(pending.done());
        EXPECT_THROW(query->Next(), std::logic_error);
    }
    RunUntil(loop, [&] {
        return server.HungUp;
    });
    const auto cancelled = Await(loop, query->Next());
    ASSERT_FALSE(cancelled.has_value());
    EXPECT_EQ(cancelled.error().Kind, EErrorKind::Cancelled);
    EXPECT_THROW(query->Next(), std::logic_error);
}

// A query owns its connection, so it reads on after its client has gone.
TEST(QdbcClient, AQueryOutlivesItsClient) {
    TLoop loop;
    TScriptedServer server(loop, {.Chunks = {Sample}});
    std::optional<TQuery> query;
    {
        TClient client(loop.Poller(), {.Endpoints = {server.Endpoint()}});
        auto connected = Await(loop, client.Query("SELECT 1"));
        ASSERT_TRUE(connected.has_value()) << ToString(connected.error());
        query.emplace(std::move(*connected));
    }
    const auto start = Await(loop, query->Next());
    ASSERT_TRUE(start.has_value()) << ToString(start.error());
    EXPECT_EQ(Rest(loop, *query), SampleRest);
}

// A query destroyed before its first Next() hangs up too, so qdbd cancels it.
TEST(QdbcClient, AQueryDestroyedBeforeItsFirstNextHangsUp) {
    TLoop loop;
    TScriptedServer server(loop, {.Chunks = {"event: schema\ndata: <struct (x i64)>\n\n"}, .LastChunk = false,
        .WaitHangUp = true});
    TClient client(loop.Poller(), {.Endpoints = {server.Endpoint()}});
    {
        const auto query = Await(loop, client.Query("SELECT x"));
        ASSERT_TRUE(query.has_value()) << ToString(query.error());
        RunUntil(loop, [&] {
            return server.Waiting;
        });
    }
    RunUntil(loop, [&] {
        return server.HungUp;
    });
}

// A query takes the next endpoint only when it cannot connect; once connected, the answer is the
// answer, a 503 too.
TEST(QdbcClient, TakesTheNextEndpointOnlyWhenAConnectFails) {
    TLoop loop;
    const TEndpoint closed = Loopback(UnusedPort());
    const TEndpoint closedToo = Loopback(UnusedPort());
    TScriptedServer server(loop, {.Chunks = {Sample}});
    TScriptedServer unavailable(loop, {.Status = 503, .ContentType = "text/plain", .Chunks = {"no compute nodes"}});

    TClient fallback(loop.Poller(), {.Endpoints = {closed, server.Endpoint()}});
    auto query = Await(loop, fallback.Query("SELECT 1"));
    ASSERT_TRUE(query.has_value()) << ToString(query.error());
    const auto start = Await(loop, query->Next());
    ASSERT_TRUE(start.has_value()) << ToString(start.error());
    EXPECT_EQ(std::get<TStart>(*start).Endpoint, EndpointName(server));

    TClient busy(loop.Poller(), {.Endpoints = {unavailable.Endpoint(), server.Endpoint()}});
    auto busyQuery = Await(loop, busy.Query("SELECT 1"));
    ASSERT_TRUE(busyQuery.has_value()) << ToString(busyQuery.error());
    const auto refused = Await(loop, busyQuery->Next());
    ASSERT_FALSE(refused.has_value());
    EXPECT_EQ(refused.error().Kind, EErrorKind::Unavailable);
    EXPECT_EQ(refused.error().Endpoint, EndpointName(unavailable));
    EXPECT_EQ(server.Requests, 1);

    TClient none(loop.Poller(), {.Endpoints = {closed, closedToo}});
    const auto failed = Await(loop, none.Query("SELECT 1"));
    ASSERT_FALSE(failed.has_value());
    EXPECT_EQ(failed.error().Kind, EErrorKind::Transport);
    EXPECT_EQ(failed.error().Code, std::errc::connection_refused);
    EXPECT_EQ(failed.error().Endpoint, EndpointName(closedToo));
    for (const auto& endpoint : {closed, closedToo}) {
        EXPECT_NE(failed.error().Message.find(EndpointName(endpoint) + ": "), std::string::npos)
            << failed.error().Message;
    }
}

// An answer that has sent its schema and then nothing more, until the client hangs up.
const TScript Stalled{.Chunks = {"event: schema\ndata: <struct (x i64)>\n\n"}, .LastChunk = false, .WaitHangUp = true};

// Cancel() closes the connection at once without a pending Next(), else a step later, when the
// pending Next() has ended; qdbd cancels a query whose client hangs up. After the end it does nothing.
TEST(QdbcClient, CancelEndsTheQuery) {
    for (const bool pending : {false, true}) {
        TLoop loop;
        TScriptedServer server(loop, Stalled);
        TClient client(loop.Poller(), {.Endpoints = {server.Endpoint()}});
        auto query = Await(loop, client.Query("SELECT x"));
        ASSERT_TRUE(query.has_value()) << ToString(query.error());
        RunUntil(loop, [&] {
            return server.Waiting;
        });
        std::expected<TEvent, TError> cancelled;
        if (pending) {
            ASSERT_TRUE(Await(loop, query->Next()).has_value());
            auto next = query->Next();
            query->Cancel();
            // Not resumed inside Cancel().
            EXPECT_FALSE(next.done());
            cancelled = Await(loop, std::move(next));
        } else {
            query->Cancel();
            cancelled = Await(loop, query->Next());
        }
        RunUntil(loop, [&] {
            return server.HungUp;
        });
        ASSERT_FALSE(cancelled.has_value()) << pending;
        EXPECT_EQ(ToString(cancelled.error()), "Cancelled: the query was cancelled");
        EXPECT_THROW(query->Next(), std::logic_error);
        query->Cancel();
    }

    {
        TLoop loop;
        TScriptedServer server(loop, {.Chunks = {Sample}});
        TClient client(loop.Poller(), {.Endpoints = {server.Endpoint()}});
        auto query = Await(loop, client.Query("SELECT 1"));
        ASSERT_TRUE(query.has_value()) << ToString(query.error());
        ASSERT_TRUE(Await(loop, query->Next()).has_value());
        EXPECT_EQ(Rest(loop, *query), SampleRest);
        query->Cancel();
        EXPECT_THROW(query->Next(), std::logic_error);
    }

    // A read that fails in the loop step of the Cancel() still gives Cancelled: the poll runs the
    // timer that cancels, and then the read wakes to the peer's close.
    TLoop loop;
    const int listener = socket(AF_INET, SOCK_STREAM, 0);
    sockaddr_in address = LoopbackAddress(0);
    ASSERT_EQ(bind(listener, reinterpret_cast<sockaddr*>(&address), sizeof(address)), 0);
    ASSERT_EQ(listen(listener, 1), 0);
    TClient client(loop.Poller(), {.Endpoints = {Loopback(LocalPort(listener))}});
    auto query = Await(loop, client.Query("SELECT x"));
    ASSERT_TRUE(query.has_value()) << ToString(query.error());
    const int peer = accept(listener, nullptr, nullptr);
    const std::string schema = "event: schema\ndata: <struct (x i64)>\n\n";
    std::ostringstream answer;
    answer << "HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\nTransfer-Encoding: chunked\r\n\r\n"
        << std::hex << schema.size() << "\r\n" << schema << "\r\n";
    ASSERT_EQ(write(peer, answer.str().data(), answer.str().size()), static_cast<ssize_t>(answer.str().size()));
    ASSERT_TRUE(Await(loop, query->Next()).has_value());
    auto next = query->Next();
    shutdown(peer, SHUT_WR);
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    auto cancel = [](NNet::TPollerBase& poller, TQuery& query) -> NNet::TFuture<void> {
        co_await poller.Sleep(NNet::TTime{});
        query.Cancel();
    }(loop.Poller(), *query);
    loop.Step();
    ASSERT_TRUE(cancel.done());
    const auto cancelled = Await(loop, std::move(next));
    ASSERT_FALSE(cancelled.has_value());
    EXPECT_EQ(ToString(cancelled.error()), "Cancelled: the query was cancelled");
    close(peer);
    close(listener);
}

// Timeout counts from Query() and bounds its connects too; its expiry cancels the query.
TEST(QdbcClient, ReportsATimeout) {
    TLoop loop;
    TScriptedServer server(loop, Stalled);
    TClient client(loop.Poller(), {.Endpoints = {server.Endpoint()}});
    const auto begin = std::chrono::steady_clock::now();
    auto query = Await(loop, client.Query("SELECT x", {.Timeout = std::chrono::milliseconds(200)}));
    ASSERT_TRUE(query.has_value()) << ToString(query.error());
    ASSERT_TRUE(Await(loop, query->Next()).has_value());
    const auto timedOut = Await(loop, query->Next());
    EXPECT_GE(std::chrono::steady_clock::now() - begin, std::chrono::milliseconds(200));
    ASSERT_FALSE(timedOut.has_value());
    EXPECT_EQ(timedOut.error().Kind, EErrorKind::Timeout);
    EXPECT_EQ(timedOut.error().Status, 200);
    EXPECT_EQ(timedOut.error().Message, "the timeout of 200 ms ran out");
    EXPECT_EQ(timedOut.error().Endpoint, EndpointName(server));
    RunUntil(loop, [&] {
        return server.HungUp;
    });

    // The connect to a full listener would take the default ConnectTimeout of 10 s; the next
    // endpoint is not tried.
    const TFullListener full;
    TClient fallback(loop.Poller(), {.Endpoints = {full.Endpoint(), server.Endpoint()}});
    const auto connectBegin = std::chrono::steady_clock::now();
    const auto failed = Await(loop, fallback.Query("SELECT 1", {.Timeout = std::chrono::milliseconds(100)}));
    EXPECT_LT(std::chrono::steady_clock::now() - connectBegin, std::chrono::seconds(5));
    ASSERT_FALSE(failed.has_value());
    EXPECT_EQ(ToString(failed.error()), "Timeout: the timeout of 100 ms ran out");
    EXPECT_EQ(failed.error().Endpoint, EndpointName(full.Endpoint()));
    EXPECT_EQ(server.Requests, 1);
}

// IdleTimeout bounds each wait of a Next(): a peer that is not HTTP, as the actor port of qdbd,
// never answers. The clock does not run between the Next() calls.
TEST(QdbcClient, ReportsAnIdleTimeout) {
    TLoop loop;
    const std::chrono::milliseconds idle{100};
    TRawServer silent(loop, std::nullopt);
    TClient client(loop.Poller(), {.Endpoints = {silent.Endpoint()}});
    auto query = Await(loop, client.Query("SELECT 1", {.IdleTimeout = idle}));
    ASSERT_TRUE(query.has_value()) << ToString(query.error());
    const auto timedOut = Await(loop, query->Next());
    ASSERT_FALSE(timedOut.has_value());
    EXPECT_EQ(timedOut.error().Kind, EErrorKind::Timeout);
    EXPECT_EQ(timedOut.error().Status, 0);
    EXPECT_EQ(timedOut.error().Message, "the idle timeout of 100 ms ran out");
    EXPECT_EQ(timedOut.error().Endpoint, EndpointName(silent.Endpoint()));
    RunUntil(loop, [&] {
        return silent.Closed;
    });

    TScriptedServer server(loop, Stalled);
    TClient stalled(loop.Poller(), {.Endpoints = {server.Endpoint()}});
    query = Await(loop, stalled.Query("SELECT x", {.IdleTimeout = idle}));
    ASSERT_TRUE(query.has_value()) << ToString(query.error());
    ASSERT_TRUE(Await(loop, query->Next()).has_value());
    const auto held = std::chrono::steady_clock::now() + 3 * idle;
    RunUntil(loop, [&] {
        return std::chrono::steady_clock::now() >= held;
    });
    const auto begin = std::chrono::steady_clock::now();
    const auto later = Await(loop, query->Next());
    EXPECT_GE(std::chrono::steady_clock::now() - begin, idle);
    ASSERT_FALSE(later.has_value());
    EXPECT_EQ(ToString(later.error()), "Timeout 200: the idle timeout of 100 ms ran out");
}

// A connect that does not complete within ConnectTimeout is a Timeout, and the query takes the next
// endpoint.
TEST(QdbcClient, ReportsAConnectTimeout) {
    TLoop loop;
    const TFullListener full;
    TScriptedServer server(loop, {.Chunks = {Sample}});
    const std::chrono::milliseconds timeout{100};

    TClient client(loop.Poller(), {.Endpoints = {full.Endpoint()}, .ConnectTimeout = timeout});
    const auto failed = Await(loop, client.Query("SELECT 1"));
    ASSERT_FALSE(failed.has_value());
    EXPECT_EQ(failed.error().Kind, EErrorKind::Timeout) << ToString(failed.error());
    EXPECT_EQ(failed.error().Code, std::errc::timed_out);
    EXPECT_EQ(failed.error().Endpoint, EndpointName(full.Endpoint()));
    EXPECT_EQ(failed.error().Message,
        "no endpoint connects: " + EndpointName(full.Endpoint()) + ": the connect timeout of 100 ms ran out");

    TClient fallback(loop.Poller(), {.Endpoints = {full.Endpoint(), server.Endpoint()}, .ConnectTimeout = timeout});
    auto query = Await(loop, fallback.Query("SELECT 1"));
    ASSERT_TRUE(query.has_value()) << ToString(query.error());
    const auto start = Await(loop, query->Next());
    ASSERT_TRUE(start.has_value()) << ToString(start.error());
    EXPECT_EQ(std::get<TStart>(*start).Endpoint, EndpointName(server));
}

#ifdef QDB_TEST_QDBD

namespace {

// A qdbd of one node on loopback ports over the tables of a regression suite; its output goes to
// a log file, which a failed test prints.
class TQdbd {
public:
    explicit TQdbd(std::string data = QDB_TEST_DATA_DIR "/regtest/cases/decimal_parquet/tables")
        : Data_(std::move(data))
        , Log_(std::filesystem::temp_directory_path() / ("test_qdbc_qdbd_" + std::to_string(getpid()) + ".log"))
    {
        Start();
    }

    TQdbd(const TQdbd&) = delete;
    TQdbd& operator=(const TQdbd&) = delete;

    ~TQdbd() {
        Stop();
        std::filesystem::remove(Log_);
    }

    // Starts it on other ports: another process may take a probed port before qdbd binds it.
    void Restart() {
        Stop();
        Start();
    }

    const TEndpoint& Endpoint() const {
        return Http_;
    }

    const TEndpoint& ActorEndpoint() const {
        return Actor_;
    }

    std::string Log() const {
        std::ifstream in(Log_);
        return std::string(std::istreambuf_iterator<char>(in), {});
    }

    bool Exited() {
        if (Pid_ != 0 && waitpid(Pid_, nullptr, WNOHANG) == Pid_) {
            Pid_ = 0;
        }
        return Pid_ == 0;
    }

private:
    void Start() {
        Http_ = Loopback(UnusedPort());
        Actor_ = Loopback(UnusedPort());
        std::vector<std::string> args{QDB_TEST_QDBD, "--http-host", "127.0.0.1", "--http-port",
            std::to_string(Http_.Port), "--actor-host", "127.0.0.1", "--node", EndpointName(Actor_) + ":1",
            "--node-id", "1", "--leader-id", "1", "--data", Data_};
        std::vector<char*> argv;
        for (auto& arg : args) {
            argv.push_back(arg.data());
        }
        argv.push_back(nullptr);
        posix_spawn_file_actions_t actions;
        posix_spawn_file_actions_init(&actions);
        posix_spawn_file_actions_addopen(&actions, STDOUT_FILENO, Log_.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
        posix_spawn_file_actions_adddup2(&actions, STDOUT_FILENO, STDERR_FILENO);
        const int error = posix_spawn(&Pid_, argv[0], &actions, nullptr, argv.data(), environ);
        posix_spawn_file_actions_destroy(&actions);
        if (error != 0) {
            Pid_ = 0;
            throw std::system_error(error, std::generic_category(), "posix_spawn qdbd");
        }
    }

    void Stop() {
        if (Pid_ != 0) {
            kill(Pid_, SIGTERM);
            waitpid(Pid_, nullptr, 0);
            Pid_ = 0;
        }
    }

    const std::string Data_;
    TEndpoint Http_;
    TEndpoint Actor_;
    std::filesystem::path Log_;
    pid_t Pid_ = 0;
};

// Waits until qdbd listens and has its compute node, as a query sees them; starts it once more if
// it has lost a port.
bool WaitReady(TLoop& loop, TQdbd& qdbd) {
    bool restarted = false;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(60);
    while (std::chrono::steady_clock::now() < deadline) {
        if (qdbd.Exited()) {
            if (restarted || qdbd.Log().find("Cannot listen") == std::string::npos) {
                return false;
            }
            restarted = true;
            qdbd.Restart();
        }
        TClient client(loop.Poller(), {.Endpoints = {qdbd.Endpoint()}});
        auto query = Await(loop, client.Query("SELECT 1 AS x"));
        if (query) {
            const auto start = Await(loop, query->Next());
            if (start) {
                return Rest(loop, *query) == "batch:\n1\nend:1\n";
            }
            if (start.error().Kind != EErrorKind::Unavailable) {
                ADD_FAILURE() << ToString(start.error());
                return false;
            }
        } else if (query.error().Code != std::errc::connection_refused) {
            ADD_FAILURE() << ToString(query.error());
            return false;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
    return false;
}

// A JSON file of the regression suites.
NJson::TJson ReadJson(const std::string& path) {
    std::ifstream in(path);
    NJson::TTokenStream tokens(in);
    auto json = NJson::TParser().Parse(tokens);
    if (!json) {
        throw std::runtime_error(path + ": " + json.error().ToString());
    }
    return std::move(*json);
}

NJson::IValue& Member(NJson::IValue& object, const std::string& key) {
    auto* value = object.As<NJson::TObject>()->Get(key);
    if (!value) {
        throw std::runtime_error("no member " + key);
    }
    return *value;
}

// A directory of stream tables, removed with it: `sensors` of the synthetic suite, written as its
// runner reads the fixture, and `endless`, two partitions of 1000 rows per second of event time.
class TStreamTables {
public:
    TStreamTables()
        : Dir_(std::filesystem::temp_directory_path() / ("test_qdbc_streams_" + std::to_string(getpid())))
    {
        std::filesystem::create_directories(Dir_);
        auto suite = ReadJson(QDB_TEST_DATA_DIR "/regtest/cases/synthetic/suite.json");
        std::string sensors = "[synthetic]\n";
        for (const auto& [key, value] : Member(Member(Member(*suite.Root(), "fixtures"), "sensors"), "synthetic")
            .As<NJson::TObject>()->Members)
        {
            const auto* integer = value->As<NJson::TInteger>();
            sensors += key + " = " + (integer ? std::to_string(integer->Value) : value->As<NJson::TString>()->Value) + "\n";
        }
        std::ofstream(Dir_ / "sensors.synthetic") << sensors;
        std::ofstream(Dir_ / "endless.synthetic") << "[synthetic]\npartitions = 2\nrows = 1000000000000\nrate = 1000\n"
            "time = ts\ncolumns = part partition, v i64 0 9\n";
    }

    TStreamTables(const TStreamTables&) = delete;
    TStreamTables& operator=(const TStreamTables&) = delete;

    ~TStreamTables() {
        std::filesystem::remove_all(Dir_);
    }

    std::string Dir() const {
        return Dir_.string();
    }

private:
    std::filesystem::path Dir_;
};

} // namespace

// The client against the server it is for: values of each kind, several batches, a plan, and the
// errors before and after the answer's headers.
TEST(QdbcQdbd, AnswersQueries) {
    TQdbd qdbd;
    TLoop loop;
    ASSERT_TRUE(WaitReady(loop, qdbd)) << qdbd.Log();
    TClient client(loop.Poller(), {.Endpoints = {Loopback(UnusedPort()), qdbd.Endpoint()}});

    auto query = Await(loop, client.Query("SELECT id, d9, d38, s FROM decimals ORDER BY id LIMIT 4"));
    ASSERT_TRUE(query.has_value()) << ToString(query.error());
    auto start = Await(loop, query->Next());
    ASSERT_TRUE(start.has_value()) << ToString(start.error());
    std::vector<std::pair<std::string, std::string>> columns;
    for (const auto& column : std::get<TStart>(*start).Schema->Columns) {
        columns.emplace_back(column.Name, NQdb::PrintTypeText(column.Type));
    }
    EXPECT_EQ(columns, (std::vector<std::pair<std::string, std::string>>{{"id", "i32"},
        {"d9", "<named Nullable [<named DECIMAL [9 2]>]>"}, {"d38", "<named Nullable [<named DECIMAL [38 6]>]>"},
        {"s", "string"}}));
    auto batch = Await(loop, query->Next());
    ASSERT_TRUE(batch.has_value()) << ToString(batch.error());
    const auto& rows = std::get<TBatch>(*batch).RowSet();
    ASSERT_EQ(rows.RowCount, 4);
    EXPECT_TRUE(IsNull(rows.Columns[1], 0));
    EXPECT_EQ(Value<int64_t>(rows.Columns[1], 3), -304);
    const __int128 d38 = static_cast<__int128>(123456789012345678) * 1'000'000'000'000 + 901234567893;
    EXPECT_TRUE(Value<__int128>(rows.Columns[2], 3) == -d38);
    EXPECT_EQ(String(rows.Columns[3], 1), "item-1-bbbbbbbbbbbbbbbb");
    auto end = Await(loop, query->Next());
    ASSERT_TRUE(end.has_value()) << ToString(end.error());
    EXPECT_EQ(std::get<TEnd>(*end).Rows, 4u);

    query = Await(loop, client.Query("SELECT DATE '2026-01-02' AS day, TIMESTAMP '2026-01-02 03:04:05.123456' AS ts, "
        "INTERVAL '1' DAY AS iv, 'a,\"b\"' AS q, 'NULL' AS t, NULL AS n, true AS b, 2.5 AS f"));
    ASSERT_TRUE(query.has_value()) << ToString(query.error());
    ASSERT_TRUE(Await(loop, query->Next()).has_value());
    batch = Await(loop, query->Next());
    ASSERT_TRUE(batch.has_value()) << ToString(batch.error());
    const auto& values = std::get<TBatch>(*batch).RowSet();
    ASSERT_EQ(values.RowCount, 1);
    EXPECT_EQ(Value<int32_t>(values.Columns[0], 0), 20455);
    EXPECT_EQ(Value<int64_t>(values.Columns[1], 0), 1767323045123456);
    EXPECT_EQ(Value<int64_t>(values.Columns[2], 0), NQdb::MicrosPerDay);
    EXPECT_EQ(String(values.Columns[3], 0), "a,\"b\"");
    EXPECT_EQ(String(values.Columns[4], 0), "NULL");
    EXPECT_FALSE(IsNull(values.Columns[4], 0));
    EXPECT_TRUE(IsNull(values.Columns[5], 0));
    EXPECT_EQ(values.Columns[6].Data[0] & 1, 1);
    EXPECT_EQ(Value<double>(values.Columns[7], 0), 2.5);
    ASSERT_TRUE(Await(loop, query->Next()).has_value());

    // A DATE aggregate keeps its days in an i64. qdbd writes the NULL string as an empty field (#711).
    query = Await(loop, client.Query("SELECT MAX(DATE '2026-01-02') AS day, MAX(CASE WHEN id < 0 THEN s END) AS ns "
        "FROM decimals"));
    ASSERT_TRUE(query.has_value()) << ToString(query.error());
    start = Await(loop, query->Next());
    ASSERT_TRUE(start.has_value()) << ToString(start.error());
    EXPECT_EQ(NQdb::PrintTypeText(std::get<TStart>(*start).Schema->Columns[0].Type),
        "<named Nullable [<named DATE [i64]>]>");
    batch = Await(loop, query->Next());
    ASSERT_TRUE(batch.has_value()) << ToString(batch.error());
    const auto& aggregates = std::get<TBatch>(*batch).RowSet();
    ASSERT_EQ(aggregates.RowCount, 1);
    EXPECT_EQ(Value<int64_t>(aggregates.Columns[0], 0), 20455);
    EXPECT_FALSE(IsNull(aggregates.Columns[1], 0));
    EXPECT_EQ(String(aggregates.Columns[1], 0), "");
    ASSERT_TRUE(Await(loop, query->Next()).has_value());

    // 65536 rows come in several batches.
    query = Await(loop, client.Query("SELECT a.id AS x FROM decimals a, decimals b"));
    ASSERT_TRUE(query.has_value()) << ToString(query.error());
    ASSERT_TRUE(Await(loop, query->Next()).has_value());
    uint64_t rowCount = 0;
    int64_t sum = 0;
    size_t batches = 0;
    while (true) {
        auto event = Await(loop, query->Next());
        ASSERT_TRUE(event.has_value()) << ToString(event.error());
        if (const auto* last = std::get_if<TEnd>(&*event)) {
            EXPECT_EQ(last->Rows, rowCount);
            break;
        }
        const auto& part = std::get<TBatch>(*event).RowSet();
        ++batches;
        rowCount += static_cast<uint64_t>(part.RowCount);
        for (int64_t row = 0; row < part.RowCount; ++row) {
            sum += Value<int32_t>(part.Columns[0], static_cast<size_t>(row));
        }
    }
    EXPECT_EQ(rowCount, 65536u);
    EXPECT_EQ(sum, 256 * (255 * 256 / 2));
    EXPECT_GT(batches, 1u);

    query = Await(loop, client.Query("EXPLAIN SELECT id FROM decimals"));
    ASSERT_TRUE(query.has_value()) << ToString(query.error());
    start = Await(loop, query->Next());
    ASSERT_TRUE(start.has_value()) << ToString(start.error());
    EXPECT_FALSE(std::get<TStart>(*start).Executed);
    batch = Await(loop, query->Next());
    ASSERT_TRUE(batch.has_value()) << ToString(batch.error());
    EXPECT_NE(String(std::get<TBatch>(*batch).RowSet().Columns[0], 0).find("project"), std::string_view::npos);
    end = Await(loop, query->Next());
    ASSERT_TRUE(end.has_value()) << ToString(end.error());
    EXPECT_EQ(std::get<TEnd>(*end).Rows, 0u);

    query = Await(loop, client.Query("SELEC 1"));
    ASSERT_TRUE(query.has_value()) << ToString(query.error());
    start = Await(loop, query->Next());
    ASSERT_FALSE(start.has_value());
    EXPECT_EQ(start.error().Kind, EErrorKind::Server);
    EXPECT_EQ(start.error().Status, 400);
    EXPECT_NE(start.error().Message.find("expected SELECT"), std::string::npos) << start.error().Message;

    // A carriage return cannot go in an event stream, so qdbd sends an `error` event.
    query = Await(loop, client.Query("SELECT 'a\rb' AS z"));
    ASSERT_TRUE(query.has_value()) << ToString(query.error());
    start = Await(loop, query->Next());
    ASSERT_FALSE(start.has_value());
    EXPECT_EQ(start.error().Kind, EErrorKind::Server);
    EXPECT_EQ(start.error().Status, 200);
    EXPECT_NE(start.error().Message.find("carriage return"), std::string::npos) << start.error().Message;
}

// A HOP query over a stream: its windows equal the golden of the synthetic suite, and each progress
// event comes after every window below its bound. An endless stream is cancelled after three
// progress events, and qdbd frees its query.
TEST(QdbcQdbd, FollowsAndCancelsAStream) {
    const TStreamTables tables;
    TQdbd qdbd(tables.Dir());
    TLoop loop;
    ASSERT_TRUE(WaitReady(loop, qdbd)) << qdbd.Log();
    TClient client(loop.Poller(), {.Endpoints = {qdbd.Endpoint()}});

    std::ifstream sqlFile(QDB_TEST_DATA_DIR "/regtest/cases/synthetic/hop_windows.sql");
    std::string sql(std::istreambuf_iterator<char>(sqlFile), {});
    auto golden = ReadJson(QDB_TEST_DATA_DIR "/regtest/goldens/synthetic/hop_windows.result.json");
    std::vector<std::string> expected;
    for (auto* row : Member(*golden.Root(), "rows").As<NJson::TArray>()->Elements) {
        std::string line;
        for (auto* value : row->As<NJson::TArray>()->Elements) {
            line += (line.empty() ? "" : "|") + value->As<NJson::TString>()->Value;
        }
        expected.push_back(line);
    }
    // The rows of the windows that start below a bound, in the timestamp text of window_start.
    const auto below = [](const std::vector<std::string>& rows, int64_t bound) {
        const auto text = NQdb::FormatTimestamp(bound);
        return std::ranges::count_if(rows, [&](const std::string& row) {
            return row.substr(0, row.find('|')) < text;
        });
    };
    auto query = Await(loop, client.Query(sql));
    ASSERT_TRUE(query.has_value()) << ToString(query.error());
    ASSERT_TRUE(Await(loop, query->Next()).has_value());
    std::vector<std::string> rows;
    int64_t bound = 0;
    while (true) {
        auto event = Await(loop, query->Next());
        ASSERT_TRUE(event.has_value()) << ToString(event.error());
        if (const auto* batch = std::get_if<TBatch>(&*event)) {
            std::istringstream lines(BatchText(*batch));
            for (std::string line; std::getline(lines, line);) {
                rows.push_back(line);
            }
        } else if (const auto* progress = std::get_if<TProgress>(&*event)) {
            EXPECT_GT(progress->WindowBound, bound);
            bound = progress->WindowBound;
            EXPECT_EQ(below(rows, bound), below(expected, bound)) << bound;
        } else {
            break;
        }
    }
    std::ranges::sort(rows);
    std::ranges::sort(expected);
    EXPECT_EQ(rows, expected);

    const auto cancels = [&] {
        const auto log = qdbd.Log();
        size_t count = 0;
        for (size_t at = log.find("Query: cancelled"); at != std::string::npos; at = log.find("Query: cancelled", at + 1)) {
            ++count;
        }
        return count;
    };
    const size_t cancelsBefore = cancels();
    query = Await(loop, client.Query("SELECT window_start, count(*) AS n "
        "FROM HOP(endless, ts, INTERVAL '1' SECOND, INTERVAL '1' SECOND) GROUP BY window_start"));
    ASSERT_TRUE(query.has_value()) << ToString(query.error());
    ASSERT_TRUE(Await(loop, query->Next()).has_value());
    // The count of each window start, in microseconds.
    std::map<int64_t, int64_t> windows;
    bound = 0;
    for (int progressCount = 0; progressCount < 3;) {
        auto event = Await(loop, query->Next());
        ASSERT_TRUE(event.has_value()) << ToString(event.error());
        if (const auto* batch = std::get_if<TBatch>(&*event)) {
            const auto& part = batch->RowSet();
            for (int64_t row = 0; row < part.RowCount; ++row) {
                windows[Value<int64_t>(part.Columns[0], row)] += Value<int64_t>(part.Columns[1], row);
            }
            continue;
        }
        const auto& progress = std::get<TProgress>(*event);
        ASSERT_GT(progress.WindowBound, bound);
        bound = progress.WindowBound;
        ++progressCount;
        // Each second below the bound has closed with the rows of both partitions.
        ASSERT_EQ(bound % 1'000'000, 0);
        for (int64_t start = 0; start < bound; start += 1'000'000) {
            ASSERT_EQ(windows[start], 2000) << start;
        }
    }
    query->Cancel();
    const auto cancelled = Await(loop, query->Next());
    ASSERT_FALSE(cancelled.has_value());
    EXPECT_EQ(cancelled.error().Kind, EErrorKind::Cancelled);
    // The loop closes the socket.
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
    RunUntil(loop, [&] {
        return cancels() > cancelsBefore || std::chrono::steady_clock::now() >= deadline;
    });
    EXPECT_EQ(cancels(), cancelsBefore + 1) << qdbd.Log();
    query = Await(loop, client.Query("SELECT 1 AS x"));
    ASSERT_TRUE(query.has_value()) << ToString(query.error());
    ASSERT_TRUE(Await(loop, query->Next()).has_value());
    EXPECT_EQ(Rest(loop, *query), "batch:\n1\nend:1\n");
}

// The actor port of qdbd takes the request and never answers: the idle timeout ends the wait.
TEST(QdbcQdbd, TimesOutOnTheActorPort) {
    TQdbd qdbd;
    TLoop loop;
    ASSERT_TRUE(WaitReady(loop, qdbd)) << qdbd.Log();
    TClient client(loop.Poller(), {.Endpoints = {qdbd.ActorEndpoint()}});
    auto query = Await(loop, client.Query("SELECT 1", {.IdleTimeout = std::chrono::milliseconds(200)}));
    ASSERT_TRUE(query.has_value()) << ToString(query.error());
    const auto timedOut = Await(loop, query->Next());
    ASSERT_FALSE(timedOut.has_value());
    EXPECT_EQ(ToString(timedOut.error()), "Timeout: the idle timeout of 200 ms ran out");
}

#endif

int main(int argc, char** argv) {
    // Ignores SIGPIPE: a write to a socket that the other side has closed fails instead.
    NNet::TInitializer init;
    ::testing::InitGoogleTest(&argc, argv);
    return RUN_ALL_TESTS();
}
