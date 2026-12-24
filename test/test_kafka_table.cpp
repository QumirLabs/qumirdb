#include "test_types.h"

#include <qdbd/sources/kafka/table.h>

#include <qdb/plan/types/date.h>

#include <qumir/error.h>
#include <qumir/parser/type.h>

#include <gtest/gtest.h>

#include <unistd.h>

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <format>
#include <fstream>
#include <initializer_list>
#include <ranges>
#include <string>
#include <string_view>
#include <unordered_set>
#include <vector>

using namespace NQdb;
using namespace NQdb::NKafka;
using NQumir::NAst::TFloatType;
using NQumir::NAst::TIntegerType;

namespace {

// A table file in the temp directory, removed with the object.
class TTableFile {
public:
    explicit TTableFile(std::string_view text)
        : Path_((std::filesystem::temp_directory_path()
            / std::format("kafka_table_{}_{}.kafka", ::getpid(), NextId_++)).string())
    {
        std::ofstream(Path_) << text;
    }

    ~TTableFile() {
        std::filesystem::remove(Path_);
    }

    const std::string& Path() const {
        return Path_;
    }

private:
    static inline int NextId_ = 0;
    const std::string Path_;
};

constexpr std::string_view EventsFile =
    "[kafka]\n"
    "brokers = localhost:9092,localhost:9093\n"
    "topic = events\n"
    "codec = raw\n"
    "schema = <struct (ts i64) (user i32) (amount f64) (day <named DATE [i32]>)>\n";

struct TEvent {
    int64_t Ts;
    int32_t User;
    double Amount;
    int32_t Day;
};

// A message value of `events` in the wire format: the columns of each row packed in schema order.
std::string Pack(std::initializer_list<TEvent> events) {
    std::string value;
    auto append = [&](const auto& field) {
        value.append(reinterpret_cast<const char*>(&field), sizeof(field));
    };
    for (const auto& event : events) {
        append(event.Ts);
        append(event.User);
        append(event.Amount);
        append(event.Day);
    }
    return value;
}

template <typename T>
T At(const TRowSet& rows, size_t column, size_t row) {
    T value;
    std::memcpy(&value, rows.Columns[column].Data + row * sizeof(T), sizeof(T));
    return value;
}

std::shared_ptr<const TKafkaTable> Load(const TTableFile& file) {
    auto table = TKafkaTable::Load(file.Path());
    if (!table) {
        throw table.error();
    }
    return *table;
}

std::string LoadError(std::string_view text) {
    TTableFile file(text);
    auto table = TKafkaTable::Load(file.Path());
    return table ? std::string{} : table.error().what();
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
    TTableFile file(EventsFile);
    const auto table = Load(file);
    EXPECT_EQ(table->Brokers(), "localhost:9092,localhost:9093");
    EXPECT_EQ(table->Topic(), "events");
    EXPECT_EQ(table->Path(), file.Path());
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

TEST(KafkaTable, RefusesColumnsThatAreNotFixedWidth) {
    for (const std::string_view type : {
        "<named Nullable [i64]>", "string", "bool", "<named DECIMAL [12 2]>", "<named DATE [i64]>", "i128"})
    {
        const auto error = LoadError(std::format(
            "[kafka]\nbrokers = b:9092\ntopic = t\ncodec = raw\nschema = <struct (ts i64) (bad {})>\n", type));
        EXPECT_NE(error.find("column 'bad' has type"), std::string::npos) << type << ": " << error;
    }
}

TEST(KafkaTable, RefusesAMissingKey) {
    for (const std::string_view key : {"brokers", "topic", "codec", "schema"}) {
        std::string text;
        for (const auto line : std::views::split(EventsFile, '\n')) {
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
    TTableFile file(EventsFile);
    const auto table = Load(file);
    table->Messages()->Push(Pack({{1, 7, 1.5, 20000}, {2, 8, -2.25, 20001}}));
    table->Messages()->Push(Pack({{3, 9, 0.125, 20002}}));
    auto source = table->MakeSource(std::nullopt, std::nullopt, {}, nullptr);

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

TEST(KafkaSource, RefusesAValueOfPartialRows) {
    TTableFile file(EventsFile);
    const auto table = Load(file);
    table->Messages()->Push(Pack({{1, 7, 1.5, 20000}}) + "x");
    auto source = table->MakeSource(std::nullopt, std::nullopt, {}, nullptr);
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
    TTableFile file(EventsFile);
    const auto table = Load(file);
    table->Messages()->Push(Pack({{1, 7, 1.5, 20000}, {2, 8, -2.25, 20001}}));
    auto source = table->MakeSource(std::nullopt, std::unordered_set<std::string>{"amount", "ts"}, {}, nullptr);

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
    TTableFile file(EventsFile);
    const auto table = Load(file);
    auto source = table->MakeSource(std::nullopt, std::nullopt, {}, nullptr);
    TUserFilter filter;

    table->Messages()->Push(Pack({{1, 7, 1.5, 20000}, {2, 8, -2.25, 20001}, {3, 7, 4.0, 20002}}));
    TRowSet rows;
    ASSERT_TRUE(source->NextFiltered(rows, filter));
    ASSERT_EQ(rows.RowCount, 3);
    ASSERT_EQ(rows.Selection, filter.Kept.data());
    EXPECT_EQ(filter.Kept, (std::vector<uint8_t>{1, 0, 1}));
    EXPECT_EQ(At<int64_t>(rows, 0, 2), 3);
    EXPECT_EQ(At<double>(rows, 2, 2), 4.0);
    Release(&rows);

    // A batch the filter drops whole comes back empty.
    table->Messages()->Push(Pack({{4, 8, 1.0, 20003}}));
    ASSERT_TRUE(source->NextFiltered(rows, filter));
    EXPECT_EQ(rows.RowCount, 0);
    EXPECT_FALSE(filter.OthersFirst);
    EXPECT_FALSE(source->NextFiltered(rows, filter));
}
