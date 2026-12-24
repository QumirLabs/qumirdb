#include "test_types.h"
#include "test_util.h"

#include <qdbd/sources/kafka/table.h>

#include <qdb/plan/types/date.h>
#include <qdb/plan/types/type_text.h>

#include <qumir/error.h>
#include <qumir/parser/type.h>

#include <gtest/gtest.h>

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <expected>
#include <format>
#include <fstream>
#include <initializer_list>
#include <memory>
#include <optional>
#include <ranges>
#include <stdexcept>
#include <string>
#include <string_view>
#include <unordered_set>
#include <vector>

using namespace NQdb;
using namespace NQdb::NKafka;
using NQumir::NAst::TFloatType;
using NQumir::NAst::TIntegerType;

namespace {

constexpr std::string_view EventsSchema = "<struct (ts i64) (user i32) (amount f64) (day <named DATE [i32]>)>";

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
    return TKafkaTable::Load(path);
}

std::string LoadError(std::string_view text) {
    auto table = LoadFile(text);
    return table ? std::string{} : table.error().what();
}

// A source of the rows of `schema` from `input`, with the columns and the codec a table of
// that schema gives its scans.
std::unique_ptr<ISource> MakeSource(
    std::string_view schema,
    std::shared_ptr<TKafkaMessages> input,
    std::optional<std::unordered_set<std::string>> restrictedColumns = std::nullopt)
{
    const auto& fields = NQumir::NAst::TMaybeType<NQumir::NAst::TStructType>(
        ParseTypeText(TestTypes(), schema)).Cast()->Fields;
    auto codec = TRawCodec::Make(fields);
    if (!codec) {
        throw std::runtime_error(codec.error());
    }
    return std::make_unique<TKafkaSource>(
        "t.kafka",
        KafkaColumns(fields),
        restrictedColumns,
        std::make_shared<const TRawCodec>(std::move(*codec)),
        std::move(input));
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
    auto loaded = TKafkaTable::Load(path);
    ASSERT_TRUE(loaded) << loaded.error().what();
    const auto& table = *loaded;
    EXPECT_EQ(table->Brokers(), "localhost:9092,localhost:9093");
    EXPECT_EQ(table->Topic(), "events");
    EXPECT_EQ(table->Path(), path);
    EXPECT_EQ(table->Stats(), nullptr);
    EXPECT_EQ(table->MakeLookupSource(), nullptr);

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

TEST(KafkaTable, ScanFailsNamingTheTable) {
    TTempDir dir;
    const auto path = (dir.Path() / "events.kafka").string();
    std::ofstream(path) << EventsFile;
    const auto table = TKafkaTable::Load(path);
    ASSERT_TRUE(table) << table.error().what();
    try {
        (*table)->MakeSource(std::nullopt, std::nullopt, {}, nullptr);
        FAIL() << "a scan of a Kafka table started";
    } catch (const NQumir::TError& error) {
        EXPECT_EQ(std::string(error.what()), "cannot scan Kafka table '" + path + "': nothing reads topic 'events' yet");
    }
}

TEST(KafkaTable, RefusesColumnsThatAreNotFixedWidth) {
    for (const std::string_view type : {
        "<named Nullable [i64]>", "string", "bool", "<named DECIMAL [12 2]>", "<named DATE [i64]>", "i128"})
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

TEST(KafkaSource, DecodesSeveralRowsPerMessage) {
    auto input = std::make_shared<TKafkaMessages>();
    input->Push(Pack({{1, 7, 1.5, 20000}, {2, 8, -2.25, 20001}}));
    input->Push(Pack({{3, 9, 0.125, 20002}}));
    auto source = MakeSource(EventsSchema, input);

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
}

TEST(KafkaSource, DecodesNarrowColumns) {
    auto input = std::make_shared<TKafkaMessages>();
    std::string value;
    Append(value, int8_t{-3}, uint16_t{65000}, 2.5f, uint64_t{1} << 63);
    Append(value, int8_t{127}, uint16_t{1}, -0.75f, uint64_t{5});
    input->Push(value);
    auto source = MakeSource("<struct (a i8) (b u16) (c f32) (d u64)>", input);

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
    auto input = std::make_shared<TKafkaMessages>();
    input->Push("");
    input->Push(Pack({{1, 7, 1.5, 20000}}));
    input->Push("");
    auto source = MakeSource(EventsSchema, input);
    TRowSet rows;
    ASSERT_TRUE(source->Next(rows));
    EXPECT_EQ(rows.RowCount, 1);
    Release(&rows);

    input->Push("");
    EXPECT_FALSE(source->Next(rows));
}

TEST(KafkaSource, RefusesAValueOfPartialRows) {
    auto input = std::make_shared<TKafkaMessages>();
    input->Push(Pack({{1, 7, 1.5, 20000}}) + "x");
    auto source = MakeSource(EventsSchema, input);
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
    auto input = std::make_shared<TKafkaMessages>();
    input->Push(Pack({{1, 7, 1.5, 20000}, {2, 8, -2.25, 20001}}));
    auto source = MakeSource(EventsSchema, input, std::unordered_set<std::string>{"amount", "ts"});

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
    auto input = std::make_shared<TKafkaMessages>();
    auto source = MakeSource(EventsSchema, input);
    TUserFilter filter;

    input->Push(Pack({{1, 7, 1.5, 20000}, {2, 8, -2.25, 20001}, {3, 7, 4.0, 20002}}));
    TRowSet rows;
    ASSERT_TRUE(source->NextFiltered(rows, filter));
    ASSERT_EQ(rows.RowCount, 3);
    ASSERT_EQ(rows.Selection, filter.Kept.data());
    EXPECT_EQ(filter.Kept, (std::vector<uint8_t>{1, 0, 1}));
    EXPECT_EQ(At<int64_t>(rows, 0, 2), 3);
    EXPECT_EQ(At<double>(rows, 2, 2), 4.0);
    Release(&rows);

    // A batch the filter drops whole comes back empty.
    input->Push(Pack({{4, 8, 1.0, 20003}}));
    ASSERT_TRUE(source->NextFiltered(rows, filter));
    EXPECT_EQ(rows.RowCount, 0);
    EXPECT_FALSE(filter.OthersFirst);
    EXPECT_FALSE(source->NextFiltered(rows, filter));
}
