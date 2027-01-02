#include "expected_result.h"
#include "query_answer.h"
#include "stage_kernel_test_util.h"
#include "test_types.h"
#include "test_util.h"
#include "test_worker_pool.h"

#include <qdbd/actors.h>
#include <qdbd/actors/compile_thread.h>
#include <qdbd/actors/local_scheduler.h>
#include <qdbd/actors/query.h>
#include <qdbd/actors/runtime_resources.h>
#include <qdbd/actors/scheduler.h>
#include <qdbd/messages.h>
#include <qdbd/scheduler/graph_cleaner.h>
#include <qdbd/sources/kafka/table.h>
#include <qdbd/time_source.h>

#include <qdb/catalog/external_module.h>
#include <qdb/compiler/query.h>
#include <qdb/io/table_cache.h>
#include <qdb/kernel/compiler.h>
#include <qdb/kernel/spec.h>
#include <qdb/plan/ops/source.h>
#include <qdb/plan/types/date.h>
#include <qdb/plan/types/type_text.h>
#include <qdb/scheduler/channel.h>
#include <qdb/scheduler/connections/local.h>
#include <qdb/scheduler/graph.h>
#include <qdb/scheduler/impl/threaded_scheduler.h>
#include <qdb/scheduler/lowering/task_factory.h>
#include <qdb/scheduler/tasks/hop.h>
#include <qdb/scheduler/tasks/runtime_adapter.h>

#include <qumir/error.h>
#include <qumir/parser/type.h>

#include <coroio/all.hpp>
#include <coroio/actors/pool_actorsystem.hpp>
#include <coroio/loop_pool.hpp>

#include <librdkafka/rdkafka.h>
#include <librdkafka/rdkafka_mock.h>

#include <arrow/api.h>

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <charconv>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <expected>
#include <filesystem>
#include <format>
#include <fstream>
#include <future>
#include <initializer_list>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <numeric>
#include <optional>
#include <ranges>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <tuple>
#include <unordered_set>
#include <vector>

using namespace NQdb;
using namespace NQdb::NKafka;
using namespace NQdb::NRemote;
using namespace NNet::NActors;
using NQumir::NAst::TFloatType;
using NQumir::NAst::TIntegerType;

namespace {

constexpr std::string_view EventsSchema = "<struct (ts i64) (user i32) (amount f64) (day <named DATE [i32]>)>";

// No cap on the dedup keys of a lane (stream:max_dedup_keys) but where a test sets one.
constexpr uint64_t AnyDedupKeys = std::numeric_limits<uint64_t>::max();

const std::string EventsFile = std::format(
    "[kafka]\n"
    "brokers = localhost:9092,localhost:9093\n"
    "topic = events\n"
    "codec = raw\n"
    "schema = {}\n",
    EventsSchema);

struct TEvent {
    int64_t Ts;
    int32_t User;
    double Amount;
    int32_t Day;
};

// Appends the bytes of each of `fields`, as the raw codec packs a row.
void Append(std::string& value, const auto&... fields) {
    (value.append(reinterpret_cast<const char*>(&fields), sizeof(fields)), ...);
}

std::string Pack(std::initializer_list<TEvent> events) {
    std::string value;
    for (const auto& event : events) {
        Append(value, event.Ts, event.User, event.Amount, event.Day);
    }
    return value;
}

template <typename T>
T At(const TRowSet& rows, size_t column, size_t row) {
    T value;
    std::memcpy(&value, rows.Columns[column].Data + row * sizeof(T), sizeof(T));
    return value;
}

std::expected<std::shared_ptr<const TKafkaTable>, NQumir::TError> LoadFile(std::string_view text) {
    TTempDir dir;
    const auto path = (dir.Path() / "t.kafka").string();
    std::ofstream(path) << text;
    return TKafkaTable::Load(path, nullptr);
}

std::string LoadError(std::string_view text) {
    auto table = LoadFile(text);
    return table ? std::string{} : table.error().what();
}

// A source of the rows of `schema` from the inboxes of `partitions`, with the columns and the codec
// a table of that schema gives its scans.
std::unique_ptr<ISource> MakeSource(
    std::string_view schema,
    std::vector<std::shared_ptr<TKafkaInbox>> partitions,
    std::optional<std::unordered_set<std::string>> restrictedColumns = std::nullopt,
    TLateness lateness = {},
    const std::optional<TDedup>& dedup = std::nullopt)
{
    const auto& fields = NQumir::NAst::TMaybeType<NQumir::NAst::TStructType>(
        ParseTypeText(TestTypes(), schema)).Cast()->Fields;
    auto codec = TRawCodec::Make(fields);
    if (!codec) {
        throw std::runtime_error(codec.error());
    }
    std::vector<int32_t> ids(partitions.size());
    std::ranges::iota(ids, 0);
    auto source = std::make_unique<TKafkaSource>(
        "t.kafka",
        "events",
        KafkaColumns(fields),
        restrictedColumns,
        std::make_shared<const TRawCodec>(std::move(*codec)),
        std::move(ids),
        [partitions](int32_t partition, TSourceWake) {
            return partitions.at(static_cast<size_t>(partition));
        },
        lateness, dedup);
    source->BindWake([](auto) {});
    return source;
}

// An inbox whose wakes count in `wakes`.
std::shared_ptr<TKafkaInbox> MakeInbox(std::shared_ptr<int> wakes = std::make_shared<int>()) {
    return std::make_shared<TKafkaInbox>(TKafkaReader::DefaultInboxBytes, [wakes](auto) {
        ++*wakes;
    }, [] {});
}

// Keeps the rows whose user, column 1, is 7; notes whether another column was decoded before it.
class TUserFilter final : public IScanFilter {
public:
    std::span<const int64_t> Columns() const override {
        return Columns_;
    }

    bool Begin(size_t rows, const uint8_t*) override {
        Selection_.assign(rows, 0);
        return true;
    }

    size_t Filter(TRowSet& batch) override {
        for (int64_t column = 0; column < batch.ColumnCount; ++column) {
            if (column != 1 && batch.Columns[column].Data) {
                OthersFirst = true;
            }
        }
        for (int64_t row = 0; row < batch.RowCount; ++row) {
            Selection_[static_cast<size_t>(row)] = At<int32_t>(batch, 1, static_cast<size_t>(row)) == 7;
        }
        return static_cast<size_t>(std::ranges::count(Selection_, 1));
    }

    const uint8_t* Selection() const override {
        return Selection_.data();
    }

    const uint64_t* Hashes() const override {
        return nullptr;
    }

    void Attach(TRowSet& batch) override {
        Kept = Selection_;
        batch.Selection = Kept.data();
    }

    bool OthersFirst = false;
    std::vector<uint8_t> Kept;

private:
    const std::vector<int64_t> Columns_{1};
    std::vector<uint8_t> Selection_;
};

} // namespace

TEST(KafkaTable, LoadsTheTableFile) {
    TTempDir dir;
    const auto path = (dir.Path() / "events.kafka").string();
    std::ofstream(path) << EventsFile;
    auto loaded = TKafkaTable::Load(path, nullptr);
    ASSERT_TRUE(loaded) << loaded.error().what();
    const auto& table = *loaded;
    EXPECT_EQ(table->Brokers(), "localhost:9092,localhost:9093");
    EXPECT_EQ(table->Topic(), "events");
    EXPECT_EQ(table->Path(), path);
    EXPECT_EQ(table->Stats(), nullptr);
    EXPECT_EQ(table->MakeLookupSource(), nullptr);
    EXPECT_TRUE(table->IsStream());

    auto& types = TestTypes();
    const auto schema = table->Schema(types);
    ASSERT_EQ(schema.Columns.size(), 4u);
    const std::vector<std::pair<std::string_view, NQumir::NAst::TTypePtr>> expected{
        {"ts", types.MakeInteger(TIntegerType::I64)},
        {"user", types.MakeInteger(TIntegerType::I32)},
        {"amount", types.MakeFloat(TFloatType::F64)},
        {"day", MakeDateType(types)},
    };
    for (size_t i = 0; i < expected.size(); ++i) {
        EXPECT_EQ(schema.Columns[i].Name, expected[i].first);
        EXPECT_EQ(schema.Columns[i].Type, expected[i].second) << expected[i].first;
    }
}

TEST(KafkaTable, RefusesColumnsThatAreNotFixedWidth) {
    for (const std::string_view type : {
        "<named Nullable [i64]>", "string", "bool", "<named DECIMAL [12 2]>", "<named DATE [i64]>", "i128",
        "<named INTERVAL [i64]>", "<named Nullable [<named TIMESTAMP [i64]>]>"})
    {
        const auto error = LoadError(std::format(
            "[kafka]\nbrokers = b:9092\ntopic = t\ncodec = raw\nschema = <struct (ts i64) (bad {})>\n", type));
        EXPECT_NE(error.find("column 'bad' has type"), std::string::npos) << type << ": " << error;
    }
}

TEST(KafkaTable, RefusesADuplicateColumn) {
    const auto error = LoadError("[kafka]\nbrokers = b:9092\ntopic = t\ncodec = raw\nschema = <struct (a i64) (b i8) (a i32)>\n");
    EXPECT_NE(error.find("column 'a' appears twice in the schema"), std::string::npos) << error;
}

TEST(KafkaTable, RefusesAMissingKey) {
    for (const std::string_view key : {"brokers", "topic", "codec", "schema"}) {
        std::string text;
        for (const auto line : std::views::split(std::string_view(EventsFile), '\n')) {
            if (!std::string_view(line).starts_with(key)) {
                text.append(std::string_view(line)).append("\n");
            }
        }
        const auto error = LoadError(text);
        EXPECT_NE(error.find(std::format("no value for '{}' in [kafka]", key)), std::string::npos) << error;
    }
}

TEST(KafkaTable, RefusesAnUnknownCodec) {
    std::string text(EventsFile);
    text.replace(text.find("codec = raw"), 11, "codec = json");
    const auto error = LoadError(text);
    EXPECT_NE(error.find("invalid value 'json' for 'codec': expected one of: raw"), std::string::npos) << error;
}

TEST(KafkaTable, RefusesAReadThatStartsAndEndsAtTheEnd) {
    const auto error = LoadError(std::string(EventsFile) + "start = latest\nend = latest\n");
    EXPECT_NE(error.find("'start = latest' with 'end = latest' in [kafka]: a read would always be empty"),
        std::string::npos) << error;
}

TEST(KafkaTable, RefusesBadEventTimeKeys) {
    const std::pair<std::string_view, std::string_view> cases[] = {
        {"lateness = -1", "invalid value '-1' for 'lateness'"},
        {"lateness = 1.5", "invalid value '1.5' for 'lateness'"},
        {"late = keep", "invalid value 'keep' for 'late': expected one of: drop, fail"},
        {"idle_timeout = -1", "invalid value '-1' for 'idle_timeout'"},
        {"end = latest\nidle_timeout = 100",
            "'idle_timeout' with 'end = latest' in [kafka]: a read that ends at its end offset is never idle"},
        {"dedup_ttl = 5", "'dedup_ttl' without 'dedup_key' in [kafka]: set both or neither"},
        {"dedup_key = name\ndedup_ttl = 5", "'dedup_key = name' in [kafka]: the schema has no such column"},
        {"dedup_key = amount\ndedup_ttl = 5",
            "'dedup_key = amount' in [kafka]: the column is f64, not an integer, a DATE or a TIMESTAMP"},
        {"lateness = 2", "no value for 'time' in [kafka]: 'lateness' and 'dedup_ttl' are in the units of its column"},
        {"time = amount", "'time = amount' in [kafka]: the column is f64, not an integer, a DATE or a TIMESTAMP"},
    };
    for (const auto& [line, expected] : cases) {
        const auto error = LoadError(std::format("{}{}\n", EventsFile, line));
        EXPECT_NE(error.find(expected), std::string::npos) << line << ": " << error;
    }
}

TEST(KafkaSource, DecodesSeveralRowsPerMessage) {
    auto inbox = MakeInbox();
    inbox->Push({{.Value = Pack({{1, 7, 1.5, 20000}, {2, 8, -2.25, 20001}})}});
    inbox->Push({{.Value = Pack({{3, 9, 0.125, 20002}})}});
    inbox->Finish();
    auto source = MakeSource(EventsSchema, {inbox});

    TRowSet rows;
    ASSERT_TRUE(source->Next(rows));
    ASSERT_EQ(rows.ColumnCount, 4);
    ASSERT_EQ(rows.RowCount, 3);
    EXPECT_EQ(rows.Selection, nullptr);
    for (size_t row = 0; row < 3; ++row) {
        EXPECT_EQ(At<int64_t>(rows, 0, row), static_cast<int64_t>(row + 1));
        EXPECT_EQ(At<int32_t>(rows, 1, row), static_cast<int32_t>(row + 7));
        EXPECT_EQ(At<int32_t>(rows, 3, row), static_cast<int32_t>(row + 20000));
    }
    EXPECT_EQ(At<double>(rows, 2, 1), -2.25);
    Release(&rows);
    EXPECT_FALSE(source->Next(rows));
    EXPECT_FALSE(source->Waiting());
}

TEST(KafkaSource, DecodesNarrowColumns) {
    auto inbox = MakeInbox();
    std::string value;
    Append(value, int8_t{-3}, uint16_t{65000}, 2.5f, uint64_t{1} << 63);
    Append(value, int8_t{127}, uint16_t{1}, -0.75f, uint64_t{5});
    inbox->Push({{.Value = value}});
    auto source = MakeSource("<struct (a i8) (b u16) (c f32) (d u64)>", {inbox});

    TRowSet rows;
    ASSERT_TRUE(source->Next(rows));
    ASSERT_EQ(rows.RowCount, 2);
    EXPECT_EQ(At<int8_t>(rows, 0, 0), -3);
    EXPECT_EQ(At<int8_t>(rows, 0, 1), 127);
    EXPECT_EQ(At<uint16_t>(rows, 1, 0), 65000);
    EXPECT_EQ(At<uint16_t>(rows, 1, 1), 1);
    EXPECT_EQ(At<float>(rows, 2, 0), 2.5f);
    EXPECT_EQ(At<float>(rows, 2, 1), -0.75f);
    EXPECT_EQ(At<uint64_t>(rows, 3, 0), uint64_t{1} << 63);
    EXPECT_EQ(At<uint64_t>(rows, 3, 1), 5u);
    Release(&rows);
}

TEST(KafkaSource, SkipsEmptyValues) {
    auto inbox = MakeInbox();
    inbox->Push({{.Value = ""}});
    inbox->Push({{.Value = Pack({{1, 7, 1.5, 20000}})}});
    inbox->Push({{.Value = ""}});
    auto source = MakeSource(EventsSchema, {inbox});
    TRowSet rows;
    ASSERT_TRUE(source->Next(rows));
    EXPECT_EQ(rows.RowCount, 1);
    Release(&rows);

    inbox->Push({{.Value = ""}});
    inbox->Finish();
    EXPECT_FALSE(source->Next(rows));
    EXPECT_FALSE(source->Waiting());
}

TEST(KafkaSource, RefusesAValueOfPartialRows) {
    auto inbox = MakeInbox();
    inbox->Push({{.Value = Pack({{1, 7, 1.5, 20000}}) + "x"}});
    auto source = MakeSource(EventsSchema, {inbox});
    TRowSet rows;
    try {
        source->Next(rows);
        FAIL() << "a value of 25 bytes passed";
    } catch (const NQumir::TError& error) {
        EXPECT_NE(std::string(error.what()).find("a message value of 25 bytes is not a whole number of 24-byte rows"),
            std::string::npos) << error.what();
    }
}

TEST(KafkaSource, ReadsTheRestrictedColumns) {
    auto inbox = MakeInbox();
    inbox->Push({{.Value = Pack({{1, 7, 1.5, 20000}, {2, 8, -2.25, 20001}})}});
    auto source = MakeSource(EventsSchema, {inbox}, std::unordered_set<std::string>{"amount", "ts"});

    const auto schema = source->Schema(TestTypes());
    ASSERT_EQ(schema.Columns.size(), 2u);
    EXPECT_EQ(schema.Columns[0].Name, "ts");
    EXPECT_EQ(schema.Columns[1].Name, "amount");
    TRowSet rows;
    ASSERT_TRUE(source->Next(rows));
    ASSERT_EQ(rows.ColumnCount, 2);
    ASSERT_EQ(rows.RowCount, 2);
    EXPECT_EQ(At<int64_t>(rows, 0, 1), 2);
    EXPECT_EQ(At<double>(rows, 1, 0), 1.5);
    EXPECT_EQ(At<double>(rows, 1, 1), -2.25);
    Release(&rows);
}

TEST(KafkaSource, FiltersBeforeItDecodesTheOtherColumns) {
    auto inbox = MakeInbox();
    auto source = MakeSource(EventsSchema, {inbox});
    TUserFilter filter;

    inbox->Push({{.Value = Pack({{1, 7, 1.5, 20000}, {2, 8, -2.25, 20001}, {3, 7, 4.0, 20002}})}});
    TRowSet rows;
    ASSERT_TRUE(source->NextFiltered(rows, filter));
    ASSERT_EQ(rows.RowCount, 3);
    ASSERT_EQ(rows.Selection, filter.Kept.data());
    EXPECT_EQ(filter.Kept, (std::vector<uint8_t>{1, 0, 1}));
    EXPECT_EQ(At<int64_t>(rows, 0, 2), 3);
    EXPECT_EQ(At<double>(rows, 2, 2), 4.0);
    Release(&rows);

    // A batch the filter drops whole comes back empty.
    inbox->Push({{.Value = Pack({{4, 8, 1.0, 20003}})}});
    inbox->Finish();
    ASSERT_TRUE(source->NextFiltered(rows, filter));
    EXPECT_EQ(rows.RowCount, 0);
    EXPECT_FALSE(filter.OthersFirst);
    EXPECT_FALSE(source->NextFiltered(rows, filter));
}

// An empty inbox makes the scan wait; the next value wakes it once.
TEST(KafkaSource, WaitsForAnEmptyInbox) {
    auto wakes = std::make_shared<int>();
    auto inbox = MakeInbox(wakes);
    auto source = MakeSource(EventsSchema, {inbox});
    TRowSet rows;
    EXPECT_FALSE(source->Next(rows));
    EXPECT_TRUE(source->Waiting());
    EXPECT_EQ(*wakes, 0);

    inbox->Push({{.Value = Pack({{1, 7, 1.5, 20000}})}});
    inbox->Push({{.Value = Pack({{2, 7, 1.5, 20000}})}});
    EXPECT_EQ(*wakes, 1);
    ASSERT_TRUE(source->Next(rows));
    EXPECT_EQ(rows.RowCount, 2);
    Release(&rows);

    EXPECT_FALSE(source->Next(rows));
    EXPECT_TRUE(source->Waiting());
    inbox->Finish();
    EXPECT_EQ(*wakes, 2);
    EXPECT_FALSE(source->Next(rows));
    EXPECT_FALSE(source->Waiting());
}

// The scan is idle once it has taken the messages up to the end MarkIdle named, and not while a
// message that came since waits in the inbox: an idle mark before its rows would let the merges
// raise W past them.
TEST(KafkaSource, IsIdleOnlyWithNoMessageWaiting) {
    auto inbox = MakeInbox();
    auto source = MakeSource(EventsSchema, {inbox});
    TRowSet rows;
    EXPECT_FALSE(source->Next(rows));
    EXPECT_FALSE(source->Idle());
    inbox->MarkIdle(0);
    EXPECT_TRUE(source->Idle());

    inbox->Push({{.Offset = 0, .Value = Pack({{1, 7, 1.5, 20000}})}});
    EXPECT_FALSE(source->Idle());
    inbox->MarkIdle(1);
    EXPECT_FALSE(source->Idle());
    ASSERT_TRUE(source->Next(rows));
    Release(&rows);
    EXPECT_TRUE(source->Idle());

    inbox->Push({{.Offset = 1, .Value = Pack({{2, 7, 1.5, 20000}})}});
    EXPECT_FALSE(source->Idle());
    ASSERT_TRUE(source->Next(rows));
    Release(&rows);
    EXPECT_FALSE(source->Idle());
}

// The partitions of a lane are read one after another; a batch holds one of them.
TEST(KafkaSource, KeepsPartitionsApart) {
    std::vector<std::shared_ptr<TKafkaInbox>> partitions{MakeInbox(), MakeInbox()};
    partitions[0]->Push({{.Value = Pack({{1, 7, 1.5, 20000}})}});
    partitions[1]->Push({{.Value = Pack({{2, 8, 1.5, 20000}, {3, 8, 1.5, 20000}})}});
    for (const auto& inbox : partitions) {
        inbox->Finish();
    }
    auto source = MakeSource(EventsSchema, partitions);
    TRowSet rows;
    for (const int64_t count : {1, 2}) {
        ASSERT_TRUE(source->Next(rows));
        EXPECT_EQ(rows.RowCount, count);
        EXPECT_EQ(At<int32_t>(rows, 1, 0), count + 6);
        Release(&rows);
    }
    EXPECT_FALSE(source->Next(rows));
}

// An event-time scan reports the time of the last row it read, across batches; the rows a filter
// drops move it too, and a time below zero leaves it at 0.
TEST(KafkaSource, ReportsTheEventTimeOfTheLastRow) {
    auto inbox = MakeInbox();
    auto source = MakeSource(EventsSchema, {inbox});
    source->TrackEventTime("ts", AnyDedupKeys);
    EXPECT_EQ(source->Watermark(), 0u);
    TUserFilter filter;

    inbox->Push({{.Offset = 0, .Value = Pack({{-5, 7, 1.0, 20000}, {-2, 8, 1.0, 20000}})}});
    TRowSet rows;
    ASSERT_TRUE(source->NextFiltered(rows, filter));
    EXPECT_EQ(rows.RowCount, 2);
    EXPECT_EQ(source->Watermark(), 0u);
    Release(&rows);

    inbox->Push({{.Offset = 1, .Value = Pack({{-2, 7, 1.0, 20000}, {4, 7, 1.0, 20000}})}});
    inbox->Push({{.Offset = 2, .Value = Pack({{4, 7, 1.0, 20000}, {9, 8, 1.0, 20000}})}});
    ASSERT_TRUE(source->NextFiltered(rows, filter));
    EXPECT_EQ(rows.RowCount, 4);
    EXPECT_EQ(source->Watermark(), 9u);
    Release(&rows);

    inbox->Push({{.Offset = 3, .Value = Pack({{12, 8, 1.0, 20000}})}});
    ASSERT_TRUE(source->NextFiltered(rows, filter));
    EXPECT_EQ(rows.RowCount, 0);
    EXPECT_EQ(source->Watermark(), 12u);
    EXPECT_FALSE(source->NextFiltered(rows, filter));
    EXPECT_TRUE(source->Waiting());
    EXPECT_EQ(source->Watermark(), 12u);
}

// A time below the one before it fails the query, also when the row before it came in an earlier
// batch; the error names the topic, the partition, the offset of the message and both times.
TEST(KafkaSource, FailsOnAnEventTimeThatGoesDown) {
    auto expectError = [](ISource& source, const std::string& expected) {
        TRowSet rows;
        try {
            source.Next(rows);
            ADD_FAILURE() << "no error, expected: " << expected;
            Release(&rows);
        } catch (const NQumir::TError& error) {
            EXPECT_EQ(std::string(error.what()), expected);
        }
    };
    const std::string rule = ", the time of the row before it; event time must not decrease within a partition";
    {
        auto inbox = MakeInbox();
        auto source = MakeSource(EventsSchema, {inbox});
        source->TrackEventTime("ts", AnyDedupKeys);
        inbox->Push({{.Offset = 3, .Value = Pack({{1, 7, 1.0, 20000}, {5, 7, 1.0, 20000}})}});
        TRowSet rows;
        ASSERT_TRUE(source->Next(rows));
        Release(&rows);
        // An equal time passes; the message of the row names it.
        inbox->Push({{.Offset = 4, .Value = Pack({{5, 7, 1.0, 20000}, {6, 7, 1.0, 20000}})}});
        inbox->Push({{.Offset = 9, .Value = Pack({{7, 7, 1.0, 20000}, {2, 7, 1.0, 20000}})}});
        expectError(*source, "t.kafka: Kafka topic 'events' partition 0 offset 9: event time 2 in column ts is before 7"
            + rule);
    }
    {
        auto inbox = MakeInbox();
        auto source = MakeSource(EventsSchema, {inbox});
        source->TrackEventTime("day", AnyDedupKeys);
        inbox->Push({{.Offset = 0, .Value = Pack({{1, 7, 1.0, 20000}})}});
        TRowSet rows;
        ASSERT_TRUE(source->Next(rows));
        Release(&rows);
        EXPECT_EQ(source->Watermark(), 20000u);
        inbox->Push({{.Offset = 1, .Value = Pack({{2, 7, 1.0, 19999}})}});
        expectError(*source, "t.kafka: Kafka topic 'events' partition 0 offset 1: event time 2024-10-03 in column day "
            "is before 2024-10-04" + rule);
    }
    {
        // A TIMESTAMP before 1970 keeps W at 0, and the error prints the instants.
        auto inbox = MakeInbox();
        auto source = MakeSource("<struct (t <named TIMESTAMP [i64]>)>", {inbox});
        source->TrackEventTime("t", AnyDedupKeys);
        std::string value;
        Append(value, int64_t{-1}, int64_t{1'500'000});
        inbox->Push({{.Offset = 0, .Value = value}});
        TRowSet rows;
        ASSERT_TRUE(source->Next(rows));
        Release(&rows);
        EXPECT_EQ(source->Watermark(), 1'500'000u);
        value.clear();
        Append(value, int64_t{-1});
        inbox->Push({{.Offset = 1, .Value = value}});
        expectError(*source, "t.kafka: Kafka topic 'events' partition 0 offset 1: event time "
            "1969-12-31T23:59:59.999999Z in column t is before 1970-01-01T00:00:01.500000Z" + rule);
    }
    {
        // With a lateness, only a row below the watermark fails: the max time read less the lateness.
        auto inbox = MakeInbox();
        auto source = MakeSource(EventsSchema, {inbox}, std::nullopt, TLateness{.Bound = 3, .Late = ELateRows::Fail});
        source->TrackEventTime("ts", AnyDedupKeys);
        inbox->Push({{.Offset = 0, .Value = Pack({{1, 7, 1.0, 20000}, {8, 7, 1.0, 20000}, {2, 7, 1.0, 20000}})}});
        TRowSet rows;
        ASSERT_TRUE(source->Next(rows));
        Release(&rows);
        EXPECT_EQ(source->Watermark(), 5u);
        inbox->Push({{.Offset = 1, .Value = Pack({{6, 7, 1.0, 20000}, {4, 7, 1.0, 20000}})}});
        expectError(*source, "t.kafka: Kafka topic 'events' partition 0 offset 1: event time 4 in column ts is before "
            "5, the latest time of the earlier batches of the partition less the lateness 3; late = fail fails the "
            "query on a late row");
    }
    {
        // An unsigned time goes on up past the sign bit of its width.
        auto inbox = MakeInbox();
        auto source = MakeSource("<struct (t u8)>", {inbox});
        source->TrackEventTime("t", AnyDedupKeys);
        std::string value;
        Append(value, uint8_t{127}, uint8_t{128});
        inbox->Push({{.Offset = 0, .Value = value}});
        TRowSet rows;
        ASSERT_TRUE(source->Next(rows));
        Release(&rows);
        EXPECT_EQ(source->Watermark(), 128u);
        value.clear();
        Append(value, uint8_t{200}, uint8_t{3});
        inbox->Push({{.Offset = 1, .Value = value}});
        expectError(*source,
            "t.kafka: Kafka topic 'events' partition 0 offset 1: event time 3 in column t is before 200" + rule);
    }
}

// With a lateness B, W is the max time read less B. A row below the W of the start of its batch is
// late: it leaves the selection and is counted; a row below the max of its own batch is not. A batch
// of late rows only comes back empty.
TEST(KafkaSource, DropsTheRowsBelowTheWatermarkOfTheirBatch) {
    auto inbox = MakeInbox();
    auto source = MakeSource(EventsSchema, {inbox}, std::nullopt, TLateness{.Bound = 2, .Late = ELateRows::Drop});
    source->TrackEventTime("ts", AnyDedupKeys);
    inbox->Push({{.Offset = 0, .Value = Pack({{1, 7, 1.0, 20000}, {5, 7, 1.0, 20000}, {3, 7, 1.0, 20000}})}});
    TRowSet rows;
    ASSERT_TRUE(source->Next(rows));
    EXPECT_EQ(rows.RowCount, 3);
    EXPECT_EQ(rows.Selection, nullptr);
    EXPECT_EQ(source->Watermark(), 3u);
    Release(&rows);

    inbox->Push({{.Offset = 1, .Value = Pack({{2, 7, 1.0, 20000}, {4, 7, 1.0, 20000}, {3, 7, 1.0, 20000}})}});
    inbox->Push({{.Offset = 2, .Value = Pack({{9, 7, 1.0, 20000}})}});
    ASSERT_TRUE(source->Next(rows));
    ASSERT_EQ(rows.RowCount, 4);
    ASSERT_NE(rows.Selection, nullptr);
    EXPECT_EQ(std::vector<uint8_t>(rows.Selection, rows.Selection + 4), (std::vector<uint8_t>{0, 1, 1, 1}));
    EXPECT_EQ(source->Watermark(), 7u);
    EXPECT_EQ(source->DroppedRows().Late, 1u);
    Release(&rows);

    inbox->Push({{.Offset = 3, .Value = Pack({{6, 7, 1.0, 20000}, {1, 7, 1.0, 20000}})}});
    ASSERT_TRUE(source->Next(rows));
    EXPECT_EQ(rows.RowCount, 0);
    EXPECT_EQ(source->Watermark(), 7u);
    EXPECT_EQ(source->DroppedRows().Late, 3u);
}

// With a dedup TTL of 5 a row whose key the partition kept is dropped and counted; the first row of a
// key in a batch is kept. A late row is dropped as late and keeps no key. Before a batch the keys kept
// below W - 5 are evicted, so a key comes back; within a batch none is. A batch of repeats only comes
// back empty. The key, an i32, is decoded apart, as the scan reads only the time.
TEST(KafkaSource, DropsTheRepeatsOfAKeyWithinTheTtl) {
    auto inbox = MakeInbox();
    auto source = MakeSource(EventsSchema, {inbox}, std::unordered_set<std::string>{"ts"},
        TLateness{.Bound = 2, .Late = ELateRows::Drop}, TDedup{.Key = "user", .Ttl = 5});
    source->TrackEventTime("ts", AnyDedupKeys);
    auto selected = [](const TRowSet& rows) {
        return std::vector<uint8_t>(rows.Selection, rows.Selection + rows.RowCount);
    };
    inbox->Push({{.Offset = 0, .Value = Pack({{1, 7, 1.0, 20000}, {2, 8, 1.0, 20000}, {3, 7, 1.0, 20000}})}});
    TRowSet rows;
    ASSERT_TRUE(source->Next(rows));
    ASSERT_EQ(rows.ColumnCount, 1);
    ASSERT_NE(rows.Selection, nullptr);
    EXPECT_EQ(selected(rows), (std::vector<uint8_t>{1, 1, 0}));
    Release(&rows);

    // 0 is late, not a duplicate, and keeps no key; 7 is within 5 of 8 kept at 2, 8 past it.
    inbox->Push({{.Offset = 1, .Value = Pack({{0, 9, 1.0, 20000}, {4, 9, 1.0, 20000}, {7, 8, 1.0, 20000},
        {8, 8, 1.0, 20000}})}});
    ASSERT_TRUE(source->Next(rows));
    ASSERT_NE(rows.Selection, nullptr);
    EXPECT_EQ(selected(rows), (std::vector<uint8_t>{0, 1, 0, 1}));
    EXPECT_EQ(source->DroppedRows().Late, 1u);
    EXPECT_EQ(source->DroppedRows().Duplicate, 2u);
    Release(&rows);

    // 6 is exactly 5 after 7 kept at 1; 10 is past 9 kept at 4.
    inbox->Push({{.Offset = 2, .Value = Pack({{6, 7, 1.0, 20000}, {10, 9, 1.0, 20000}})}});
    ASSERT_TRUE(source->Next(rows));
    ASSERT_NE(rows.Selection, nullptr);
    EXPECT_EQ(selected(rows), (std::vector<uint8_t>{0, 1}));
    Release(&rows);

    // 8 is within 5 of its latest kept time, 8, not of the first, 2.
    inbox->Push({{.Offset = 3, .Value = Pack({{12, 8, 1.0, 20000}})}});
    ASSERT_TRUE(source->Next(rows));
    EXPECT_EQ(rows.RowCount, 0);
    EXPECT_EQ(source->DroppedRows().Late, 1u);
    EXPECT_EQ(source->DroppedRows().Duplicate, 4u);
    EXPECT_EQ(source->Watermark(), 10u);
}

// The TTL is in event time: where the batches break does not change which repeats are kept.
TEST(KafkaSource, KeepsARepeatPastTheTtlInAnyBatches) {
    const std::vector<std::vector<int64_t>> batchings[] = {{{0}, {300}, {600}, {900}}, {{0, 300, 600, 900}}};
    for (const auto& batches : batchings) {
        auto inbox = MakeInbox();
        auto source = MakeSource(EventsSchema, {inbox}, std::unordered_set<std::string>{"ts"}, TLateness{},
            TDedup{.Key = "user", .Ttl = 10});
        source->TrackEventTime("ts", AnyDedupKeys);
        size_t kept = 0;
        for (size_t i = 0; i < batches.size(); ++i) {
            std::string value;
            for (const auto time : batches[i]) {
                value += Pack({{time, 7, 1.0, 20000}});
            }
            inbox->Push({{.Offset = static_cast<int64_t>(i), .Value = std::move(value)}});
            TRowSet rows;
            ASSERT_TRUE(source->Next(rows));
            EXPECT_EQ(rows.Selection, nullptr);
            kept += rows.RowCount;
            Release(&rows);
        }
        EXPECT_EQ(kept, 4u);
        EXPECT_EQ(source->DroppedRows().Duplicate, 0u);
    }
}

// A lane keeps at most stream:max_dedup_keys keys, here 3, checked after each batch: the keys it
// evicted below W - 5 make room, and a batch past the cap fails the query with an error that names the
// lane, the count, the cap, W and the TTL.
TEST(KafkaSource, FailsPastTheDedupKeysALaneMayKeep) {
    auto inbox = MakeInbox();
    auto source = MakeSource(EventsSchema, {inbox}, std::unordered_set<std::string>{"ts"}, TLateness{},
        TDedup{.Key = "user", .Ttl = 5});
    source->TrackEventTime("ts", 3);
    const std::vector<std::vector<std::pair<int64_t, int32_t>>> batches = {
        {{1, 7}, {2, 8}}, {{20, 9}}, {{21, 10}}, {{22, 11}, {22, 12}}};
    for (size_t i = 0; i < batches.size(); ++i) {
        std::string value;
        for (const auto [time, user] : batches[i]) {
            value += Pack({{time, user, 1.0, 20000}});
        }
        inbox->Push({{.Offset = static_cast<int64_t>(i), .Value = std::move(value)}});
        TRowSet rows;
        if (i + 1 < batches.size()) {
            ASSERT_TRUE(source->Next(rows));
            Release(&rows);
            continue;
        }
        try {
            source->Next(rows);
            FAIL() << "the lane kept a fourth key";
        } catch (const NQumir::TError& e) {
            EXPECT_NE(std::string(e.what()).find("t.kafka: Kafka topic 'events' partition 0: 4 dedup keys exceed "
                "stream:max_dedup_keys (3) at W_p=22, dedup_ttl 5; event time stalls or the keys within dedup_ttl "
                "are too many"), std::string::npos) << e.what();
        }
    }
}

// Event time is checked within a partition: a lane of two partitions, or a time column that is
// not an integer, a DATE or a TIMESTAMP, is a bug of the lowering.
TEST(KafkaSource, TracksEventTimeOnlyOnALaneOfOnePartition) {
    EXPECT_THROW(MakeSource(EventsSchema, {MakeInbox(), MakeInbox()})->TrackEventTime("ts", AnyDedupKeys),
        std::logic_error);
    EXPECT_THROW(MakeSource(EventsSchema, {MakeInbox()})->TrackEventTime("amount", AnyDedupKeys), std::logic_error);
    EXPECT_THROW(MakeSource(EventsSchema, {MakeInbox()}, std::unordered_set<std::string>{"user"})
        ->TrackEventTime("ts", AnyDedupKeys), std::logic_error);
}

namespace {

constexpr std::string_view RowSchema = "<struct (ts i64) (kind i32) (side i32) (qty f64)>";
constexpr int16_t FetchRequest = 1;
constexpr int16_t ListOffsetsRequest = 2;

// librdkafka's in-process cluster of three brokers, with a producer.
class TMockKafka {
public:
    TMockKafka() {
        char error[512];
        auto* conf = rd_kafka_conf_new();
        if (rd_kafka_conf_set(conf, "test.mock.num.brokers", "3", error, sizeof(error)) != RD_KAFKA_CONF_OK) {
            throw std::runtime_error(error);
        }
        Producer_ = rd_kafka_new(RD_KAFKA_PRODUCER, conf, error, sizeof(error));
        if (!Producer_) {
            throw std::runtime_error(error);
        }
        Cluster_ = rd_kafka_handle_mock_cluster(Producer_);
    }

    ~TMockKafka() {
        rd_kafka_destroy(Producer_);
    }

    std::string Brokers() const {
        return rd_kafka_mock_cluster_bootstraps(Cluster_);
    }

    rd_kafka_mock_cluster_t* Cluster() const {
        return Cluster_;
    }

    void CreateTopic(const std::string& topic, int partitions) {
        ASSERT_EQ(rd_kafka_mock_topic_create(Cluster_, topic.c_str(), partitions, 1), RD_KAFKA_RESP_ERR_NO_ERROR);
    }

    void Produce(const std::string& topic, int32_t partition, const std::string& value) {
        ASSERT_EQ(rd_kafka_producev(Producer_, RD_KAFKA_V_TOPIC(topic.c_str()), RD_KAFKA_V_PARTITION(partition),
            RD_KAFKA_V_VALUE(const_cast<char*>(value.data()), value.size()), RD_KAFKA_V_MSGFLAGS(RD_KAFKA_MSG_F_COPY),
            RD_KAFKA_V_END), RD_KAFKA_RESP_ERR_NO_ERROR);
    }

    void Flush() {
        ASSERT_EQ(rd_kafka_flush(Producer_, 10000), RD_KAFKA_RESP_ERR_NO_ERROR);
    }

    // The brokers answer as if `topic` were deleted (librdkafka 2.13, which CI uses, has no topic delete).
    // The mock Fetch ignores the topic error, so failed fetches make the client refresh the metadata.
    void DeleteTopic(const std::string& topic) {
        rd_kafka_mock_topic_set_error(Cluster_, topic.c_str(), RD_KAFKA_RESP_ERR_UNKNOWN_TOPIC_OR_PART);
        const std::vector errors(100, RD_KAFKA_RESP_ERR_UNKNOWN_TOPIC_OR_PART);
        rd_kafka_mock_push_request_errors_array(Cluster_, FetchRequest, errors.size(), errors.data());
    }

    // The next `count` requests with `apiKey` to each broker are answered after `delayMs`.
    void Delay(int16_t apiKey, size_t count, int delayMs) {
        for (int32_t broker = 1; broker <= 3; ++broker) {
            for (size_t i = 0; i < count; ++i) {
                ASSERT_EQ(rd_kafka_mock_broker_push_request_error_rtts(
                    Cluster_, broker, apiKey, 1, RD_KAFKA_RESP_ERR_NO_ERROR, delayMs), RD_KAFKA_RESP_ERR_NO_ERROR);
            }
        }
    }

    // Takes every broker down, closing its connections, or brings it back up.
    void SetDown(bool down) {
        for (int32_t broker = 1; broker <= 3; ++broker) {
            ASSERT_EQ(down ? rd_kafka_mock_broker_set_down(Cluster_, broker) : rd_kafka_mock_broker_set_up(Cluster_, broker),
                RD_KAFKA_RESP_ERR_NO_ERROR);
        }
    }

    // The requests with `apiKey` since the cluster began to track them.
    size_t Requests(int16_t apiKey) const {
        size_t count = 0;
        auto** requests = rd_kafka_mock_get_requests(Cluster_, &count);
        const auto found = std::ranges::count_if(std::span(requests, count), [apiKey](auto* request) {
            return rd_kafka_mock_request_api_key(request) == apiKey;
        });
        rd_kafka_mock_request_destroy_array(requests, count);
        return static_cast<size_t>(found);
    }

private:
    rd_kafka_t* Producer_ = nullptr;
    rd_kafka_mock_cluster_t* Cluster_ = nullptr;
};

// The answer of a query that has not ended, as its parts come, and their progress.
struct TAnswerText {
    std::mutex Mutex;
    std::string Text;
    std::vector<TQueryProgress> Progress;
};

// Takes the whole answer of a query actor once its last part comes; a non-null `text` gets the
// parts before.
class TKafkaAnswerProbe final : public IActor {
public:
    TKafkaAnswerProbe(std::promise<TExecuteQueryResponse> answer, std::shared_ptr<TAnswerText> text)
        : Answer_(std::move(answer))
        , Text_(std::move(text))
    {}

    void Receive(TMessageId messageId, TBlob blob, TActorContext::TPtr ctx) override {
        if (messageId != TExecuteQueryResponse::MessageId) {
            return;
        }
        if (auto answer = Parts_.Take(blob, ctx)) {
            Answer_.set_value(std::move(*answer));
        } else if (Text_) {
            std::lock_guard lock(Text_->Mutex);
            Text_->Text = Parts_.Text();
            Text_->Progress = Parts_.Progress();
        }
    }

private:
    std::promise<TExecuteQueryResponse> Answer_;
    const std::shared_ptr<TAnswerText> Text_;
    TAnswerParts Parts_;
};

// One qdbd node with its data directory: the queries name its <table>.kafka and <table>.parquet
// files, and its Kafka actor reads with inboxes of `inboxBytes`.
class TKafkaNode {
public:
    explicit TKafkaNode(size_t inboxBytes = TKafkaReader::DefaultInboxBytes,
        std::chrono::milliseconds metadataTimeout = TKafkaReader::DefaultMetadataTimeout)
        : Reader_(std::make_shared<TKafkaReader>(*Resources_, inboxBytes, metadataTimeout))
    {
        Settings_.Scheduler.WorkerCount = 2;
        Resources_->Scheduler = Settings_.Scheduler;
        Resources_->Runtime = &System_.Home();
        Resources_->Compile = &Compile_;
        Resources_->GraphCleaner = Cleaner_;
        Resources_->TableResolver = [reader = Reader_, tables = std::make_shared<TTableCache>()](const std::string& path)
            -> std::shared_ptr<const ITable>
        {
            if (path.ends_with(KafkaTableExtension)) {
                auto table = TKafkaTable::Load(path, reader);
                if (!table) {
                    throw table.error();
                }
                return *table;
            }
            return tables->Open(path);
        };
        Compile_.Attach(Id, System_.Home());
        System_.RegisterWellKnown(static_cast<TLocalActorId>(EWellKnownActors::Scheduler),
            std::unique_ptr<IActor>(CreateSchedulerActor(&Clock_, Id, [](const std::string&) {})));
        System_.RegisterWellKnown(static_cast<TLocalActorId>(EWellKnownActors::LocalScheduler),
            std::unique_ptr<IActor>(CreateLocalScheduler(Id, 1, Resources_)));
        Pool_.Start();
    }

    ~TKafkaNode() {
        Pool_.Stop();
        Pool_.Join();
        // Its metadata thread sends to the actors, so it stops before they go.
        Reader_->Stop();
    }

    const std::filesystem::path& Dir() const {
        return Dir_.Path();
    }

    const std::shared_ptr<TKafkaReader>& Reader() const {
        return Reader_;
    }

    // What the queries sent from now on run with.
    NScheduler::TSettings& Settings() {
        return Settings_;
    }

    // `keys` are more lines of [kafka], such as "end = latest".
    void AddKafkaTable(const std::string& name, const std::string& brokers, const std::string& topic,
        std::string_view keys, std::string_view schema = RowSchema)
    {
        std::ofstream(Dir() / (name + ".kafka")) << std::format(
            "[kafka]\nbrokers = {}\ntopic = {}\ncodec = raw\nschema = {}\n{}\n", brokers, topic, schema, keys);
    }

    // Sends `sql` and returns its query actor and the future answer, whose parts a non-null
    // `text` gets as they come, with their progress if `progress` asks for it; the client retries
    // while the node's scheduler has not seen the node yet.
    std::pair<TActorId, std::future<TExecuteQueryResponse>> Send(const std::string& sql,
        std::shared_ptr<TAnswerText> text = nullptr, bool progress = false)
    {
        std::promise<TExecuteQueryResponse> promise;
        auto answer = promise.get_future();
        const auto client = System_.Register(std::make_unique<TKafkaAnswerProbe>(std::move(promise), std::move(text)));
        const auto query = System_.Register(std::unique_ptr<IActor>(CreateQueryActor(
            [this] { return MakeCompiler(); }, Settings_, Compile_, [](const std::string&) {})));
        System_.Send<TExecuteQuery>(client, query, TExecuteQuery{.Query = sql, .Progress = progress});
        return {query, std::move(answer)};
    }

    // The answer to `sql`, CSV with a header, and its timing in a non-null `timing`; its graph is
    // destroyed on return.
    std::expected<std::string, NQumir::TError> Run(const std::string& sql, TQueryTiming* timing = nullptr) {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
        for (;;) {
            auto [query, answer] = Send(sql);
            if (answer.wait_until(deadline) != std::future_status::ready) {
                throw std::runtime_error("no answer to " + sql);
            }
            auto response = answer.get();
            if (response.Unavailable && std::chrono::steady_clock::now() < deadline) {
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
                continue;
            }
            AwaitGraphs();
            if (timing && response.Timing) {
                *timing = *response.Timing;
            }
            return std::move(response.Response);
        }
    }

    void Cancel(TActorId query) {
        System_.Send<TCancelQuery>(query, query, TCancelQuery{});
    }

    // Until the compute actors have released their graphs and the cleaner has destroyed them.
    void AwaitGraphs() {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
        while (Resources_->UsedSlots.load() != 0 && std::chrono::steady_clock::now() < deadline) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        ASSERT_EQ(Resources_->UsedSlots.load(), 0u);
        std::promise<void> destroyed;
        auto done = destroyed.get_future();
        Cleaner_->Retire(std::shared_ptr<void>(nullptr, [&destroyed](void*) {
            destroyed.set_value();
        }));
        done.wait();
    }

private:
    static constexpr TNodeId Id = 1;

    std::unique_ptr<NCompiler::TQueryCompiler> MakeCompiler() {
        auto tables = [this](NQumir::NAst::TTypeFactory& types, std::string_view name)
            -> std::expected<TOperatorPtr, NQumir::TError>
        {
            auto path = (Dir() / (std::string(name) + std::string(KafkaTableExtension))).string();
            if (!std::filesystem::exists(path)) {
                path = (Dir() / (std::string(name) + ".parquet")).string();
            }
            try {
                return NQumir::MakeIntrusive<TSourceOperator>(types, Resources_->TableResolver(path), path);
            } catch (const std::exception& e) {
                return std::unexpected(NQumir::TError(e.what()));
            }
        };
        return std::make_unique<NCompiler::TQueryCompiler>(TestModuleBase(), Catalog_, tables);
    }

    TTempDir Dir_;
    TTimeSource Clock_;
    TExternalModuleCatalog Catalog_;
    NScheduler::TSettings Settings_;
    std::shared_ptr<NScheduler::TGraphCleaner> Cleaner_ = std::make_shared<NScheduler::TGraphCleaner>(2);
    std::shared_ptr<TRuntimeResources> Resources_ = std::make_shared<TRuntimeResources>();
    std::shared_ptr<TKafkaReader> Reader_;
    NNet::TLoopPool<NNet::TDefaultPoller> Pool_{2};
    TPoolActorSystem<NNet::TDefaultPoller> System_{Pool_, Id};
    // Declared after the system, so it stops first.
    TCompileThread Compile_;
};

struct TRow {
    int64_t Ts;
    int32_t Kind;
    int32_t Side;
    double Qty;
};

// Row i of a topic: qty takes -1.5, -0.5, 0.5 and 1.5, which print exactly.
TRow MakeRow(int64_t i) {
    return {.Ts = i, .Kind = static_cast<int32_t>(i % 5), .Side = static_cast<int32_t>(i % 2), .Qty = static_cast<double>(i % 4) - 1.5};
}

std::string Value(std::span<const TRow> rows) {
    std::string value;
    for (const auto& row : rows) {
        Append(value, row.Ts, row.Kind, row.Side, row.Qty);
    }
    return value;
}

std::vector<std::string> Sorted(std::vector<std::string> lines) {
    std::ranges::sort(lines);
    return lines;
}

std::vector<std::string> RowsSoFar(TAnswerText& text) {
    std::lock_guard lock(text.Mutex);
    return SortedRows(text.Text);
}

// Whether the parts in `text` come to the `expected` rows, in any order, within 30 s: a reconnect
// after an outage waits up to 10 s.
bool AwaitRows(TAnswerText& text, const std::vector<std::string>& expected) {
    const auto sorted = Sorted(expected);
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
    while (RowsSoFar(text) != sorted) {
        if (std::chrono::steady_clock::now() >= deadline) {
            return false;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    return true;
}

// Table syms of `node`: ids 0 to 6 named k0 to k6.
void AddSyms(const TKafkaNode& node) {
    arrow::Int32Builder ids;
    arrow::StringBuilder names;
    for (int32_t id = 0; id < 7; ++id) {
        ASSERT_TRUE(ids.Append(id).ok());
        ASSERT_TRUE(names.Append(std::format("k{}", id)).ok());
    }
    auto schema = arrow::schema({arrow::field("id", arrow::int32()), arrow::field("name", arrow::utf8())});
    ASSERT_NO_FATAL_FAILURE(WriteParquet((node.Dir() / "syms.parquet").string(),
        arrow::RecordBatch::Make(schema, 7, {ids.Finish().ValueOrDie(), names.Finish().ValueOrDie()})));
}

// Topic events: partition 0 has five messages of two rows, partition 1 two messages of three
// rows, partition 2 none.
class KafkaQuery : public ::testing::Test {
protected:
    void SetUp() override {
        Kafka.CreateTopic("events", 3);
        for (int64_t message = 0; message < 5; ++message) {
            AddMessage(0, 2);
        }
        for (int64_t message = 0; message < 2; ++message) {
            AddMessage(1, 3);
        }
        Kafka.Flush();
        Node.AddKafkaTable("events", Kafka.Brokers(), "events", "end = latest");
    }

    void AddMessage(int32_t partition, int64_t rows) {
        std::vector<TRow> value;
        for (int64_t row = 0; row < rows; ++row) {
            value.push_back(MakeRow(Rows.size()));
            Rows.push_back(value.back());
        }
        Kafka.Produce("events", partition, Value(value));
    }

    TMockKafka Kafka;
    TKafkaNode Node;
    std::vector<TRow> Rows;
};

std::string Qty(double qty) {
    return std::format("{}", qty);
}

// The starts of the windows of HOP(slide, size, offset) that hold `ts`: offset + n * slide, n >= 0.
std::vector<int64_t> WindowStarts(int64_t ts, int64_t slide, int64_t size, int64_t offset) {
    std::vector<int64_t> starts;
    for (int64_t start = offset; start <= ts; start += slide) {
        if (ts < start + size) {
            starts.push_back(start);
        }
    }
    return starts;
}

// Sends `sql` over table stream, which has no end, once the node's scheduler knows the node.
std::pair<TActorId, std::future<TExecuteQueryResponse>> SendTailing(
    TKafkaNode& node, TMockKafka& kafka, const std::string& sql, std::shared_ptr<TAnswerText> text)
{
    EXPECT_TRUE(node.Run("SELECT ts FROM events"));
    node.AddKafkaTable("stream", kafka.Brokers(), "events", "");
    return node.Send(sql, std::move(text));
}

// Cancels a query that runs still, and waits for its graph to go.
void CancelTailing(TKafkaNode& node, std::pair<TActorId, std::future<TExecuteQueryResponse>>& sent) {
    ASSERT_NE(sent.second.wait_for(std::chrono::seconds(0)), std::future_status::ready);
    node.Cancel(sent.first);
    ASSERT_EQ(sent.second.wait_for(std::chrono::seconds(10)), std::future_status::ready);
    EXPECT_FALSE(sent.second.get().Response);
    node.AwaitGraphs();
}

// Whether no row past `expected` comes within 300 ms.
bool NoMoreRows(TAnswerText& text, const std::vector<std::string>& expected) {
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    return RowsSoFar(text) == Sorted(expected);
}

} // namespace

TEST_F(KafkaQuery, ScansEveryPartition) {
    const auto answer = Node.Run("SELECT ts, kind, side, qty FROM events");
    ASSERT_TRUE(answer) << answer.error().what();
    std::vector<std::string> expected;
    for (const auto& row : Rows) {
        expected.push_back(std::format("{},{},{},{}", row.Ts, row.Kind, row.Side, Qty(row.Qty)));
    }
    EXPECT_EQ(SortedRows(*answer), Sorted(expected));
}

TEST_F(KafkaQuery, FiltersAndProjects) {
    const auto answer = Node.Run("SELECT ts, qty FROM events WHERE kind = 2 AND side = 1 AND qty > 0");
    ASSERT_TRUE(answer) << answer.error().what();
    std::vector<std::string> expected;
    for (const auto& row : Rows) {
        if (row.Kind == 2 && row.Side == 1 && row.Qty > 0) {
            expected.push_back(std::format("{},{}", row.Ts, Qty(row.Qty)));
        }
    }
    ASSERT_FALSE(expected.empty());
    EXPECT_EQ(SortedRows(*answer), Sorted(expected));
}

// The stream probes, the table is built (StreamPlan.JoinBuildsTheTable).
TEST_F(KafkaQuery, JoinsAParquetTable) {
    ASSERT_NO_FATAL_FAILURE(AddSyms(Node));
    const auto answer = Node.Run("SELECT e.ts, s.name, e.qty FROM events e JOIN syms s ON e.kind = s.id "
        "WHERE e.qty > 0 AND s.name IN ('k0', 'k2')");
    ASSERT_TRUE(answer) << answer.error().what();
    std::vector<std::string> expected;
    for (const auto& row : Rows) {
        if (row.Qty > 0 && (row.Kind == 0 || row.Kind == 2)) {
            expected.push_back(std::format("{},k{},{}", row.Ts, row.Kind, Qty(row.Qty)));
        }
    }
    ASSERT_FALSE(expected.empty());
    EXPECT_EQ(SortedRows(*answer), Sorted(expected));
}

// A LEFT join of a stream takes the row join table also when the symmetric one is set: that
// builds only the stream, its preserved side, and would give the unmatched rows at its end.
TEST_F(KafkaQuery, TailsALeftJoinOnTheSymmetricTable) {
    ASSERT_NO_FATAL_FAILURE(AddSyms(Node));
    Node.Settings().Join.Table = NScheduler::EJoinTableKind::Symmetric;
    const auto text = std::make_shared<TAnswerText>();
    auto sent = SendTailing(Node, Kafka,
        "SELECT e.ts, s.name FROM stream e LEFT JOIN (SELECT id, name FROM syms WHERE id < 3) s ON e.kind = s.id", text);
    std::vector<std::string> expected;
    for (const auto& row : Rows) {
        expected.push_back(row.Kind < 3 ? std::format("{},k{}", row.Ts, row.Kind) : std::format("{},NULL", row.Ts));
    }
    ASSERT_TRUE(AwaitRows(*text, expected)) << testing::PrintToString(RowsSoFar(*text));
    ASSERT_NO_FATAL_FAILURE(CancelTailing(Node, sent));
}

TEST_F(KafkaQuery, NamesAMissingTopic) {
    Node.AddKafkaTable("gone", Kafka.Brokers(), "gone", "end = latest");
    const auto answer = Node.Run("SELECT ts FROM gone");
    ASSERT_FALSE(answer);
    EXPECT_NE(std::string(answer.error().what()).find("Kafka topic 'gone'"), std::string::npos) << answer.error().what();
    EXPECT_NE(std::string(answer.error().what()).find("Unknown topic or partition"), std::string::npos) << answer.error().what();
}

// A cancelled query closes the inbox of its scan, which waits for the end offset: the Kafka
// actor drops the read and never fetches.
TEST_F(KafkaQuery, CancelDropsTheRead) {
    rd_kafka_mock_start_request_tracking(Kafka.Cluster());
    Kafka.Delay(ListOffsetsRequest, 1, 2000);
    std::optional<std::pair<TActorId, std::future<TExecuteQueryResponse>>> sent;
    // Retried until the node's scheduler knows the node.
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (Kafka.Requests(ListOffsetsRequest) == 0 && std::chrono::steady_clock::now() < deadline) {
        if (!sent || sent->second.wait_for(std::chrono::seconds(0)) == std::future_status::ready) {
            sent = Node.Send("SELECT ts FROM events");
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    ASSERT_GT(Kafka.Requests(ListOffsetsRequest), 0u);
    Node.Cancel(sent->first);
    ASSERT_EQ(sent->second.wait_for(std::chrono::seconds(10)), std::future_status::ready);
    EXPECT_FALSE(sent->second.get().Response);
    Node.AwaitGraphs();
    // Past the delayed end offsets.
    std::this_thread::sleep_for(std::chrono::milliseconds(2500));
    EXPECT_EQ(Kafka.Requests(FetchRequest), 0u);
}

// A table without an end takes what the producers write while its query runs, until the query is
// cancelled. The cancel stops the reads, and the next query reads the partitions again.
TEST_F(KafkaQuery, TailsThePartitionsUntilCancelled) {
    // After one query the node's scheduler knows the node.
    ASSERT_TRUE(Node.Run("SELECT ts FROM events"));
    Node.AddKafkaTable("stream", Kafka.Brokers(), "events", "");
    rd_kafka_mock_start_request_tracking(Kafka.Cluster());
    const auto text = std::make_shared<TAnswerText>();
    auto [query, answer] = Node.Send("SELECT ts FROM stream", text);
    std::vector<std::string> expected;
    for (const auto& row : Rows) {
        expected.push_back(std::to_string(row.Ts));
    }
    ASSERT_TRUE(AwaitRows(*text, expected)) << testing::PrintToString(RowsSoFar(*text));
    for (int32_t partition = 0; partition < 3; ++partition) {
        AddMessage(partition, 1);
        expected.push_back(std::to_string(Rows.back().Ts));
    }
    Kafka.Flush();
    ASSERT_TRUE(AwaitRows(*text, expected)) << testing::PrintToString(RowsSoFar(*text));
    ASSERT_NE(answer.wait_for(std::chrono::seconds(0)), std::future_status::ready);
    Node.Cancel(query);
    ASSERT_EQ(answer.wait_for(std::chrono::seconds(10)), std::future_status::ready);
    EXPECT_FALSE(answer.get().Response);
    Node.AwaitGraphs();
    // The Kafka actor stops the reads once the scans have closed their inboxes.
    std::this_thread::sleep_for(std::chrono::milliseconds(500));
    const auto fetches = Kafka.Requests(FetchRequest);
    std::this_thread::sleep_for(std::chrono::milliseconds(1500));
    EXPECT_EQ(Kafka.Requests(FetchRequest), fetches);
    const auto bounded = Node.Run("SELECT ts FROM events");
    ASSERT_TRUE(bounded) << bounded.error().what();
    EXPECT_EQ(SortedRows(*bounded), Sorted(expected));
}

// A table without an end waits through an outage of the brokers: librdkafka reconnects, and the
// rows written after it come.
TEST_F(KafkaQuery, TailsThroughAnOutage) {
    ASSERT_TRUE(Node.Run("SELECT ts FROM events"));
    Node.AddKafkaTable("stream", Kafka.Brokers(), "events", "");
    const auto text = std::make_shared<TAnswerText>();
    auto [query, answer] = Node.Send("SELECT ts FROM stream", text);
    std::vector<std::string> expected;
    for (const auto& row : Rows) {
        expected.push_back(std::to_string(row.Ts));
    }
    ASSERT_TRUE(AwaitRows(*text, expected)) << testing::PrintToString(RowsSoFar(*text));
    Kafka.SetDown(true);
    std::this_thread::sleep_for(std::chrono::seconds(2));
    Kafka.SetDown(false);
    ASSERT_NE(answer.wait_for(std::chrono::seconds(0)), std::future_status::ready);
    for (int32_t partition = 0; partition < 3; ++partition) {
        AddMessage(partition, 1);
        expected.push_back(std::to_string(Rows.back().Ts));
    }
    Kafka.Flush();
    ASSERT_TRUE(AwaitRows(*text, expected)) << testing::PrintToString(RowsSoFar(*text));
    Node.Cancel(query);
    ASSERT_EQ(answer.wait_for(std::chrono::seconds(10)), std::future_status::ready);
    EXPECT_FALSE(answer.get().Response);
    Node.AwaitGraphs();
}

// HOP over a table without an end passes each row on, once per window, as it comes.
TEST_F(KafkaQuery, HopPassesTheRowsOfAStreamOn) {
    ASSERT_TRUE(Node.Run("SELECT ts FROM events"));
    Node.AddKafkaTable("stream", Kafka.Brokers(), "events", "");
    const auto text = std::make_shared<TAnswerText>();
    auto [query, answer] = Node.Send("SELECT ts, kind, window_start FROM HOP(stream, ts, 4, 8)", text);
    std::vector<std::string> expected;
    for (const auto& row : Rows) {
        // Windows [4n, 4n + 8), n >= 0: ts 0 to 3 lie in one window, later ones in two.
        const int64_t last = row.Ts / 4 * 4;
        for (int64_t start = std::max<int64_t>(last - 4, 0); start <= last; start += 4) {
            expected.push_back(std::format("{},{},{}", row.Ts, row.Kind, start));
        }
    }
    ASSERT_TRUE(AwaitRows(*text, expected)) << testing::PrintToString(RowsSoFar(*text));
    ASSERT_NE(answer.wait_for(std::chrono::seconds(0)), std::future_status::ready);
    Node.Cancel(query);
    ASSERT_EQ(answer.wait_for(std::chrono::seconds(10)), std::future_status::ready);
    EXPECT_FALSE(answer.get().Response);
    Node.AwaitGraphs();
}

// An aggregate over HOP of a bounded read emits every window at its end, whatever the order of
// the times across the partitions; a gap in the times leaves its windows out. The expected rows
// are those of DuckDB over the same rows as VALUES, grouped by computed windows.
TEST_F(KafkaQuery, HopAggregatesABoundedRead) {
    // Times 0 to 12 and 40 to 45, dealt over three partitions in messages of two rows.
    Kafka.CreateTopic("mixed", 3);
    std::vector<TRow> rows;
    for (int64_t ts = 0; ts < 46; ++ts) {
        if (ts <= 12 || ts >= 40) {
            rows.push_back(MakeRow(ts));
        }
    }
    for (int32_t partition = 0; partition < 3; ++partition) {
        std::vector<TRow> value;
        for (const auto& row : rows) {
            if (row.Ts % 3 == partition) {
                value.push_back(row);
            }
            if (value.size() == 2) {
                Kafka.Produce("mixed", partition, Value(value));
                value.clear();
            }
        }
        if (!value.empty()) {
            Kafka.Produce("mixed", partition, Value(value));
        }
    }
    Kafka.Flush();
    Node.AddKafkaTable("mixed", Kafka.Brokers(), "mixed", "end = latest");
    // Tumbling, sliding, and sliding past an offset.
    for (const auto& [slide, size, offset] : {std::tuple{4, 4, 0}, {3, 6, 0}, {5, 10, 2}}) {
        const auto sql = std::format("SELECT window_start, kind, count(*), sum(side), max(ts) "
            "FROM HOP(mixed, ts, {}, {}, {}) GROUP BY window_start, kind", slide, size, offset);
        std::map<std::pair<int64_t, int32_t>, std::tuple<int64_t, int64_t, int64_t>> windows;
        for (const auto& row : rows) {
            for (const auto start : WindowStarts(row.Ts, slide, size, offset)) {
                auto& [count, sides, last] = windows[{start, row.Kind}];
                ++count;
                sides += row.Side;
                last = std::max(last, row.Ts);
            }
        }
        std::vector<std::string> expected;
        for (const auto& [key, value] : windows) {
            expected.push_back(std::format("{},{},{},{},{}",
                key.first, key.second, std::get<0>(value), std::get<1>(value), std::get<2>(value)));
        }
        const auto answer = Node.Run(sql);
        ASSERT_TRUE(answer) << sql << ": " << answer.error().what();
        EXPECT_EQ(SortedRows(*answer), Sorted(expected)) << sql;
    }
}

// The watermark is the least over the partitions: one that has sent no row holds every window,
// and its first row closes those that start before the windows of the least time.
TEST_F(KafkaQuery, ASilentPartitionHoldsTheHopWindows) {
    const auto text = std::make_shared<TAnswerText>();
    auto sent = SendTailing(Node, Kafka,
        "SELECT window_start, count(*) FROM HOP(stream, ts, 4, 8) GROUP BY window_start", text);
    std::this_thread::sleep_for(std::chrono::seconds(1));
    EXPECT_TRUE(RowsSoFar(*text).empty()) << testing::PrintToString(RowsSoFar(*text));
    // Times 16 in partition 2, 9 and 15 last in the others: time 9 lies in windows 4 and 8.
    AddMessage(2, 1);
    Kafka.Flush();
    const std::vector<std::string> expected = {"0,8"};
    ASSERT_TRUE(AwaitRows(*text, expected)) << testing::PrintToString(RowsSoFar(*text));
    EXPECT_TRUE(NoMoreRows(*text, expected)) << testing::PrintToString(RowsSoFar(*text));
    ASSERT_NO_FATAL_FAILURE(CancelTailing(Node, sent));
}

// With `idle_timeout`, partitions 1 and 2, read to their end and without a message for that long,
// are idle and hold the windows of partition 0 no longer; with every partition idle, W stays, and so
// does the window bound of the progress. A row of a window that closed while its partition was idle
// fails the query: with lateness 0, late is fail unless set.
TEST_F(KafkaQuery, IdlePartitionsHoldNoHopWindows) {
    ASSERT_TRUE(Node.Run("SELECT ts FROM events"));
    Node.AddKafkaTable("stream", Kafka.Brokers(), "events", "idle_timeout = 100");
    const auto started = std::chrono::steady_clock::now();
    const auto text = std::make_shared<TAnswerText>();
    auto sent = Node.Send("SELECT window_start, count(*) FROM HOP(stream, ts, 4, 4) GROUP BY window_start", text,
        true);
    // Each message of time 19 makes partition 0 active, and once the others are idle W is 19,
    // whichever partitions went idle first: the windows before 16 close, window 16 stays open.
    const std::vector<std::string> expected = {"0,4", "4,4", "8,4", "12,4"};
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
    while (RowsSoFar(*text) != Sorted(expected) && std::chrono::steady_clock::now() < deadline) {
        Kafka.Produce("events", 0, Value(std::vector{MakeRow(19)}));
        Kafka.Flush();
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
    ASSERT_EQ(RowsSoFar(*text), Sorted(expected));
    EXPECT_TRUE(NoMoreRows(*text, expected)) << testing::PrintToString(RowsSoFar(*text));
    // The bound rose to 16, W' of 19, and stays there; the scans reached each bound in the query's run.
    const auto lastBound = [&] {
        std::lock_guard lock(text->Mutex);
        return text->Progress.empty() ? 0 : text->Progress.back().WindowBound;
    };
    const auto boundDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (lastBound() != 16 && std::chrono::steady_clock::now() < boundDeadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    {
        std::lock_guard lock(text->Mutex);
        const auto run = std::chrono::duration_cast<std::chrono::microseconds>(
            std::chrono::steady_clock::now() - started).count();
        uint64_t bound = 0;
        for (const auto& progress : text->Progress) {
            EXPECT_GT(progress.WindowBound, bound);
            bound = progress.WindowBound;
            EXPECT_LE(progress.CloseDelay, static_cast<uint64_t>(run));
        }
        EXPECT_EQ(bound, 16u);
    }
    // Partition 2 back with 5, below W.
    Kafka.Produce("events", 2, Value(std::vector{MakeRow(5)}));
    Kafka.Flush();
    ASSERT_EQ(sent.second.wait_for(std::chrono::seconds(10)), std::future_status::ready);
    const auto answer = sent.second.get();
    ASSERT_FALSE(answer.Response);
    EXPECT_NE(std::string(answer.Response.error().what()).find(
        "windowed aggregate: a row of a closed window: a partition that was idle came back below the watermark; "
        "late = fail of its table fails the query on a late row"), std::string::npos)
        << answer.Response.error().what();
    Node.AwaitGraphs();
}

// With late = drop the row of the closed window is dropped, and the windows close on: once partition
// 2 is idle again, partition 0's 30 closes window 16, which holds only the rows of time 19.
TEST_F(KafkaQuery, IdlePartitionsDropTheirLateRowsWithLateDrop) {
    ASSERT_TRUE(Node.Run("SELECT ts FROM events"));
    Node.AddKafkaTable("stream", Kafka.Brokers(), "events", "idle_timeout = 100\nlate = drop");
    const auto text = std::make_shared<TAnswerText>();
    auto sent = Node.Send("SELECT window_start, count(*) FROM HOP(stream, ts, 4, 4) GROUP BY window_start", text);
    std::vector<std::string> expected = {"0,4", "4,4", "8,4", "12,4"};
    // Sends time `ts` to partition 0 until the rows are the expected ones; returns the messages sent.
    const auto sendUntilExpected = [&](int64_t ts) {
        int64_t messages = 0;
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
        while (RowsSoFar(*text) != Sorted(expected) && std::chrono::steady_clock::now() < deadline) {
            Kafka.Produce("events", 0, Value(std::vector{MakeRow(ts)}));
            Kafka.Flush();
            ++messages;
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
        }
        return messages;
    };
    const int64_t nineteens = sendUntilExpected(19);
    ASSERT_EQ(RowsSoFar(*text), Sorted(expected));
    Kafka.Produce("events", 2, Value(std::vector{MakeRow(5)}));
    Kafka.Flush();
    expected.push_back(std::format("16,{}", nineteens));
    // Each 30 makes partition 0 active again: it may go idle before partition 2, and W stays then.
    // Window 28 holds the rows of time 30 and stays open.
    sendUntilExpected(30);
    ASSERT_EQ(RowsSoFar(*text), Sorted(expected));
    EXPECT_TRUE(NoMoreRows(*text, expected)) << testing::PrintToString(RowsSoFar(*text));
    ASSERT_NO_FATAL_FAILURE(CancelTailing(Node, sent));
}

// Each row that raises the least time over the partitions closes the windows before its own.
TEST_F(KafkaQuery, HopWindowsCloseWhileTailing) {
    AddMessage(2, 1);
    Kafka.Flush();
    const auto text = std::make_shared<TAnswerText>();
    auto sent = SendTailing(Node, Kafka,
        "SELECT window_start, count(*) FROM HOP(stream, ts, 4, 4) GROUP BY window_start", text);
    // Times 9, 15 and 16 last in partitions 0, 1 and 2.
    std::vector<std::string> expected = {"0,4", "4,4"};
    ASSERT_TRUE(AwaitRows(*text, expected)) << testing::PrintToString(RowsSoFar(*text));
    EXPECT_TRUE(NoMoreRows(*text, expected)) << testing::PrintToString(RowsSoFar(*text));
    // Times 18, 15 and 16.
    AddMessage(0, 2);
    Kafka.Flush();
    expected.push_back("8,4");
    ASSERT_TRUE(AwaitRows(*text, expected)) << testing::PrintToString(RowsSoFar(*text));
    // Times 18, 19 and 16: window 16 waits for a time past 19 in partition 2.
    AddMessage(1, 1);
    Kafka.Flush();
    expected.push_back("12,4");
    ASSERT_TRUE(AwaitRows(*text, expected)) << testing::PrintToString(RowsSoFar(*text));
    EXPECT_TRUE(NoMoreRows(*text, expected)) << testing::PrintToString(RowsSoFar(*text));
    ASSERT_NO_FATAL_FAILURE(CancelTailing(Node, sent));
}

// With `dedup_key = kind` each partition keeps the first row of each kind within the TTL, longer than
// its times: partition 0 keeps times 0 to 4 of 0 to 9, partition 1 times 10 to 14 of 10 to 15. A kind
// of the other partition is kept. The answer counts the 6 repeats.
TEST_F(KafkaQuery, DropsTheRepeatsOfAKeyInEachPartition) {
    Node.AddKafkaTable("repeats", Kafka.Brokers(), "events",
        "end = latest\ntime = ts\ndedup_key = kind\ndedup_ttl = 100");
    TQueryTiming timing;
    const auto answer = Node.Run(
        "SELECT kind, count(*), min(ts), max(ts) FROM HOP(repeats, ts, 100, 100) GROUP BY window_start, kind",
        &timing);
    ASSERT_TRUE(answer) << answer.error().what();
    EXPECT_EQ(SortedRows(*answer), Sorted({"0,2,0,10", "1,2,1,11", "2,2,2,12", "3,2,3,13", "4,2,4,14"}));
    EXPECT_EQ(timing.Dropped.Duplicate, 6u);
    EXPECT_EQ(timing.Dropped.Late, 0u);
}

// The scan of HOP's time checks that it never decreases within a partition (#1254).
TEST_F(KafkaQuery, ADecreasingTimeFailsTheHopAggregate) {
    Kafka.Produce("events", 0, Value(std::vector{MakeRow(3)}));
    Kafka.Flush();
    const auto answer = Node.Run("SELECT window_start, count(*) FROM HOP(events, ts, 4, 4) GROUP BY window_start");
    ASSERT_FALSE(answer);
    EXPECT_NE(std::string(answer.error().what()).find("partition 0 offset 5: event time 3 in column ts is before 9"),
        std::string::npos) << answer.error().what();
}

// A table with `lateness = 2` drops the rows below its watermark, which is the max time read less 2:
// the windows of the rows it drops are closed or never open.
TEST_F(KafkaQuery, ALateRowLeavesTheHopAggregate) {
    ASSERT_TRUE(Node.Run("SELECT ts FROM events"));
    Kafka.CreateTopic("late", 1);
    Node.AddKafkaTable("late", Kafka.Brokers(), "late", "time = ts\nlateness = 2");
    const auto produce = [&](std::initializer_list<int64_t> times) {
        std::vector<TRow> value;
        for (const auto ts : times) {
            value.push_back(MakeRow(ts));
        }
        Kafka.Produce("late", 0, Value(value));
        Kafka.Flush();
    };
    const auto text = std::make_shared<TAnswerText>();
    auto sent = Node.Send("SELECT window_start, count(*) FROM HOP(late, ts, 4, 4) GROUP BY window_start", text);
    // W = 7 closes [0, 4).
    produce({0, 1, 9});
    std::vector<std::string> expected = {"0,2"};
    ASSERT_TRUE(AwaitRows(*text, expected)) << testing::PrintToString(RowsSoFar(*text));
    // 5 and 6 are below W = 7, so [4, 8) never opens; 20 raises W to 18.
    produce({5, 8, 6, 12});
    produce({20});
    expected.insert(expected.end(), {"8,2", "12,1"});
    ASSERT_TRUE(AwaitRows(*text, expected)) << testing::PrintToString(RowsSoFar(*text));
    EXPECT_TRUE(NoMoreRows(*text, expected)) << testing::PrintToString(RowsSoFar(*text));
    ASSERT_NO_FATAL_FAILURE(CancelTailing(Node, sent));
}

// A TIMESTAMP event time: HOP takes INTERVALs, and the least time over the partitions closes its
// tumbling and sliding windows in microseconds while the stream tails. A time before 1970 is in
// no window.
TEST_F(KafkaQuery, HopWindowsOfATimestampCloseWhileTailing) {
    constexpr int64_t Second = 1'000'000;
    Kafka.CreateTopic("stamps", 2);
    const auto produce = [&](int32_t partition, std::initializer_list<int64_t> times) {
        std::vector<TRow> rows;
        for (const auto time : times) {
            rows.push_back(MakeRow(time));
        }
        Kafka.Produce("stamps", partition, Value(rows));
        Kafka.Flush();
    };
    produce(0, {-Second, Second / 2, 3 * Second / 2});
    produce(1, {Second / 4, 5 * Second / 2});
    ASSERT_TRUE(Node.Run("SELECT ts FROM events"));
    Node.AddKafkaTable("stamps", Kafka.Brokers(), "stamps", "",
        "<struct (ts <named TIMESTAMP [i64]>) (kind i32) (side i32) (qty f64)>");
    const auto text = std::make_shared<TAnswerText>();
    auto sent = Node.Send("SELECT window_start, count(*), max(ts) "
        "FROM HOP(stamps, ts, INTERVAL '1' SECOND, INTERVAL '1' SECOND) GROUP BY window_start", text);
    // Times 1.5 s and 2.5 s last: window 0 closes, window 1 holds 1.5 s.
    std::vector<std::string> expected = {"1970-01-01T00:00:00.000000Z,2,1970-01-01T00:00:00.500000Z"};
    ASSERT_TRUE(AwaitRows(*text, expected)) << testing::PrintToString(RowsSoFar(*text));
    EXPECT_TRUE(NoMoreRows(*text, expected)) << testing::PrintToString(RowsSoFar(*text));
    // Times 3.2 s and 2.5 s: window 1 closes, window 2 holds 2.5 s.
    produce(0, {16 * Second / 5});
    expected.push_back("1970-01-01T00:00:01.000000Z,1,1970-01-01T00:00:01.500000Z");
    ASSERT_TRUE(AwaitRows(*text, expected)) << testing::PrintToString(RowsSoFar(*text));
    EXPECT_TRUE(NoMoreRows(*text, expected)) << testing::PrintToString(RowsSoFar(*text));
    ASSERT_NO_FATAL_FAILURE(CancelTailing(Node, sent));

    // Sliding windows of 2 s from 250 ms over the same times. The least last time is 2.5 s:
    // [0.25 s, 2.25 s) closes, [1.25 s, 3.25 s) holds 1.5 s, 2.5 s and 3.2 s.
    const auto sliding = std::make_shared<TAnswerText>();
    auto slidingSent = Node.Send("SELECT window_start, count(*), max(ts) FROM HOP(stamps, ts, "
        "INTERVAL '1' SECOND, INTERVAL '2' SECOND, INTERVAL '250' MILLISECOND) GROUP BY window_start", sliding);
    expected = {"1970-01-01T00:00:00.250000Z,3,1970-01-01T00:00:01.500000Z"};
    ASSERT_TRUE(AwaitRows(*sliding, expected)) << testing::PrintToString(RowsSoFar(*sliding));
    EXPECT_TRUE(NoMoreRows(*sliding, expected)) << testing::PrintToString(RowsSoFar(*sliding));
    // The least last time 3.2 s is before the end 3.25 s: the window stays open.
    produce(1, {4 * Second});
    EXPECT_TRUE(NoMoreRows(*sliding, expected)) << testing::PrintToString(RowsSoFar(*sliding));
    // At 4 s it closes with 1.5 s, 2.5 s and 3.2 s.
    produce(0, {4 * Second});
    expected.push_back("1970-01-01T00:00:01.250000Z,3,1970-01-01T00:00:03.200000Z");
    ASSERT_TRUE(AwaitRows(*sliding, expected)) << testing::PrintToString(RowsSoFar(*sliding));
    EXPECT_TRUE(NoMoreRows(*sliding, expected)) << testing::PrintToString(RowsSoFar(*sliding));
    ASSERT_NO_FATAL_FAILURE(CancelTailing(Node, slidingSent));
}

// The windows of a stream that probes a join with a Parquet table close while it tails: the
// built table passes the watermarks of the stream on.
TEST_F(KafkaQuery, HopWindowsJoinAParquetTable) {
    ASSERT_NO_FATAL_FAILURE(AddSyms(Node));
    AddMessage(2, 1);
    Kafka.Flush();
    const auto text = std::make_shared<TAnswerText>();
    auto sent = SendTailing(Node, Kafka, "SELECT window_start, s.name, count(*) FROM HOP(stream, ts, 4, 4) h "
        "JOIN syms s ON h.kind = s.id WHERE s.id < 3 GROUP BY window_start, s.name", text);
    // The least time, 9, closes windows 0 and 4.
    std::map<std::pair<int64_t, int32_t>, int64_t> windows;
    for (const auto& row : Rows) {
        if (row.Ts < 8 && row.Kind < 3) {
            ++windows[{row.Ts / 4 * 4, row.Kind}];
        }
    }
    std::vector<std::string> expected;
    for (const auto& [key, count] : windows) {
        expected.push_back(std::format("{},k{},{}", key.first, key.second, count));
    }
    ASSERT_TRUE(AwaitRows(*text, expected)) << testing::PrintToString(RowsSoFar(*text));
    EXPECT_TRUE(NoMoreRows(*text, expected)) << testing::PrintToString(RowsSoFar(*text));
    ASSERT_NO_FATAL_FAILURE(CancelTailing(Node, sent));
}

// An outer join builds the table, its null-supplying side, also on the symmetric join table,
// which would hold the watermarks of the stream to its end.
TEST_F(KafkaQuery, HopWindowsOuterJoinAParquetTable) {
    ASSERT_NO_FATAL_FAILURE(AddSyms(Node));
    Node.Settings().Join.Table = NScheduler::EJoinTableKind::Symmetric;
    AddMessage(2, 1);
    Kafka.Flush();
    const auto text = std::make_shared<TAnswerText>();
    auto sent = SendTailing(Node, Kafka, "SELECT window_start, count(*), count(s.name) FROM HOP(stream, ts, 4, 4) h "
        "LEFT JOIN (SELECT id, name FROM syms WHERE id < 3) s ON h.kind = s.id GROUP BY window_start", text);
    // Kinds 3 and 4 find no name: times 3 and 4.
    const std::vector<std::string> expected = {"0,4,3", "4,4,3"};
    ASSERT_TRUE(AwaitRows(*text, expected)) << testing::PrintToString(RowsSoFar(*text));
    EXPECT_TRUE(NoMoreRows(*text, expected)) << testing::PrintToString(RowsSoFar(*text));
    ASSERT_NO_FATAL_FAILURE(CancelTailing(Node, sent));
}

// A table that starts at the end skips the messages written before its query.
TEST_F(KafkaQuery, StartsAtTheEnd) {
    ASSERT_TRUE(Node.Run("SELECT ts FROM events"));
    Node.AddKafkaTable("recent", Kafka.Brokers(), "events", "start = latest");
    const auto text = std::make_shared<TAnswerText>();
    auto [query, answer] = Node.Send("SELECT ts FROM recent", text);
    const auto old = static_cast<int64_t>(Rows.size());
    // Written until rows come, as the reads start at the end some time after the query.
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    for (int32_t partition = 0; RowsSoFar(*text).empty() && std::chrono::steady_clock::now() < deadline;
        partition = (partition + 1) % 3)
    {
        AddMessage(partition, 1);
        Kafka.Flush();
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
    const auto rows = RowsSoFar(*text);
    ASSERT_FALSE(rows.empty());
    for (const auto& row : rows) {
        int64_t ts = 0;
        ASSERT_EQ(std::from_chars(row.data(), row.data() + row.size(), ts).ec, std::errc{}) << row;
        EXPECT_GE(ts, old);
    }
    Node.Cancel(query);
    ASSERT_EQ(answer.wait_for(std::chrono::seconds(10)), std::future_status::ready);
    EXPECT_FALSE(answer.get().Response);
    Node.AwaitGraphs();
}

// Two queries read the same partitions at once, each with a consumer of its own; each gets
// every row once.
TEST_F(KafkaQuery, ConcurrentQueriesReadEveryRowOnce) {
    // After one query the node's scheduler knows the node.
    ASSERT_TRUE(Node.Run("SELECT ts FROM events"));
    rd_kafka_mock_start_request_tracking(Kafka.Cluster());
    // The reads of both queries wait for their end offsets, so they overlap.
    Kafka.Delay(ListOffsetsRequest, 6, 2000);
    auto first = Node.Send("SELECT ts FROM events");
    auto second = Node.Send("SELECT ts FROM events");
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (Kafka.Requests(ListOffsetsRequest) < 6 && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    ASSERT_EQ(Kafka.Requests(ListOffsetsRequest), 6u);
    // Both read every partition now.
    ASSERT_NE(first.second.wait_for(std::chrono::seconds(0)), std::future_status::ready);
    ASSERT_NE(second.second.wait_for(std::chrono::seconds(0)), std::future_status::ready);
    std::vector<std::string> expected;
    for (const auto& row : Rows) {
        expected.push_back(std::to_string(row.Ts));
    }
    for (auto* sent : {&first, &second}) {
        ASSERT_EQ(sent->second.wait_for(std::chrono::seconds(30)), std::future_status::ready);
        const auto response = sent->second.get();
        ASSERT_TRUE(response.Response) << response.Response.error().what();
        EXPECT_EQ(SortedRows(*response.Response), Sorted(expected));
    }
    Node.AwaitGraphs();
}

// The partitions of a topic on brokers that are down are awaited off the compile thread: a Parquet
// query on the node runs meanwhile, and the Kafka query fails once the wait times out.
TEST(KafkaErrors, AwaitsThePartitionsOffTheCompileThread) {
    TMockKafka kafka;
    kafka.CreateTopic("events", 1);
    constexpr auto Timeout = std::chrono::seconds(2);
    TKafkaNode node(TKafkaReader::DefaultInboxBytes, Timeout);
    // A read without an end needs the partition count too.
    node.AddKafkaTable("events", kafka.Brokers(), "events", "");
    ASSERT_NO_FATAL_FAILURE(AddSyms(node));
    // After one query the node's scheduler knows the node.
    ASSERT_TRUE(node.Run("SELECT id FROM syms"));
    kafka.SetDown(true);
    const auto start = std::chrono::steady_clock::now();
    auto sent = node.Send("SELECT ts FROM events");
    // Its compile job asks for the partitions before the Parquet query's job runs.
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    const auto parquetStart = std::chrono::steady_clock::now();
    const auto parquet = node.Run("SELECT name FROM syms WHERE id = 3");
    EXPECT_LT(std::chrono::steady_clock::now() - parquetStart, std::chrono::seconds(1));
    ASSERT_TRUE(parquet) << parquet.error().what();
    EXPECT_EQ(SortedRows(*parquet), std::vector<std::string>{"k3"});
    ASSERT_NE(sent.second.wait_for(std::chrono::seconds(0)), std::future_status::ready);
    ASSERT_EQ(sent.second.wait_for(std::chrono::seconds(30)), std::future_status::ready);
    EXPECT_GE(std::chrono::steady_clock::now() - start, Timeout);
    kafka.SetDown(false);
    const auto response = sent.second.get();
    ASSERT_FALSE(response.Response);
    const std::string error = response.Response.error().what();
    EXPECT_NE(error.find(std::format("Kafka topic 'events' on '{}'", kafka.Brokers())), std::string::npos) << error;
}

// Any live broker gives the partition count: with the controller down and the leader up, a query
// answers at once. Admin requests such as DescribeTopics would wait for the controller.
TEST(KafkaErrors, AsksAnyBrokerForThePartitions) {
    TMockKafka kafka;
    // The mock names broker 0 as the controller but numbers its brokers from 1.
    ASSERT_EQ(rd_kafka_mock_broker_add(kafka.Cluster(), 0), RD_KAFKA_RESP_ERR_NO_ERROR);
    kafka.CreateTopic("events", 1);
    ASSERT_EQ(rd_kafka_mock_partition_set_leader(kafka.Cluster(), "events", 0, 1), RD_KAFKA_RESP_ERR_NO_ERROR);
    const std::array rows{MakeRow(1)};
    kafka.Produce("events", 0, Value(rows));
    kafka.Flush();
    TKafkaNode node(TKafkaReader::DefaultInboxBytes, std::chrono::seconds(3));
    node.AddKafkaTable("events", kafka.Brokers(), "events", "end = latest");
    // After one query the node's scheduler knows the node, and its consumers know the controller.
    ASSERT_TRUE(node.Run("SELECT ts FROM events"));
    ASSERT_EQ(rd_kafka_mock_broker_set_down(kafka.Cluster(), 0), RD_KAFKA_RESP_ERR_NO_ERROR);
    // Until the consumers see the disconnect.
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    const auto start = std::chrono::steady_clock::now();
    const auto answer = node.Run("SELECT ts FROM events");
    EXPECT_LT(std::chrono::steady_clock::now() - start, std::chrono::seconds(1));
    ASSERT_TRUE(answer) << answer.error().what();
    EXPECT_EQ(SortedRows(*answer), std::vector<std::string>{"1"});
}

// The requests for one topic on brokers that are down share one call: they fail after one timeout,
// not one each.
TEST(KafkaErrors, AsksOnceForTheRequestsOfATopic) {
    TMockKafka kafka;
    kafka.CreateTopic("events", 1);
    kafka.SetDown(true);
    // Declared before the node, which answers them until it stops.
    std::array<std::promise<std::expected<int32_t, std::string>>, 4> answers;
    std::vector<std::future<std::expected<int32_t, std::string>>> futures;
    for (auto& answer : answers) {
        futures.push_back(answer.get_future());
    }
    constexpr auto Timeout = std::chrono::seconds(1);
    TKafkaNode node(TKafkaReader::DefaultInboxBytes, Timeout);
    const auto start = std::chrono::steady_clock::now();
    for (auto& answer : answers) {
        node.Reader()->Partitions(kafka.Brokers(), "events", [&answer](std::expected<int32_t, std::string> partitions) {
            answer.set_value(std::move(partitions));
        });
    }
    for (auto& future : futures) {
        ASSERT_EQ(future.wait_for(std::chrono::seconds(30)), std::future_status::ready);
        const auto partitions = future.get();
        ASSERT_FALSE(partitions);
        EXPECT_NE(partitions.error().find(std::format("Kafka topic 'events' on '{}'", kafka.Brokers())),
            std::string::npos) << partitions.error();
    }
    const auto elapsed = std::chrono::steady_clock::now() - start;
    EXPECT_GE(elapsed, Timeout);
    EXPECT_LT(elapsed, 2 * Timeout);
    kafka.SetDown(false);
}

// A topic deleted during a read fails the query, naming the topic.
TEST(KafkaErrors, FailsTheReadOfADeletedTopic) {
    TMockKafka kafka;
    kafka.CreateTopic("events", 1);
    for (int64_t message = 0; message < 3000; ++message) {
        const std::array rows{MakeRow(message)};
        kafka.Produce("events", 0, Value(rows));
    }
    kafka.Flush();
    TKafkaNode node(128);
    node.AddKafkaTable("events", kafka.Brokers(), "events", "end = latest");
    rd_kafka_mock_start_request_tracking(kafka.Cluster());
    std::optional<std::pair<TActorId, std::future<TExecuteQueryResponse>>> sent;
    // Retried until the node's scheduler knows the node; the topic goes once the read fetches.
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (kafka.Requests(FetchRequest) == 0 && std::chrono::steady_clock::now() < deadline) {
        if (!sent || sent->second.wait_for(std::chrono::seconds(0)) == std::future_status::ready) {
            sent = node.Send("SELECT ts FROM events");
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    ASSERT_GT(kafka.Requests(FetchRequest), 0u);
    kafka.DeleteTopic("events");
    ASSERT_EQ(sent->second.wait_for(std::chrono::seconds(30)), std::future_status::ready);
    const auto response = sent->second.get();
    ASSERT_FALSE(response.Response);
    EXPECT_NE(std::string(response.Response.error().what()).find("Kafka topic 'events' partition 0"), std::string::npos)
        << response.Response.error().what();
    node.AwaitGraphs();
}

// An outage that loses the request for the end offset fails the read instead of reading an empty
// partition: librdkafka still reports that request as a success, with no offset.
TEST(KafkaErrors, FailsAReadWhoseEndOffsetIsLost) {
    TMockKafka kafka;
    kafka.CreateTopic("events", 1);
    const std::array rows{MakeRow(1)};
    kafka.Produce("events", 0, Value(rows));
    kafka.Flush();
    TKafkaNode node;
    node.AddKafkaTable("events", kafka.Brokers(), "events", "end = latest");
    rd_kafka_mock_start_request_tracking(kafka.Cluster());
    // The brokers go down while they hold the request.
    kafka.Delay(ListOffsetsRequest, 1, 2000);
    std::optional<std::pair<TActorId, std::future<TExecuteQueryResponse>>> sent;
    // Retried until the node's scheduler knows the node.
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (kafka.Requests(ListOffsetsRequest) == 0 && std::chrono::steady_clock::now() < deadline) {
        if (!sent || sent->second.wait_for(std::chrono::seconds(0)) == std::future_status::ready) {
            sent = node.Send("SELECT ts FROM events");
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    ASSERT_GT(kafka.Requests(ListOffsetsRequest), 0u);
    kafka.SetDown(true);
    ASSERT_EQ(sent->second.wait_for(std::chrono::seconds(30)), std::future_status::ready);
    kafka.SetDown(false);
    const auto response = sent->second.get();
    ASSERT_FALSE(response.Response);
    EXPECT_NE(std::string(response.Response.error().what()).find("Kafka topic 'events' partition 0"), std::string::npos)
        << response.Response.error().what();
    EXPECT_NE(std::string(response.Response.error().what()).find("end offset is unknown"), std::string::npos)
        << response.Response.error().what();
    node.AwaitGraphs();
}

// An inbox far smaller than the topic pauses the partition again and again; no message is lost
// or read twice.
TEST(KafkaBackpressure, ReadsATopicLargerThanTheInbox) {
    TMockKafka kafka;
    kafka.CreateTopic("events", 1);
    std::vector<std::string> expected;
    for (int64_t message = 0; message < 2000; ++message) {
        const std::array rows{MakeRow(2 * message), MakeRow(2 * message + 1)};
        kafka.Produce("events", 0, Value(rows));
        expected.push_back(std::to_string(rows[0].Ts));
        expected.push_back(std::to_string(rows[1].Ts));
    }
    kafka.Flush();
    TKafkaNode node(1024);
    node.AddKafkaTable("events", kafka.Brokers(), "events", "end = latest");
    const auto answer = node.Run("SELECT ts FROM events");
    ASSERT_TRUE(answer) << answer.error().what();
    EXPECT_EQ(SortedRows(*answer), Sorted(expected));
}

// A read without an end whose inbox nobody empties pauses its partition; once the inbox closes,
// the partition is resumed and free, and the next query reads it through the same consumer.
TEST(KafkaBackpressure, StopsAPausedReadWithoutAnEnd) {
    TMockKafka kafka;
    kafka.CreateTopic("events", 1);
    std::vector<std::string> expected;
    for (int64_t message = 0; message < 2000; ++message) {
        const std::array rows{MakeRow(2 * message), MakeRow(2 * message + 1)};
        kafka.Produce("events", 0, Value(rows));
        expected.push_back(std::to_string(rows[0].Ts));
        expected.push_back(std::to_string(rows[1].Ts));
    }
    kafka.Flush();
    TKafkaNode node(1024);
    node.AddKafkaTable("events", kafka.Brokers(), "events", "end = latest");
    const auto inbox = node.Reader()->Read(kafka.Brokers(), "events", 0, TKafkaReadMode{}, [](auto) {});
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (!inbox->Full() && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    // The actor pauses in the step that filled the inbox, before it sees the close.
    ASSERT_TRUE(inbox->Full());
    inbox->Close();
    const auto answer = node.Run("SELECT ts FROM events");
    ASSERT_TRUE(answer) << answer.error().what();
    EXPECT_EQ(SortedRows(*answer), Sorted(expected));
}

namespace {

// Per window: its start, count(*) and sum(ts).
using TWindows = std::vector<std::tuple<uint64_t, int64_t, int64_t>>;

struct TClosedWindows {
    std::mutex Lock;
    TWindows Windows;
};

// Two partitions with times in column ts, each read by its lane of a gather, through HOP (tumbling
// windows of 10) and the windowed aggregate of count(*) and sum(ts) by the window start, which
// drops or fails on a late row by `late`.
class TPartitionWindows {
public:
    explicit TPartitionWindows(ELateRows late = ELateRows::Fail) {
        using namespace NQdb::NScheduler;
        auto& types = TestTypes();
        const auto& rowType = *types.MakeStruct({{"ts", types.MakeInteger()}});
        auto hopPlan = PlanHop(rowType, "ts", {"ts"}, true, 10, 10, 0);
        if (!hopPlan) {
            throw std::runtime_error(hopPlan.error().what());
        }
        const auto hopCode = MakeHopCode(Compiler_.CompileHop(rowType, 0), std::move(*hopPlan));
        // count(*) and sum(ts) by the window start, which HOP adds after ts.
        const auto& windowed = *types.MakeStruct({{"ts", types.MakeInteger()}, {"window_start", types.MakeInteger()}});
        const auto spec = NKernel::BuildAggregateKernelSpec(types, TestAnnotation(), windowed, {"window_start"}, {
            {.Name = "n", .Func = "count"},
            {.Name = "s", .Func = "sum", .Arg = NQumir::MakeIntrusive<NQumir::NAst::TIdentExpr>(NQumir::TLocation{}, "ts")},
        });
        const auto kernel = NTest::CompileAggregateKernel(Compiler_, spec, EPipelineSinkKind::WindowedAggregate);
        auto aggregateCode = std::make_shared<TKernelCode>(TKernelCode{
            .Slot = kernel.Slot,
            .Words = NTest::AggregateWords(kernel, {}, FallbackPipelineWindowRows,
                TAggregateWindow{.Column = 1, .Width = 8, .Late = late}),
        });
        auto sinkCode = std::make_shared<TSinkCode>([](void* raw, const TRowSet& rows) {
            auto& windows = *static_cast<TClosedWindows*>(raw);
            std::lock_guard lock(windows.Lock);
            for (int64_t row = 0; row < rows.RowCount; ++row) {
                windows.Windows.emplace_back(
                    reinterpret_cast<const uint64_t*>(rows.Columns[0].Data)[row],
                    reinterpret_cast<const int64_t*>(rows.Columns[1].Data)[row],
                    reinterpret_cast<const int64_t*>(rows.Columns[2].Data)[row]);
            }
            return ETaskResult::OK;
        });
        // The aggregate passes its bound on after the windows it closes.
        sinkCode->WriteWatermark = [](void*, TWatermark) {
            return ETaskResult::OK;
        };

        // Partition p is read by lane p of the gather; its inbox wakes the lane once the scheduler is there.
        auto& gather = Graph_.AddConnection(std::make_unique<TGatherConnection>(4));
        gather.Resize(2, 1);
        auto& hopToAggregate = Graph_.AddConnection(std::make_unique<TOneToOneConnection>(1));
        auto& aggregateToSink = Graph_.AddConnection(std::make_unique<TOneToOneConnection>(1));
        std::array<TTaskNode*, 2> scans{};
        for (size_t p = 0; p < 2; ++p) {
            Inboxes_[p] = std::make_shared<TKafkaInbox>(TKafkaReader::DefaultInboxBytes, [this, p](auto) {
                Wakes_[p]();
            }, [] {});
            auto state = std::make_shared<NLowering::TSchedulerSourceState>();
            state->OwnedSource = MakeSource("<struct (ts i64)>", {Inboxes_[p]});
            state->Source = state->OwnedSource.get();
            state->Source->TrackEventTime("ts", AnyDedupKeys);
            scans[p] = &Graph_.AddOwnedNode(std::make_unique<TSourceTask>(
                NLowering::MakeSourceCode(true), std::move(state), TOutputPort{.Connection = &gather, .Lane = p}));
        }
        auto& hop = Graph_.AddOwnedNode(std::make_unique<THopTask>(hopCode,
            TInputPort{.Connection = &gather}, TOutputPort{.Connection = &hopToAggregate}));
        auto& aggregate = Graph_.AddOwnedNode(std::make_unique<TKernelTask>(aggregateCode,
            std::vector{TInputPort{.Connection = &hopToAggregate}}, TOutputPort{.Connection = &aggregateToSink}));
        Aggregate_ = static_cast<const TKernelTask*>(aggregate.Task);
        auto& sink = Graph_.AddOwnedNode(std::make_unique<TSinkTask>(
            sinkCode, Closed_, TInputPort{.Connection = &aggregateToSink}));
        for (size_t p = 0; p < 2; ++p) {
            Graph_.AddEdge(*scans[p], hop, gather, p, 0);
        }
        Graph_.AddEdge(hop, aggregate, hopToAggregate);
        Graph_.AddEdge(aggregate, sink, aggregateToSink);

        Scheduler_ = std::make_unique<TThreadedScheduler>(Unwrap(Graph_.Seal()), TestWorkerPool(), 2);
        Channel_ = std::make_unique<TSchedulerChannel>(*Scheduler_);
        for (size_t p = 0; p < 2; ++p) {
            Wakes_[p] = [this, scan = scans[p]] {
                Channel_->Notify(scan);
            };
        }
    }

    TKafkaInbox& Inbox(size_t partition) {
        return *Inboxes_[partition];
    }

    void Push(size_t partition, int64_t offset, std::initializer_list<int64_t> times) {
        std::string value;
        for (const auto time : times) {
            Append(value, time);
        }
        Inboxes_[partition]->Push({{.Offset = offset, .Value = std::move(value)}});
    }

    // The windows closed once `count` of them came, with room for a wrong one to come too.
    TWindows Settle(size_t count) {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        while (Closed().size() < count && std::chrono::steady_clock::now() < deadline) {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(150));
        return Closed();
    }

    TWindows Closed() {
        std::lock_guard lock(Closed_->Lock);
        return Closed_->Windows;
    }

    std::expected<void, NQumir::TError> Run() {
        return Scheduler_->Run();
    }

    uint64_t LateWindowRows() const {
        return Aggregate_->LateWindowRows();
    }

private:
    TKernelCompiler Compiler_{{.Types = SharedTestTypes(), .Annotation = TestAnnotation()}};
    std::shared_ptr<TClosedWindows> Closed_ = std::make_shared<TClosedWindows>();
    std::array<std::shared_ptr<TKafkaInbox>, 2> Inboxes_;
    std::array<std::function<void()>, 2> Wakes_;
    NScheduler::TTaskGraph Graph_;
    const NScheduler::TKernelTask* Aggregate_ = nullptr;
    std::unique_ptr<NScheduler::TThreadedScheduler> Scheduler_;
    std::unique_ptr<NScheduler::TSchedulerChannel> Channel_;
};

} // namespace

// Why per-partition order is enough: each lane reads one partition, so its W only rises. A gather
// sends the minimum of its lanes' W, and a later row of partition p has a time >= W_p >= that
// minimum, so no row is late; it passes batches whole, so each batch of HOP is still sorted. Two
// partitions with interleaved times: a silent partition holds every window open, the windows close
// at the minimum, and the end emits the rest.
TEST(KafkaEventTime, PartitionLanesCloseWindowsAtTheirMinimum) {
    TPartitionWindows windows;
    std::vector<TWindows> seen;
    std::thread driver([&] {
        // W of partition 0 reaches 23; partition 1 has sent nothing, so its W is 0 and nothing closes.
        windows.Push(0, 0, {1, 4, 12});
        windows.Push(0, 1, {15, 23});
        seen.push_back(windows.Settle(0));
        // The minimum is 14: window 0 closes, window 10 holds 14.
        windows.Push(1, 0, {2, 9, 14});
        seen.push_back(windows.Settle(1));
        // The minimum is 23: window 10 closes.
        windows.Push(1, 1, {16, 27, 31});
        seen.push_back(windows.Settle(2));
        // Older than partition 1's 27 and 31, yet not late: window 20 is open.
        windows.Push(0, 2, {24});
        seen.push_back(windows.Settle(2));
        windows.Inbox(0).Finish();
        windows.Inbox(1).Finish();
    });
    const auto run = windows.Run();
    driver.join();
    ASSERT_TRUE(Succeeded(run));
    ASSERT_EQ(seen.size(), 4u);
    EXPECT_EQ(seen[0], TWindows{});
    EXPECT_EQ(seen[1], (TWindows{{0, 4, 16}}));
    EXPECT_EQ(seen[2], (TWindows{{0, 4, 16}, {10, 4, 57}}));
    EXPECT_EQ(seen[3], seen[2]);
    EXPECT_EQ(windows.Closed(), (TWindows{{0, 4, 16}, {10, 4, 57}, {20, 3, 74}, {30, 1, 31}}));
}

// An idle partition leaves the minimum: the other closes windows alone, and with both idle W
// stays. A partition back with rows holds the minimum at its own W again; a row of a window that
// closed while its partition was idle fails the query with late = fail.
TEST(KafkaEventTime, AnIdlePartitionLeavesTheMinimum) {
    TPartitionWindows windows;
    std::vector<TWindows> seen;
    std::thread driver([&] {
        // Partition 1 has sent nothing: it holds every window.
        windows.Push(0, 0, {1, 4, 12});
        windows.Push(0, 1, {15, 23});
        seen.push_back(windows.Settle(0));
        // Idle, it leaves the minimum to partition 0's 23: windows 0 and 10 close.
        windows.Inbox(1).MarkIdle(0);
        seen.push_back(windows.Settle(2));
        // Both idle: W stays at 23.
        windows.Inbox(0).MarkIdle(2);
        seen.push_back(windows.Settle(2));
        // Partition 1 back alone: its 31 closes window 20.
        windows.Push(1, 0, {31});
        seen.push_back(windows.Settle(3));
        // Partition 0 back at 45: partition 1 holds window 30 open at 31.
        windows.Push(0, 2, {45});
        seen.push_back(windows.Settle(3));
        // Partition 1 idle again: 45 closes window 30, and its 35 comes back late.
        windows.Inbox(1).MarkIdle(1);
        seen.push_back(windows.Settle(4));
        windows.Push(1, 1, {35});
    });
    const auto run = windows.Run();
    driver.join();
    ASSERT_FALSE(run);
    EXPECT_NE(std::string(run.error().what()).find(
        "windowed aggregate: a row of a closed window: a partition that was idle came back below the watermark; "
        "late = fail of its table fails the query on a late row"), std::string::npos) << run.error().what();
    const TWindows closed = {{0, 2, 5}, {10, 2, 27}, {20, 1, 23}, {30, 1, 31}};
    ASSERT_EQ(seen.size(), 6u);
    EXPECT_EQ(seen[0], TWindows{});
    EXPECT_EQ(seen[1], TWindows(closed.begin(), closed.begin() + 2));
    EXPECT_EQ(seen[2], seen[1]);
    EXPECT_EQ(seen[3], TWindows(closed.begin(), closed.begin() + 3));
    EXPECT_EQ(seen[4], seen[3]);
    EXPECT_EQ(seen[5], closed);
}

// With late = drop the rows of the closed window are dropped and counted, and the query goes on:
// the other row of the batch is in an open window, and the end emits it.
TEST(KafkaEventTime, AnIdlePartitionBackBelowTheWatermarkLosesItsLateRows) {
    TPartitionWindows windows(ELateRows::Drop);
    std::vector<TWindows> seen;
    std::thread driver([&] {
        // The steps of AnIdlePartitionLeavesTheMinimum up to the late rows.
        windows.Push(0, 0, {1, 4, 12});
        windows.Push(0, 1, {15, 23});
        windows.Inbox(1).MarkIdle(0);
        seen.push_back(windows.Settle(2));
        windows.Inbox(0).MarkIdle(2);
        windows.Push(1, 0, {31});
        seen.push_back(windows.Settle(3));
        windows.Push(0, 2, {45});
        windows.Inbox(1).MarkIdle(1);
        seen.push_back(windows.Settle(4));
        // 35 and 38 are of window 30, which 45 closed; 47 is of window 40, which 45 holds open.
        windows.Push(1, 1, {35, 38, 47});
        windows.Inbox(0).Finish();
        windows.Inbox(1).Finish();
    });
    const auto run = windows.Run();
    driver.join();
    ASSERT_TRUE(Succeeded(run));
    const TWindows closed = {{0, 2, 5}, {10, 2, 27}, {20, 1, 23}, {30, 1, 31}};
    ASSERT_EQ(seen.size(), 3u);
    EXPECT_EQ(seen[0], TWindows(closed.begin(), closed.begin() + 2));
    EXPECT_EQ(seen[1], TWindows(closed.begin(), closed.begin() + 3));
    EXPECT_EQ(seen[2], closed);
    EXPECT_EQ(windows.Closed(), (TWindows{{0, 2, 5}, {10, 2, 27}, {20, 1, 23}, {30, 1, 31}, {40, 2, 92}}));
    EXPECT_EQ(windows.LateWindowRows(), 2u);
}
