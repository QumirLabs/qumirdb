#include <gtest/gtest.h>

#include <qdb/io/parquet/column_scan.h>
#include <qdb/io/parquet/decimal_storage.h>
#include <qdb/io/parquet/row_id.h>
#include <qdb/io/parquet/source.h>
#include <qdb/io/parquet/row_id.h>
#include <qdb/io/row_layouts.h>
#include <qdb/io/synthetic/table.h>
#include <qdb/io/table_files.h>
#include <qdb/io/text/sink.h>
#include <qdb/kernel/abi.h>
#include <qdb/plan/ops/source.h>
#include <qdb/plan/types/date.h>
#include <qdb/modules/qumirdb.h>
#include <qdb/modules/qumirdb_runtime.h>
#include <qdb/modules/qumirdb_types.h>
#include <qdb/plan/types/decimal.h>
#include <qdb/plan/types/literals.h>
#include <qdb/plan/types/nullable.h>
#include <qdb/scheduler/slot.h>

#include <qumir/ir/type.h>

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstddef>
#include <cstring>
#include <deque>
#include <fstream>
#include <functional>
#include <limits>
#include <map>
#include <optional>
#include <set>
#include <span>
#include <sstream>
#include <thread>
#include <tuple>
#include <vector>

#include <arrow/api.h>
#include <arrow/io/api.h>
#include <parquet/arrow/writer.h>
#include <parquet/column_page.h>
#include <parquet/column_writer.h>
#include <parquet/file_reader.h>
#include <parquet/file_writer.h>
#include <parquet/metadata.h>
#include <parquet/schema.h>

#include "test_types.h"
#include "test_util.h"

using namespace NQdb;

namespace {

using TColumnNames = std::unordered_set<std::string>;

// The entry of a dictionary string column that row `row` codes.
std::string DictionaryEntry(const TColumn& column, int64_t row) {
    const auto code = reinterpret_cast<const int32_t*>(column.Data)[row];
    const auto& dictionary = *column.Dictionary;
    EXPECT_GE(code, 0);
    EXPECT_LT(code, dictionary.Size);
    const auto begin = dictionary.Offsets[code];
    return {reinterpret_cast<const char*>(dictionary.Data) + begin,
        static_cast<size_t>(dictionary.Offsets[code + 1] - begin)};
}

// Scans the first column of a parquet file, a decimal, at the width of its storage.
std::vector<std::optional<__int128>> ScanDecimalStorage(const std::string& path, NQdb::TDecimalSpec spec) {
    NQdb::TParquetFile file(path);
    auto source = file.MakeSource();
    const int32_t width = NQdb::DecimalStorageBytes(spec);
    std::vector<std::optional<__int128>> scanned;
    TRowSet rowSet{};
    while (source->Next(rowSet)) {
        const auto& column = rowSet.Columns[0];
        for (int64_t row = 0; row < rowSet.RowCount; ++row) {
            if (column.Mask && !(column.Mask[(column.MaskBitOffset + row) / 8] >> ((column.MaskBitOffset + row) % 8) & 1)) {
                scanned.push_back(std::nullopt);
                continue;
            }
            __int128 value = 0;
            if (width == 8) {
                int64_t narrow;
                std::memcpy(&narrow, column.Data + row * 8, sizeof(narrow));
                value = narrow;
            } else {
                std::memcpy(&value, column.Data + row * 16, sizeof(value));
            }
            scanned.push_back(value);
        }
        NQdb::Release(&rowSet);
    }
    return scanned;
}

} // namespace

TEST(IOTest, ParquetRoundtrip) {
    const TTempDir dir;
    const std::string path = (dir.Path() / "test_io_qdb.parquet").string();

    arrow::Int64Builder ids;
    arrow::StringBuilder names;
    arrow::DoubleBuilder values;
    arrow::BooleanBuilder flags;

    (void)ids.AppendValues({1, 2, 3});
    (void)names.AppendValues({"alice", "bob", "carol"});
    (void)values.AppendValues({1.5, 2.5, 3.5});
    (void)flags.AppendValues(std::vector<bool>{true, false, true});

    auto schema = arrow::schema({
        arrow::field("id", arrow::int64(), false),
        arrow::field("name", arrow::utf8()),
        arrow::field("value", arrow::float64()),
        arrow::field("flag", arrow::boolean()),
    });
    auto batch = arrow::RecordBatch::Make(schema, 3, {
        ids.Finish().ValueOrDie(),
        names.Finish().ValueOrDie(),
        values.Finish().ValueOrDie(),
        flags.Finish().ValueOrDie(),
    });
    WriteParquet(path, batch);

    auto source = NQdb::TParquetFile(path).MakeSource();
    const auto& s = source->Schema(TestTypes());

    ASSERT_EQ(s.Columns.size(), 4u);
    EXPECT_EQ(s.Columns[0].Name, "id");
    EXPECT_EQ(s.Columns[1].Name, "name");
    EXPECT_EQ(s.Columns[2].Name, "value");
    EXPECT_EQ(s.Columns[3].Name, "flag");
    EXPECT_FALSE(IsNullableType(s.Columns[0].Type));
    EXPECT_TRUE(IsNullableType(s.Columns[1].Type));
    EXPECT_TRUE(IsNullableType(s.Columns[2].Type));
    EXPECT_TRUE(IsNullableType(s.Columns[3].Type));
    EXPECT_EQ(UnwrapNullableType(s.Columns[1].Type)->Kind,
        NQumir::NAst::TStringType::TypeId);

    auto structType = NQumir::NAst::TMaybeType<NQumir::NAst::TStructType>(
        StructTypeFromSchema(TestTypes(), s));
    ASSERT_TRUE(structType);
    EXPECT_EQ(structType.Cast()->Fields[1].second, s.Columns[1].Type);

    TRowSet rowSet = {};
    ASSERT_TRUE(source->Next(rowSet));
    EXPECT_EQ(rowSet.RowCount, 3);
    EXPECT_EQ(rowSet.ColumnCount, 4);

    std::ostringstream out;
    NQdb::TConsoleSink sink(s, out);
    sink.Write(rowSet);
    sink.Flush();

    auto result = out.str();
    EXPECT_NE(result.find("alice"), std::string::npos);
    EXPECT_NE(result.find("1.5"), std::string::npos);
    EXPECT_NE(result.find("true"), std::string::npos);

    NQdb::Release(&rowSet);

    ASSERT_FALSE(source->Next(rowSet));
}

// A corrupt data page is an error, not the end of the data.
TEST(IOTest, ParquetCorruptPageIsAnError) {
    const TTempDir dir;
    const std::string path = (dir.Path() / "test_io_qdb_corrupt_page.parquet").string();

    arrow::Int64Builder ids;
    for (int64_t i = 0; i < 1000; ++i) {
        ASSERT_TRUE(ids.Append(i / 10).ok());
    }
    auto table = arrow::Table::FromRecordBatches({arrow::RecordBatch::Make(
        arrow::schema({arrow::field("a", arrow::int64(), false)}), 1000, {ids.Finish().ValueOrDie()})}).ValueOrDie();
    // Arrow decompresses ZSTD pages, snappy.oz SNAPPY pages.
    for (const auto codec : {arrow::Compression::ZSTD, arrow::Compression::SNAPPY}) {
        auto properties = parquet::WriterProperties::Builder()
            .compression(codec)
            ->disable_dictionary()
            ->build();
        {
            auto outfile = arrow::io::FileOutputStream::Open(path).ValueOrDie();
            ASSERT_TRUE(parquet::arrow::WriteTable(
                *table, arrow::default_memory_pool(), outfile, 1000, properties).ok());
        }

        // Overwrite the start of the first data page body; the footer stays intact.
        {
            std::fstream file(path, std::ios::in | std::ios::out | std::ios::binary);
            file.seekp(24);
            const std::string garbage(16, '\xFF');
            file.write(garbage.data(), garbage.size());
        }

        NQdb::TParquetFile file(path);
        auto source = file.MakeSource();
        TRowSet rowSet = {};
        EXPECT_THROW(source->Next(rowSet), NQumir::TError) << codec;
    }
}

// A row group whose chunk yields more or fewer values than its rows is refused by the path and
// the row group, not read with every row after it shifted: whether the footer's num_rows is
// false, or the num_values of the chunk agrees with it and the pages hold another count. An
// empty row group that ends a scan or a lane is no exception.
TEST(IOTest, ScanRefusesARowGroupWhoseRowsDisagreeWithItsValues) {
    const TTempDir dir;
    const std::string path = (dir.Path() / "test_io_qdb_row_count.parquet").string();
    constexpr int64_t rowGroupRows = 10000;
    // A zigzag varint of Thrift's compact protocol, overlong up to `width` bytes.
    auto varint = [](int64_t value, size_t width = 0) {
        auto zigzag = static_cast<uint64_t>((value << 1) ^ (value >> 63));
        std::string bytes;
        while (zigzag >= 0x80) {
            bytes.push_back(static_cast<char>(zigzag | 0x80));
            zigzag >>= 7;
        }
        bytes.push_back(static_cast<char>(zigzag));
        while (bytes.size() < width) {
            bytes.back() = static_cast<char>(bytes.back() | 0x80);
            bytes.push_back(0);
        }
        return bytes;
    };
    struct TCase {
        // The row group that disagrees, and the values its chunk holds.
        int RowGroup;
        int64_t Written;
        // The footer's num_rows of that row group, and num_values of its chunk if `Values`.
        int64_t Claimed;
        bool Values;
        // The row groups of each source, as lanes of a scan get them.
        std::vector<std::optional<std::vector<int>>> Lanes = {std::nullopt};
    };
    for (const auto& [rowGroup, written, claimed, values, lanes] : std::vector<TCase>{
        {0, rowGroupRows, rowGroupRows + 1, false},
        {0, rowGroupRows, rowGroupRows - 1, false},
        {0, rowGroupRows + 1, rowGroupRows, true},
        {0, rowGroupRows - 1, rowGroupRows, true},
        {2, rowGroupRows - 1, 0, false},
        {1, rowGroupRows - 1, 0, false, {std::vector<int>{0, 1}, std::vector<int>{2}}},
    }) {
        const std::string label = "row group " + std::to_string(rowGroup) + ": " + std::to_string(written)
            + " values as " + std::to_string(claimed) + (values ? " rows and values" : " rows")
            + (lanes.size() > 1 ? " in lanes" : "");
        {
            auto schema = arrow::schema({arrow::field("id", arrow::int64(), false)});
            auto output = arrow::io::FileOutputStream::Open(path).ValueOrDie();
            auto writer = parquet::arrow::FileWriter::Open(*schema, arrow::default_memory_pool(), output,
                parquet::default_writer_properties()).ValueOrDie();
            int64_t row = 0;
            for (int group = 0; group < 3; ++group) {
                const int64_t rows = group == rowGroup ? written : rowGroupRows;
                arrow::Int64Builder ids;
                for (const int64_t end = row + rows; row < end; ++row) {
                    ASSERT_TRUE(ids.Append(row).ok());
                }
                ASSERT_TRUE(writer->WriteTable(*arrow::Table::Make(schema, {ids.Finish().ValueOrDie()}), rows).ok());
            }
            ASSERT_TRUE(writer->Close().ok());
            ASSERT_TRUE(output->Close().ok());
        }
        std::string bytes;
        {
            std::ifstream in(path, std::ios::binary);
            bytes.assign(std::istreambuf_iterator<char>(in), {});
        }
        auto patch = [&](const std::string& before, const std::string& after) {
            const auto found = bytes.find(before);
            ASSERT_NE(found, std::string::npos) << label;
            ASSERT_EQ(before.size(), after.size()) << label;
            bytes.replace(found, before.size(), after);
        };
        // All i64: the RowGroup's total_byte_size (field 2) and num_rows (field 3), and its
        // chunk's num_values (field 5) and total_uncompressed_size (field 6). The first match is
        // the row group's: the others have other rows, or come after it.
        const auto metadata = parquet::ParquetFileReader::OpenFile(path)->metadata();
        const auto totalBytes = metadata->RowGroup(rowGroup)->total_byte_size();
        const auto chunkBytes = metadata->RowGroup(rowGroup)->ColumnChunk(0)->total_uncompressed_size();
        const auto claimedBytes = varint(claimed, varint(written).size());
        patch("\x16" + varint(totalBytes) + "\x16" + varint(written), "\x16" + varint(totalBytes) + "\x16" + claimedBytes);
        if (values) {
            patch("\x16" + varint(written) + "\x16" + varint(chunkBytes), "\x16" + claimedBytes + "\x16" + varint(chunkBytes));
        }
        {
            std::ofstream out(path, std::ios::binary | std::ios::trunc);
            out.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
        }

        NQdb::TParquetFile file(path);
        TRowSet rowSet{};
        try {
            for (const auto& rowGroups : lanes) {
                auto source = file.MakeSource(rowGroups);
                while (source->Next(rowSet)) {
                    NQdb::Release(&rowSet);
                }
            }
            ADD_FAILURE() << label << " was read";
        } catch (const NQumir::TError& error) {
            const std::string message = error.what();
            EXPECT_NE(message.find(path), std::string::npos) << label << ": " << message;
            EXPECT_NE(message.find("row group " + std::to_string(rowGroup) + " "), std::string::npos)
                << label << ": " << message;
        }
    }
}

// A page with fewer values than its definition levels promise is refused by the path and the
// column: Arrow returns the values there are without an error. Strings read as values and as
// codes, integers, doubles and FLBA decimals, in the encodings that carry their own count.
TEST(IOTest, ScanRefusesAPageWithFewerValuesThanItsLevels) {
    const TTempDir dir;
    const std::string path = (dir.Path() / "test_io_qdb_value_count.parquet").string();
    constexpr int64_t half = 4096;
    {
        const auto decimalType = arrow::decimal128(30, 2);
        arrow::StringBuilder strings;
        arrow::Int64Builder integers;
        arrow::DoubleBuilder doubles;
        arrow::Decimal128Builder decimals(decimalType);
        const std::vector<arrow::ArrayBuilder*> builders = {&strings, &integers, &doubles, &decimals};
        for (auto* builder : builders) {
            ASSERT_TRUE(builder->AppendNulls(half).ok());
        }
        for (int64_t row = 0; row < half; ++row) {
            ASSERT_TRUE(strings.Append("row-" + std::to_string(row)).ok());
            ASSERT_TRUE(integers.Append(row).ok());
            ASSERT_TRUE(doubles.Append(static_cast<double>(row)).ok());
            ASSERT_TRUE(decimals.Append(arrow::Decimal128(row)).ok());
        }
        auto schema = arrow::schema({
            arrow::field("s", arrow::utf8()),
            arrow::field("i", arrow::int64()),
            arrow::field("d", arrow::float64()),
            arrow::field("m", decimalType),
        });
        auto table = arrow::Table::Make(schema, {strings.Finish().ValueOrDie(), integers.Finish().ValueOrDie(),
            doubles.Finish().ValueOrDie(), decimals.Finish().ValueOrDie()});
        parquet::WriterProperties::Builder properties;
        properties.disable_dictionary()
            ->compression(parquet::Compression::UNCOMPRESSED)
            ->encoding("s", parquet::Encoding::DELTA_LENGTH_BYTE_ARRAY)
            ->encoding("i", parquet::Encoding::DELTA_BINARY_PACKED)
            ->encoding("d", parquet::Encoding::BYTE_STREAM_SPLIT)
            ->encoding("m", parquet::Encoding::BYTE_STREAM_SPLIT);
        auto output = arrow::io::FileOutputStream::Open(path).ValueOrDie();
        ASSERT_TRUE(parquet::arrow::WriteTable(
            *table, arrow::default_memory_pool(), output, 2 * half, properties.build()).ok());
        ASSERT_TRUE(output->Close().ok());
    }
    // The rows of `column` that are not NULL.
    auto countValues = [&](const std::string& column, bool codes) {
        std::vector<TDictionaryColumn> dictionaryColumns;
        if (codes) {
            dictionaryColumns.push_back({.Name = column});
        }
        auto source = NQdb::TParquetFile(path).MakeSource(std::nullopt, TColumnNames{column}, dictionaryColumns);
        int64_t values = 0;
        TRowSet rowSet{};
        while (source->Next(rowSet)) {
            for (int64_t row = 0; row < rowSet.RowCount; ++row) {
                values += IsValid(rowSet.Columns[0], row);
            }
            NQdb::Release(&rowSet);
        }
        return values;
    };
    const std::vector<std::pair<std::string, bool>> reads = {
        {"s", false}, {"s", true}, {"i", false}, {"d", false}, {"m", false}};
    for (const auto& [column, codes] : reads) {
        EXPECT_EQ(countValues(column, codes), half) << column << (codes ? " as codes" : "");
    }

    // The levels of a page are a run of 4096 zeros and a run of 4096 ones; make both ones.
    std::string bytes;
    {
        std::ifstream in(path, std::ios::binary);
        bytes.assign(std::istreambuf_iterator<char>(in), {});
    }
    const std::string levels("\x80\x40\x00\x80\x40\x01", 6);
    int patched = 0;
    for (auto at = bytes.find(levels); at != std::string::npos; at = bytes.find(levels, at + levels.size())) {
        bytes[at + 2] = 0x01;
        ++patched;
    }
    ASSERT_EQ(patched, 4);
    {
        std::ofstream out(path, std::ios::binary | std::ios::trunc);
        out.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
    }
    for (const auto& [column, codes] : reads) {
        const std::string label = column + (codes ? " as codes" : "");
        try {
            const int64_t values = countValues(column, codes);
            ADD_FAILURE() << label << " was read with " << values << " values";
        } catch (const NQumir::TError& error) {
            EXPECT_NE(std::string(error.what()).find(path + ": row group 0 has fewer values of column '" + column + "'"),
                std::string::npos) << label << ": " << error.what();
        }
    }
}

TEST(IOTest, ParquetReadsDoNotTouchArrowDefaultPoolUnderSystemAllocator) {
    const TTempDir dir;
    const std::string path = (dir.Path() / "test_io_qdb_pool.parquet").string();
    arrow::Int64Builder ids;
    ASSERT_TRUE(ids.AppendValues({1, 2, 3}).ok());
    WriteParquet(path, arrow::RecordBatch::Make(
        arrow::schema({arrow::field("id", arrow::int64(), false)}), 3, {ids.Finish().ValueOrDie()}));

    auto* pool = arrow::default_memory_pool();
    const int64_t total = pool->total_bytes_allocated();
    auto source = NQdb::TParquetFile(path).MakeSource();
    TRowSet rowSet = {};
    ASSERT_TRUE(source->Next(rowSet));
    EXPECT_EQ(rowSet.RowCount, 3);
    NQdb::Release(&rowSet);
    EXPECT_EQ(pool->total_bytes_allocated(), total);
}

TEST(IOTest, NullsInColumn) {
    const TTempDir dir;
    const std::string path = (dir.Path() / "test_io_qdb_nulls.parquet").string();

    arrow::Int64Builder ids;
    (void)ids.Append(10);
    (void)ids.AppendNull();
    (void)ids.Append(30);

    auto schema = arrow::schema({arrow::field("id", arrow::int64())});
    auto batch = arrow::RecordBatch::Make(schema, 3, {ids.Finish().ValueOrDie()});
    WriteParquet(path, batch);

    auto source = NQdb::TParquetFile(path).MakeSource();

    TRowSet rowSet = {};
    ASSERT_TRUE(source->Next(rowSet));

    const auto& col = rowSet.Columns[0];
    ASSERT_NE(col.Mask, nullptr);
    // Arrow validity bitmap: 1 = valid, 0 = null, bit-packed within each byte
    auto isValid = [&](int row) {
        return (col.Mask[row / 8] >> (row % 8)) & 1;
    };
    EXPECT_NE(isValid(0), 0); // row 0: valid
    EXPECT_EQ(isValid(1), 0); // row 1: null
    EXPECT_NE(isValid(2), 0); // row 2: valid

    std::ostringstream out;
    const auto outSchema = source->Schema(TestTypes());
    NQdb::TConsoleSink sink(outSchema, out);
    sink.Write(rowSet);
    sink.Flush();
    EXPECT_NE(out.str().find("NULL"), std::string::npos);

    NQdb::Release(&rowSet);
}

TEST(IOTest, ParquetRowGroupRangeSource) {
    const TTempDir dir;
    const std::string path = (dir.Path() / "test_io_qdb_rowgroups.parquet").string();

    arrow::Int64Builder ids;
    arrow::Int64Builder payload;
    (void)ids.AppendValues({1, 2, 3, 4, 5});
    (void)payload.AppendValues({10, 20, 30, 40, 50});

    auto schema = arrow::schema({
        arrow::field("id", arrow::int64(), false),
        arrow::field("payload", arrow::int64(), false),
    });
    auto batch = arrow::RecordBatch::Make(schema, 5, {
        ids.Finish().ValueOrDie(),
        payload.Finish().ValueOrDie(),
    });
    WriteParquet(path, batch, 2);

    NQdb::TParquetFile file(path);
    auto rowGroups = file.ScanRowGroups();
    ASSERT_EQ(rowGroups.size(), 3u);
    EXPECT_EQ(rowGroups[0].RowCount, 2);
    EXPECT_EQ(rowGroups[1].RowCount, 2);
    EXPECT_EQ(rowGroups[2].RowCount, 1);

    const auto projectedGroups = file.ScanRowGroups(TColumnNames{"id"});
    // Planning metadata must not alter a table shared by other scan aliases.
    EXPECT_EQ(file.Schema(TestTypes()).Columns.size(), 2u);
    EXPECT_EQ(file.ScanRowGroups()[0].ByteSize, rowGroups[0].ByteSize);
    auto projected = file.MakeSource(std::nullopt, TColumnNames{"id"});
    ASSERT_EQ(projected->Schema(TestTypes()).Columns.size(), 1u);
    ASSERT_EQ(projectedGroups.size(), rowGroups.size());
    for (size_t rg = 0; rg < rowGroups.size(); ++rg) {
        EXPECT_EQ(projectedGroups[rg].RowGroup, rowGroups[rg].RowGroup);
        EXPECT_EQ(projectedGroups[rg].RowCount, rowGroups[rg].RowCount);
        EXPECT_GT(projectedGroups[rg].ByteSize, 0);
        EXPECT_LT(projectedGroups[rg].ByteSize, rowGroups[rg].ByteSize);
    }
    const std::vector<std::string> columnNames{
        "payload",
        "id",
        "payload",
    };
    auto reader = file.MakeLookupSource()->CompileReader(columnNames);
    const std::vector<TPhysicalRowId> rowIds{
        MakeParquetRowId(2, 0),
        MakeParquetRowId(0, 1),
        MakeParquetRowId(1, 0),
    };
    TRowSet lookupRows{};
    const auto read = reader->ReadRows(rowIds, lookupRows);
    ASSERT_TRUE(read) << read.error().what();
    ASSERT_EQ(lookupRows.RowCount, 3);
    ASSERT_EQ(lookupRows.ColumnCount, 3);
    const auto* outPayload =
        reinterpret_cast<const int64_t*>(lookupRows.Columns[0].Data);
    const auto* outIds =
        reinterpret_cast<const int64_t*>(lookupRows.Columns[1].Data);
    const auto* outPayloadAgain =
        reinterpret_cast<const int64_t*>(lookupRows.Columns[2].Data);
    EXPECT_EQ(std::vector<int64_t>(outPayload, outPayload + 3),
        (std::vector<int64_t>{50, 20, 30}));
    EXPECT_EQ(std::vector<int64_t>(outIds, outIds + 3),
        (std::vector<int64_t>{5, 2, 3}));
    EXPECT_EQ(std::vector<int64_t>(outPayloadAgain, outPayloadAgain + 3),
        (std::vector<int64_t>{50, 20, 30}));
    Release(&lookupRows);

    auto split = file.MakeSource(std::vector<int>{1}, TColumnNames{"id"});
    EXPECT_EQ(split->Stats().get(), file.Stats().get());
    TRowSet rowSet = {};
    ASSERT_TRUE(split->Next(rowSet));
    ASSERT_EQ(rowSet.RowCount, 2);
    ASSERT_EQ(rowSet.ColumnCount, 1);
    ASSERT_EQ(split->Schema(TestTypes()).Columns.size(), 1u);
    EXPECT_EQ(split->Schema(TestTypes()).Columns[0].Name, "id");
    const auto* values = reinterpret_cast<const int64_t*>(rowSet.Columns[0].Data);
    EXPECT_EQ(values[0], 3);
    EXPECT_EQ(values[1], 4);
    NQdb::Release(&rowSet);
    EXPECT_FALSE(split->Next(rowSet));

    for (const auto& group : file.ScanRowGroups(TColumnNames{})) {
        EXPECT_EQ(group.ByteSize, 0);
    }
    auto noColumns = file.MakeSource(std::nullopt, TColumnNames{});
    int64_t rowCount = 0;
    while (noColumns->Next(rowSet)) {
        EXPECT_EQ(rowSet.ColumnCount, 0);
        rowCount += rowSet.RowCount;
        NQdb::Release(&rowSet);
    }
    EXPECT_EQ(rowCount, 5);
}

int main(int argc, char** argv) {
    ::testing::InitGoogleTest(&argc, argv);
    return RUN_ALL_TESTS();
}

namespace {

// Writes 7 rows in row groups of 3: (0,0..2) (1,0..2) (2,0).
std::string WriteRowIdFixture(const TTempDir& dir) {
    const std::string path = (dir.Path() / "test_io_qdb_row_id.parquet").string();
    arrow::Int64Builder ids;
    arrow::Int64Builder payload;
    (void)ids.AppendValues({1, 2, 3, 4, 5, 6, 7});
    (void)payload.AppendValues({10, 20, 30, 40, 50, 60, 70});
    auto batch = arrow::RecordBatch::Make(
        arrow::schema({
            arrow::field("id", arrow::int64(), false),
            arrow::field("payload", arrow::int64(), false),
        }),
        7,
        {ids.Finish().ValueOrDie(), payload.Finish().ValueOrDie()});
    WriteParquet(path, batch, 3);
    return path;
}

// Drains a source, returning the row-id column of every row in scan order.
std::vector<TPhysicalRowId> DrainRowIds(
    ISource& source,
    int32_t rowIdColumn,
    std::vector<int64_t>* firstColumn = nullptr)
{
    std::vector<TPhysicalRowId> rowIds;
    TRowSet rowSet = {};
    while (source.Next(rowSet)) {
        const auto* ids = reinterpret_cast<const TPhysicalRowId*>(
            rowSet.Columns[rowIdColumn].Data);
        const auto* values = firstColumn
            ? reinterpret_cast<const int64_t*>(rowSet.Columns[0].Data)
            : nullptr;
        for (int64_t row = 0; row < rowSet.RowCount; ++row) {
            rowIds.push_back(ids[row]);
            if (values) {
                firstColumn->push_back(values[row]);
            }
        }
        Release(&rowSet);
    }
    return rowIds;
}

const std::vector<TPhysicalRowId> ExpectedRowIds = {
    MakeParquetRowId(0, 0), MakeParquetRowId(0, 1), MakeParquetRowId(0, 2),
    MakeParquetRowId(1, 0), MakeParquetRowId(1, 1), MakeParquetRowId(1, 2),
    MakeParquetRowId(2, 0),
};

} // namespace

TEST(IOTest, RowIdColumnIsAppendedAfterFileColumns) {
    const TTempDir dir;
    NQdb::TParquetFile file(WriteRowIdFixture(dir));

    // Without the request the synthetic column does not exist.
    auto idOnly = file.MakeSource(std::nullopt, TColumnNames{"id"});
    ASSERT_EQ(idOnly->Schema(TestTypes()).Columns.size(), 1u);
    EXPECT_EQ(idOnly->Schema(TestTypes()).Columns[0].Name, "id");

    auto source = file.MakeSource(
        std::nullopt, TColumnNames{"id", InternalRowIdColumnName});
    ASSERT_EQ(source->Schema(TestTypes()).Columns.size(), 2u);
    EXPECT_EQ(source->Schema(TestTypes()).Columns[0].Name, "id");
    EXPECT_EQ(source->Schema(TestTypes()).Columns[1].Name, InternalRowIdColumnName);

    // Arrow coalesces row groups into one record batch, so this also covers
    // a batch whose rows straddle several row groups.
    std::vector<int64_t> ids;
    const auto rowIds = DrainRowIds(*source, 1, &ids);
    EXPECT_EQ(rowIds, ExpectedRowIds);
    EXPECT_EQ(ids, (std::vector<int64_t>{1, 2, 3, 4, 5, 6, 7}));

    // The locator halves decode back to the row group and the offset in it.
    for (size_t row = 0; row < rowIds.size(); ++row) {
        const auto rowGroup = ParquetRowGroup(rowIds[row]);
        const auto offset = ParquetRowOffset(rowIds[row]);
        EXPECT_EQ(rowGroup, static_cast<uint32_t>(row / 3));
        EXPECT_EQ(offset, static_cast<uint32_t>(row % 3));
    }
}

TEST(IOTest, RowIdColumnWithoutAnyFileColumn) {
    const TTempDir dir;
    NQdb::TParquetFile file(WriteRowIdFixture(dir));
    const TColumnNames rowIdOnly{InternalRowIdColumnName};
    auto source = file.MakeSource(std::nullopt, rowIdOnly);
    ASSERT_EQ(source->Schema(TestTypes()).Columns.size(), 1u);
    EXPECT_EQ(source->Schema(TestTypes()).Columns[0].Name, InternalRowIdColumnName);

    TRowSet rowSet = {};
    ASSERT_TRUE(source->Next(rowSet));
    EXPECT_EQ(rowSet.ColumnCount, 1);
    Release(&rowSet);

    auto fresh = file.MakeSource(std::nullopt, rowIdOnly);
    EXPECT_EQ(DrainRowIds(*fresh, 0), ExpectedRowIds);
}

TEST(IOTest, RowIdColumnKeepsFileWideLocatorsInSplitScans) {
    const TTempDir dir;
    NQdb::TParquetFile file(WriteRowIdFixture(dir));
    const TColumnNames columns{"id", InternalRowIdColumnName};

    // A split source scans one row group but must still report file-wide
    // locators, otherwise a later lookup would read the wrong rows.
    auto split = file.MakeSource(std::vector<int>{1}, columns);
    std::vector<int64_t> ids;
    const auto rowIds = DrainRowIds(*split, 1, &ids);
    EXPECT_EQ(rowIds, (std::vector<TPhysicalRowId>{
        MakeParquetRowId(1, 0),
        MakeParquetRowId(1, 1),
        MakeParquetRowId(1, 2),
    }));
    EXPECT_EQ(ids, (std::vector<int64_t>{4, 5, 6}));

    auto tail = file.MakeSource(std::vector<int>{2}, columns);
    EXPECT_EQ(DrainRowIds(*tail, 1),
        (std::vector<TPhysicalRowId>{MakeParquetRowId(2, 0)}));

    auto empty = file.MakeSource(std::vector<int>{}, columns);
    EXPECT_TRUE(DrainRowIds(*empty, 1).empty());
}

TEST(IOTest, SplitSourceRebuildsFromItsFileAndScanParameters) {
    const TTempDir dir;
    const auto path = WriteRowIdFixture(dir);
    NQdb::TParquetFile file(path);
    const ITable& table = file;
    EXPECT_EQ(table.Path(), path);

    // A scan task makes its split from the spec's row groups and columns.
    auto split = table.MakeSource(
        std::vector<int>{1}, TColumnNames{"id", InternalRowIdColumnName}, {}, nullptr);
    std::vector<int64_t> ids;
    EXPECT_EQ(DrainRowIds(*split, 1, &ids), (std::vector<TPhysicalRowId>{
        MakeParquetRowId(1, 0),
        MakeParquetRowId(1, 1),
        MakeParquetRowId(1, 2),
    }));
    EXPECT_EQ(ids, (std::vector<int64_t>{4, 5, 6}));
}

TEST(IOTest, ScannedRowIdsResolveBackToTheirRows) {
    const TTempDir dir;
    const auto path = WriteRowIdFixture(dir);
    NQdb::TParquetFile file(path);
    auto source = file.MakeSource(
        std::nullopt, TColumnNames{"id", InternalRowIdColumnName});
    std::vector<int64_t> ids;
    const auto rowIds = DrainRowIds(*source, 1, &ids);
    ASSERT_EQ(rowIds.size(), 7u);

    // Feed the locators the scan produced back into a lookup and check that
    // every row comes back with the payload of the row the scan saw.
    const std::vector<std::string> columns{"payload", "id"};
    auto reader = file.MakeLookupSource()->CompileReader(columns);
    TRowSet lookup = {};
    const auto read = reader->ReadRows(rowIds, lookup);
    ASSERT_TRUE(read) << read.error().what();
    ASSERT_EQ(lookup.RowCount, 7);
    ASSERT_EQ(lookup.ColumnCount, 2);
    const auto* payload = reinterpret_cast<const int64_t*>(lookup.Columns[0].Data);
    const auto* lookedUpIds = reinterpret_cast<const int64_t*>(lookup.Columns[1].Data);
    for (size_t row = 0; row < rowIds.size(); ++row) {
        EXPECT_EQ(lookedUpIds[row], ids[row]) << "row " << row;
        EXPECT_EQ(payload[row], ids[row] * 10) << "row " << row;
    }
    Release(&lookup);
}

// A chunk without a value per row fails the lookup, naming the file and the column, instead of
// giving the values of other rows. Values outside a narrow integer type are truncated, and the
// num_rows of a page is ignored, as in the scan.
TEST(IOTest, LookupRefusesAChunkWithoutAValuePerRow) {
    const TTempDir dir;
    const std::string path = (dir.Path() / "test_io_qdb_lookup_chunk_values.parquet").string();
    parquet::SchemaDescriptor schema;
    schema.Init(parquet::schema::GroupNode::Make("schema", parquet::Repetition::REQUIRED,
        {parquet::schema::PrimitiveNode::Make("v", parquet::Repetition::REQUIRED, parquet::Type::INT32,
            parquet::ConvertedType::INT_8)}));
    // The first three rows of two row groups of two rows, a page per value. `values` are those of
    // the first chunk, and every page header claims `pageRows` rows.
    auto lookup = [&](const std::vector<int32_t>& values, int32_t pageRows)
        -> std::expected<std::vector<int>, NQumir::TError>
    {
        auto output = arrow::io::FileOutputStream::Open(path).ValueOrDie();
        EXPECT_TRUE(output->Write("PAR1", 4).ok());
        auto footer = parquet::FileMetaDataBuilder::Make(&schema, parquet::default_writer_properties());
        for (const auto& chunk : {values, std::vector<int32_t>{302, 303}}) {
            auto* rowGroup = footer->AppendRowGroup();
            rowGroup->set_num_rows(2);
            auto writer = parquet::PageWriter::Open(
                output, parquet::Compression::UNCOMPRESSED, rowGroup->NextColumnChunk());
            for (const int32_t& value : chunk) {
                writer->WriteDataPage(parquet::DataPageV2(arrow::Buffer::Wrap(&value, 1), 1, 0, pageRows,
                    parquet::Encoding::PLAIN, 0, 0, sizeof(value)));
            }
            writer->Close(false, false);
            rowGroup->Finish(static_cast<int64_t>(chunk.size() * sizeof(int32_t)), 0);
        }
        parquet::WriteFileMetaData(*footer->Finish(), output.get());
        EXPECT_TRUE(output->Close().ok());
        const std::vector<std::string> columns{"v"};
        TRowSet rows{};
        const auto read = NQdb::TParquetFile(path).MakeLookupSource()->CompileReader(columns)->ReadRows(
            std::vector<TPhysicalRowId>{MakeParquetRowId(0, 0), MakeParquetRowId(0, 1), MakeParquetRowId(1, 0)}, rows);
        if (!read) {
            return std::unexpected(read.error());
        }
        const auto* data = reinterpret_cast<const int8_t*>(rows.Columns[0].Data);
        std::vector<int> result(data, data + rows.RowCount);
        Release(&rows);
        return result;
    };
    const std::vector<int> expected{300 - 256, 301 - 256, 302 - 256};
    for (const int32_t pageRows : {1, 2}) {
        const auto read = lookup({300, 301}, pageRows);
        ASSERT_TRUE(read) << read.error().what();
        EXPECT_EQ(*read, expected);
    }
    for (const auto& values : {std::vector<int32_t>{300}, std::vector<int32_t>{300, 300, 301}}) {
        const auto read = lookup(values, 1);
        ASSERT_FALSE(read) << values.size() << " values: read " << testing::PrintToString(*read);
        const std::string message = read.error().what();
        EXPECT_NE(message.find(path + ": "), std::string::npos) << message;
        EXPECT_NE(message.find("row group 0, column 'v'"), std::string::npos) << message;
    }
}

TEST(IOTest, EstimateLookupChargesPagesNotWholeChunks) {
    const TTempDir dir;
    const std::string path = (dir.Path() / "test_io_qdb_estimate.parquet").string();
    constexpr int64_t rowCount = 30000;

    arrow::Int64Builder ids;
    arrow::StringBuilder payload;
    for (int64_t row = 0; row < rowCount; ++row) {
        (void)ids.Append(row);
        // Unique so the writer cannot shrink the chunk with a dictionary, but
        // compressible, so the fixture stays small on disk.
        (void)payload.Append(std::string(110, 'z') + std::to_string(row));
    }
    auto batch = arrow::RecordBatch::Make(
        arrow::schema({
            arrow::field("id", arrow::int64(), false),
            arrow::field("payload", arrow::utf8(), false),
        }),
        rowCount,
        {ids.Finish().ValueOrDie(), payload.Finish().ValueOrDie()});

    const std::vector<std::string> early{"id"};
    const std::vector<std::string> fetch{"payload"};

    // One row group whose fetch chunk spans several pages.
    WriteParquet(path, batch, rowCount);
    NQdb::TParquetFile file(path);

    auto few = file.MakeLookupSource()->EstimateLookup(early, fetch, 2);
    auto many = file.MakeLookupSource()->EstimateLookup(early, fetch, 1000);
    ASSERT_TRUE(few);
    ASSERT_TRUE(many);
    EXPECT_GT(few->LookupBytes, 0u);
    // The whole-chunk bound cannot tell these apart -- one row group is touched
    // either way. Charging pages can.
    EXPECT_LT(few->LookupBytes, many->LookupBytes);

    // Past the page count the estimate saturates at the whole chunk, and then
    // the eager cost is exactly the narrow scan plus the fetched columns.
    auto saturated = file.MakeLookupSource()->EstimateLookup(early, fetch, 1000000);
    ASSERT_TRUE(saturated);
    EXPECT_EQ(saturated->LookupBytes, many->LookupBytes);
    EXPECT_EQ(saturated->EagerBytes,
        saturated->NarrowBytes + saturated->LookupBytes);
    EXPECT_GT(saturated->EagerBytes, saturated->NarrowBytes);

    // The synthetic locator is not a file column and costs nothing.
    const std::vector<std::string> earlyWithLocator{
        "id", InternalRowIdColumnName};
    auto withLocator = file.MakeLookupSource()->EstimateLookup(earlyWithLocator, fetch, 2);
    ASSERT_TRUE(withLocator);
    EXPECT_EQ(withLocator->NarrowBytes, few->NarrowBytes);
    EXPECT_EQ(withLocator->LookupBytes, few->LookupBytes);

    // A nested field with several leaves does not shift the chunks of the columns after it, and a
    // leaf with the name of a column leaves the statistics of that column alone.
    const std::string nestedPath = (dir.Path() / "test_io_qdb_estimate_nested.parquet").string();
    const auto zeros = arrow::MakeArrayFromScalar(arrow::Int64Scalar(0), rowCount).ValueOrDie();
    const auto leaves = arrow::StructArray::Make(
        {zeros, zeros}, std::vector<std::string>{"id", "other"}).ValueOrDie();
    WriteParquet(nestedPath, batch->AddColumn(0, "nested", leaves).ValueOrDie(), rowCount);
    NQdb::TParquetFile nestedFile(nestedPath);
    auto nested = nestedFile.MakeLookupSource()->EstimateLookup(early, fetch, 2);
    ASSERT_TRUE(nested);
    EXPECT_EQ(nested->NarrowBytes, few->NarrowBytes);
    EXPECT_EQ(nested->LookupBytes, few->LookupBytes);
    EXPECT_EQ(nestedFile.ScanRowGroups(TColumnNames{"id"})[0].ByteSize,
        file.ScanRowGroups(TColumnNames{"id"})[0].ByteSize);
    EXPECT_EQ(nestedFile.Stats()->ColumnStats.size(), 2u);
    EXPECT_FALSE(nestedFile.MakeLookupSource()->EstimateLookup(
        early, std::vector<std::string>{"nested"}, 2));

    EXPECT_FALSE(file.MakeLookupSource()->EstimateLookup(early, fetch, 0));
    EXPECT_FALSE(file.MakeLookupSource()->EstimateLookup(early, std::vector<std::string>{}, 2));
    EXPECT_FALSE(file.MakeLookupSource()->EstimateLookup(
        early, std::vector<std::string>{"nosuch"}, 2));

    // Small row groups hold a single page each, so the page estimate falls back
    // to the whole-chunk bound.
    const std::string smallPath = (dir.Path() / "test_io_qdb_estimate_small.parquet").string();
    WriteParquet(smallPath, batch, 500);
    NQdb::TParquetFile smallFile(smallPath);
    auto everyGroup = smallFile.MakeLookupSource()->EstimateLookup(early, fetch, rowCount);
    ASSERT_TRUE(everyGroup);
    EXPECT_EQ(everyGroup->EagerBytes,
        everyGroup->NarrowBytes + everyGroup->LookupBytes);
}

namespace {

// Collects one f32 column as raw bits, so NaN payloads and -0 are compared exactly;
// NULL cells come back as std::nullopt.
std::vector<std::optional<uint32_t>> FloatCells(const TColumn& column, int64_t rowCount) {
    std::vector<std::optional<uint32_t>> cells;
    const auto* values = reinterpret_cast<const uint32_t*>(column.Data);
    for (int64_t row = 0; row < rowCount; ++row) {
        const auto bit = column.MaskBitOffset + row;
        const bool valid = !column.Mask || ((column.Mask[bit / 8] >> (bit % 8)) & 1);
        cells.push_back(valid ? std::optional<uint32_t>(values[row]) : std::nullopt);
    }
    return cells;
}

} // namespace

// A Parquet FLOAT column is a 4-byte f32 column in a scan and in a late lookup:
// NaN, -0, infinities and denormals keep their bits, in required and optional
// columns, in dictionary and PLAIN pages, across row groups. The 40K-row case
// reads past the first batch and would show a read beyond the decoded buffer as
// values that change from run to run.
TEST(IOTest, FloatColumnIsReadAsFloat) {
    const std::vector<float> specials{
        0.1f, -0.0f, std::numeric_limits<float>::infinity(),
        -std::numeric_limits<float>::infinity(), std::numeric_limits<float>::quiet_NaN(),
        std::numeric_limits<float>::denorm_min(), std::numeric_limits<float>::max(), 16777216.0f};
    for (const bool nullable : {false, true}) {
        for (const bool dictionary : {false, true}) {
            for (const int64_t size : {int64_t{9}, int64_t{40000}}) {
                SCOPED_TRACE("nullable=" + std::to_string(nullable) + " dictionary=" +
                    std::to_string(dictionary) + " rows=" + std::to_string(size));
                std::vector<std::optional<float>> values;
                for (int64_t row = 0; row < size; ++row) {
                    if (nullable && row % 5 == 4) {
                        values.push_back(std::nullopt);
                    } else if (row < static_cast<int64_t>(specials.size())) {
                        values.push_back(specials[row]);
                    } else {
                        values.push_back(static_cast<float>(row % 1000) * 0.37f - 100.0f);
                    }
                }
                arrow::FloatBuilder builder;
                for (const auto& value : values) {
                    ASSERT_TRUE((value ? builder.Append(*value) : builder.AppendNull()).ok());
                }
                auto batch = arrow::RecordBatch::Make(
                    arrow::schema({arrow::field("f", arrow::float32(), nullable)}),
                    size, {builder.Finish().ValueOrDie()});
                const TTempDir dir;
                const std::string path = (dir.Path() / "test_io_qdb_float.parquet").string();
                {
                    parquet::WriterProperties::Builder properties;
                    if (!dictionary) {
                        properties.disable_dictionary();
                    }
                    auto outfile = arrow::io::FileOutputStream::Open(path).ValueOrDie();
                    auto table = arrow::Table::FromRecordBatches({batch}).ValueOrDie();
                    ASSERT_TRUE(parquet::arrow::WriteTable(
                        *table, arrow::default_memory_pool(), outfile, 4, properties.build()).ok());
                }

                auto expectRead = [&](const std::vector<std::optional<uint32_t>>& cells) {
                    ASSERT_EQ(cells.size(), values.size());
                    for (size_t row = 0; row < values.size(); ++row) {
                        ASSERT_EQ(cells[row].has_value(), values[row].has_value()) << "row " << row;
                        if (values[row]) {
                            EXPECT_EQ(*cells[row], std::bit_cast<uint32_t>(*values[row])) << "row " << row;
                        }
                    }
                };

                NQdb::TParquetFile file(path);
                auto source = file.MakeSource(
                    std::nullopt, TColumnNames{"f", InternalRowIdColumnName});
                auto type = NQumir::NAst::TMaybeType<NQumir::NAst::TFloatType>(
                    UnwrapNullableType(source->Schema(TestTypes()).Columns[0].Type));
                ASSERT_TRUE(type);
                EXPECT_EQ(type.Cast()->Width, NQumir::NAst::TFloatType::F32);

                std::vector<std::optional<uint32_t>> scanned;
                std::vector<TPhysicalRowId> rowIds;
                TRowSet rowSet = {};
                while (source->Next(rowSet)) {
                    auto cells = FloatCells(rowSet.Columns[0], rowSet.RowCount);
                    scanned.insert(scanned.end(), cells.begin(), cells.end());
                    const auto* ids = reinterpret_cast<const TPhysicalRowId*>(rowSet.Columns[1].Data);
                    rowIds.insert(rowIds.end(), ids, ids + rowSet.RowCount);
                    Release(&rowSet);
                }
                expectRead(scanned);

                const std::vector<std::string> columns{"f"};
                TRowSet lookup = {};
                const auto read = file.MakeLookupSource()->CompileReader(columns)->ReadRows(rowIds, lookup);
                ASSERT_TRUE(read) << read.error().what();
                expectRead(FloatCells(lookup.Columns[0], lookup.RowCount));
                Release(&lookup);
            }
        }
    }
}

// A decimal array of any Arrow width comes out at the width of the qdb storage of its
// precision, sign-extended or truncated, and a slice keeps its offset.
TEST(IOTest, DecimalStorageValuesTakeTheStorageWidth) {
    auto check = [](const std::shared_ptr<arrow::DataType>& type, const std::vector<__int128>& values) {
        std::shared_ptr<arrow::Array> array;
        const auto& decimal = static_cast<const arrow::DecimalType&>(*type);
        auto builder = arrow::MakeBuilder(type).ValueOrDie();
        for (const auto value : values) {
            arrow::Status status;
            switch (type->id()) {
                case arrow::Type::DECIMAL32:
                    status = static_cast<arrow::Decimal32Builder&>(*builder).Append(
                        arrow::Decimal32(static_cast<int32_t>(value)));
                    break;
                case arrow::Type::DECIMAL64:
                    status = static_cast<arrow::Decimal64Builder&>(*builder).Append(
                        arrow::Decimal64(static_cast<int64_t>(value)));
                    break;
                default:
                    status = static_cast<arrow::Decimal128Builder&>(*builder).Append(
                        arrow::Decimal128(static_cast<int64_t>(value >> 64), static_cast<uint64_t>(value)));
                    break;
            }
            ASSERT_TRUE(status.ok()) << status.ToString();
        }
        array = builder->Finish().ValueOrDie()->Slice(1);
        const int32_t width = NQdb::DecimalStorageBytes({
            .Precision = decimal.precision(),
            .Scale = decimal.scale(),
        });
        auto storage = NQdb::DecimalStorageValues(*array, arrow::default_memory_pool());
        ASSERT_EQ(storage->size(), array->length() * width) << type->ToString();
        for (int64_t i = 0; i < array->length(); ++i) {
            __int128 actual = 0;
            if (width == 8) {
                int64_t narrow;
                std::memcpy(&narrow, storage->data() + i * width, sizeof(narrow));
                actual = narrow;
            } else {
                std::memcpy(&actual, storage->data() + i * width, sizeof(actual));
            }
            EXPECT_TRUE(actual == values[static_cast<size_t>(i) + 1]) << type->ToString() << " row " << i;
        }
    };
    const __int128 big = static_cast<__int128>(std::numeric_limits<int64_t>::max()) * 1000;
    check(arrow::decimal32(9, 2), {7, 999999999, -999999999, 0, -1});
    check(arrow::decimal64(15, 2), {7, 999999999999999, -999999999999999, 0, -1});
    check(arrow::decimal64(18, 0), {7, 999999999999999999, -999999999999999999, -1});
    check(arrow::decimal128(15, 2), {7, 999999999999999, -999999999999999, -1});
    check(arrow::decimal128(38, 2), {7, big, -big, -1});
}

TEST(IOTest, ValueTypeOfDescribesHowTasksReadAColumn) {
    using namespace NQumir::NAst;
    auto check = [](const TTypePtr& type, EValueKind kind, int32_t width, int32_t scale = 0) {
        const auto value = ValueTypeOf(type);
        ASSERT_TRUE(value) << type->ToString();
        EXPECT_EQ(value->Kind, kind) << type->ToString();
        EXPECT_EQ(value->Width, width) << type->ToString();
        EXPECT_EQ(value->Scale, scale) << type->ToString();
        EXPECT_EQ(value->Nullable, IsNullableType(type)) << type->ToString();
    };
    check(MakeNullableType(TestTypes(), MakeDecimalType(TestTypes(), {.Precision = 38, .Scale = 2})), EValueKind::Decimal, 16, 2);
    check(MakeDecimalType(TestTypes(), {.Precision = 15, .Scale = 4}), EValueKind::Decimal, 8, 4);
    check(MakeNullableType(TestTypes(), MakeDateType(TestTypes())), EValueKind::Date, 4);
    check(TestTypes().MakeInteger(TIntegerType::I128), EValueKind::Signed, 16);
    check(BinIntStorageType(TestTypes()), EValueKind::Signed, 16);
    check(TestTypes().MakeInteger(TIntegerType::U16), EValueKind::Unsigned, 2);
    check(TestTypes().MakeFloat(TFloatType::F32), EValueKind::Float, 4);
    check(MakeNullableType(TestTypes(), TestTypes().Make<TBoolType>()), EValueKind::Bool, 0);
    check(TestTypes().Make<TStringType>(), EValueKind::String, 0);
    check(MakeNullableType(TestTypes(), NQumir::NRegistry::QumirDbNamedType(TestTypes(), "DictString")), EValueKind::DictString, 4);
    EXPECT_FALSE(ValueTypeOf(TestTypes().MakeStruct(
        std::vector<std::pair<std::string, TTypePtr>>{{"x", TestTypes().MakeInteger()}})));
    // Codes are four-byte values that only stay in their process.
    const auto layouts = RowLayouts(TestTypes().MakeStruct(std::vector<std::pair<std::string, TTypePtr>>{
        {"s", NQumir::NRegistry::QumirDbNamedType(TestTypes(), "DictString")}, {"t", TestTypes().Make<TStringType>()}}));
    ASSERT_EQ(layouts.size(), 2u);
    EXPECT_EQ(layouts[0].Width, 4);
    EXPECT_TRUE(layouts[0].Dictionary);
    EXPECT_FALSE(layouts[1].Dictionary);
    EXPECT_TRUE(layouts[1].IsString());
}

// An f32 column holds 4-byte values and prints as the shortest text that reads back as
// the same float; the same bits read as f64 would print differently.
TEST(IOTest, SinkPrintsF32AtFloatPrecision) {
    const std::vector<float> values{
        0.1f, 16777216.0f, -0.0f,
        std::numeric_limits<float>::infinity(), std::numeric_limits<float>::quiet_NaN(),
    };
    TColumn column{.Data = reinterpret_cast<char*>(const_cast<float*>(values.data()))};
    TRowSet rowSet{
        .ColumnCount = 1,
        .RowCount = static_cast<int64_t>(values.size()),
        .Columns = &column,
        .RefCount = 1,
    };
    const std::vector<TColumnSchema> columns{
        {"f", TestTypes().MakeFloat(NQumir::NAst::TFloatType::F32)},
    };
    const TSchema schema{columns};

    std::ostringstream csv;
    TCsvSink csvSink(schema, csv);
    csvSink.Write(rowSet);
    EXPECT_EQ(csv.str(), "f\n0.1\n16777216\n-0\ninf\nnan\n");

    std::ostringstream console;
    TConsoleSink consoleSink(schema, console);
    consoleSink.Write(rowSet);
    consoleSink.Flush();
    EXPECT_NE(console.str().find("0.1"), std::string::npos);
    EXPECT_EQ(console.str().find("0.10000000149"), std::string::npos);
}

// Each Flush prints the rows written since the last one; the header goes before them the first
// time and again only when a column has widened, as an endless answer prints.
TEST(IOTest, ConsoleSinkPrintsTheHeaderAgainWhenAColumnWidens) {
    using NQumir::NAst::TIntegerType;
    const std::vector<TColumnSchema> columns{{"v", TestTypes().MakeInteger(TIntegerType::I64)}};
    const TSchema schema{columns};
    std::ostringstream console;
    TConsoleSink sink(schema, console);
    for (int64_t value : {1, 2, 33, 4}) {
        TColumn column{.Data = reinterpret_cast<char*>(&value)};
        const TRowSet rowSet{.ColumnCount = 1, .RowCount = 1, .Columns = &column, .RefCount = 1};
        sink.Write(rowSet);
        sink.Flush();
    }
    sink.Flush();
    EXPECT_EQ(console.str(), "v\n-\n1\n2\nv \n--\n33\n 4\n");
}

// A string whose text is NULL is quoted, so a bare NULL stays SQL NULL (#1382).
// A NULL string is a bare NULL (#711).
TEST(IOTest, CsvSinkQuotesStringNull) {
    using namespace NQumir::NAst;
    std::vector<int32_t> offsets{0, 4, 4, 8};
    char text[] = "NULLNULL";
    const uint8_t valid = 0b101;
    std::vector<TColumn> columns{{.Data = text, .Mask = &valid, .Offsets = offsets.data(), .OffsetWidth = 4}};
    TRowSet rowSet{.ColumnCount = 1, .RowCount = 3, .Columns = columns.data(), .RefCount = 1};
    const std::vector<TColumnSchema> schemaColumns{
        {"s", MakeNullableType(TestTypes(), TestTypes().Make<TStringType>())},
    };
    const TSchema schema{schemaColumns};
    std::ostringstream csv;
    TCsvSink sink(schema, csv);
    sink.Write(rowSet);
    EXPECT_EQ(csv.str(), "s\n\"NULL\"\nNULL\n\"NULL\"\n");
}

// One column per value kind and width, then a column without a descriptor. The last
// row is NULL; a NULL string is a bare NULL (#711).
TEST(IOTest, SinksPrintEveryValueKind) {
    using namespace NQumir::NAst;
    const __int128 big = static_cast<__int128>(1) << 100;
    std::vector<int8_t> i8{127, -128, 0};
    std::vector<uint64_t> u64{std::numeric_limits<uint64_t>::max(), 0, 0};
    std::vector<__int128> i128{big, -1, 0};
    std::vector<double> f64{0.1, -1e300, 0};
    std::vector<int32_t> date32{0, 19000, 0};
    std::vector<int64_t> date64{-1, 2932896, 0};
    std::vector<int64_t> dec15{12345, -5, 0};
    std::vector<__int128> dec38{big, -1, 0};
    uint8_t bools = 0b001;
    std::vector<int32_t> offsets{0, 5, 6, 6};
    char text[] = "a,\"b\"x";
    const uint8_t valid = 0b011;
    auto fixed = [&](auto& values) {
        return TColumn{.Data = reinterpret_cast<char*>(values.data()), .Mask = &valid};
    };
    std::vector<TColumn> columns{
        fixed(i8), fixed(u64), fixed(i128), fixed(f64), fixed(date32), fixed(date64), fixed(dec15), fixed(dec38),
        {.Data = reinterpret_cast<char*>(&bools), .Mask = &valid},
        {.Data = text, .Mask = &valid, .Offsets = offsets.data(), .OffsetWidth = 4},
        {},
    };
    TRowSet rowSet{
        .ColumnCount = static_cast<int64_t>(columns.size()),
        .RowCount = 3,
        .Columns = columns.data(),
        .RefCount = 1,
    };
    const std::vector<TColumnSchema> schemaColumns{
        {"i8", MakeNullableType(TestTypes(), TestTypes().MakeInteger(TIntegerType::I8))},
        {"u64", MakeNullableType(TestTypes(), TestTypes().MakeInteger(TIntegerType::U64))},
        {"i128", MakeNullableType(TestTypes(), TestTypes().MakeInteger(TIntegerType::I128))},
        {"f64", MakeNullableType(TestTypes(), TestTypes().MakeFloat(TFloatType::F64))},
        {"d32", MakeNullableType(TestTypes(), MakeDateType(TestTypes()))},
        {"d64", MakeNullableType(TestTypes(), MakeDateType(TestTypes(), TIntegerType::I64))},
        {"dec15", MakeNullableType(TestTypes(), MakeDecimalType(TestTypes(), {.Precision = 15, .Scale = 2}))},
        {"dec38", MakeNullableType(TestTypes(), MakeDecimalType(TestTypes(), {.Precision = 38, .Scale = 4}))},
        {"b", MakeNullableType(TestTypes(), TestTypes().Make<TBoolType>())},
        {"s", MakeNullableType(TestTypes(), TestTypes().Make<TStringType>())},
        {"q", nullptr},
    };
    const TSchema schema{schemaColumns};

    std::ostringstream csv;
    TCsvSink csvSink(schema, csv);
    csvSink.Write(rowSet);
    EXPECT_EQ(csv.str(),
        "i8,u64,i128,f64,d32,d64,dec15,dec38,b,s,q\n"
        "127,18446744073709551615,1267650600228229401496703205376,0.1,1970-01-01,1969-12-31,123.45,126765060022822940149670320.5376,true,\"a,\"\"b\"\"\",?\n"
        "-128,0,-1,-1e+300,2022-01-08,9999-12-31,-0.05,-0.0001,false,x,?\n"
        "NULL,NULL,NULL,NULL,NULL,NULL,NULL,NULL,NULL,NULL,?\n");

    std::ostringstream raw;
    TCsvSink rawSink(schema, raw, '|', true);
    rawSink.Write(rowSet);
    EXPECT_EQ(raw.str(),
        "i8|u64|i128|f64|d32|d64|dec15|dec38|b|s|q\n"
        "127|18446744073709551615|1267650600228229401496703205376|0.1|1970-01-01|1969-12-31|123.45|126765060022822940149670320.5376|true|a,\"b\"|?\n"
        "-128|0|-1|-1e+300|2022-01-08|9999-12-31|-0.05|-0.0001|false|x|?\n"
        "NULL|NULL|NULL|NULL|NULL|NULL|NULL|NULL|NULL|NULL|?\n");

    std::ostringstream console;
    TConsoleSink consoleSink(schema, console);
    consoleSink.Write(rowSet);
    consoleSink.Flush();
    EXPECT_EQ(console.str(),
        "i8   | u64                  | i128                            | f64     | d32        | d64        | dec15  | dec38                            | b     | s     | q\n"
        "-----+----------------------+---------------------------------+---------+------------+------------+--------+----------------------------------+-------+-------+--\n"
        " 127 | 18446744073709551615 | 1267650600228229401496703205376 |     0.1 | 1970-01-01 | 1969-12-31 | 123.45 | 126765060022822940149670320.5376 | true  | a,\"b\" | ?\n"
        "-128 |                    0 |                              -1 | -1e+300 | 2022-01-08 | 9999-12-31 |  -0.05 |                          -0.0001 | false | x     | ?\n"
        "NULL |                 NULL |                            NULL |    NULL | NULL       | NULL       |   NULL |                             NULL | NULL  | NULL  | ?\n");
}

// A scan reads decimal columns itself (TParquetColumnScan): INT32, INT64 and
// FIXED_LEN_BYTE_ARRAY decimals with NULLs come out at their storage width, also
// when a batch spans several row groups.
TEST(IOTest, ScanDecimalColumnsInTheirStorage) {
    struct TCase {
        std::shared_ptr<arrow::DataType> Type;
        bool AsInteger;
    };
    const __int128 big = static_cast<__int128>(std::numeric_limits<int64_t>::max()) * 1000;
    const std::vector<std::optional<__int128>> base = {
        7, -1, std::nullopt, 999999999, -999999999, 0, 12345, std::nullopt, -42, 1, 2,
    };
    for (const auto& testCase : std::vector<TCase>{
        {arrow::decimal128(9, 2), true},
        {arrow::decimal128(18, 0), true},
        {arrow::decimal128(15, 2), false},
        {arrow::decimal128(30, 4), false},
    }) {
        const auto& decimal = static_cast<const arrow::DecimalType&>(*testCase.Type);
        auto values = base;
        if (decimal.precision() >= 18) {
            values.push_back(decimal.precision() > 18 ? big : std::numeric_limits<int64_t>::max() / 10);
            values.push_back(decimal.precision() > 18 ? -big : -(std::numeric_limits<int64_t>::max() / 10));
        }
        arrow::Decimal128Builder builder(testCase.Type);
        for (const auto& value : values) {
            ASSERT_TRUE((value
                ? builder.Append(arrow::Decimal128(static_cast<int64_t>(*value >> 64), static_cast<uint64_t>(*value)))
                : builder.AppendNull()).ok());
        }
        auto batch = arrow::RecordBatch::Make(
            arrow::schema({arrow::field("d", testCase.Type)}),
            static_cast<int64_t>(values.size()), {builder.Finish().ValueOrDie()});
        const TTempDir dir;
        const std::string path = (dir.Path() / "test_io_qdb_decimal_scan.parquet").string();
        {
            auto output = arrow::io::FileOutputStream::Open(path).ValueOrDie();
            parquet::WriterProperties::Builder properties;
            if (testCase.AsInteger) {
                properties.enable_store_decimal_as_integer();
            }
            auto table = arrow::Table::FromRecordBatches({batch}).ValueOrDie();
            ASSERT_TRUE(parquet::arrow::WriteTable(
                *table, arrow::default_memory_pool(), output, 3, properties.build()).ok());
        }

        const auto scanned = ScanDecimalStorage(path, {.Precision = decimal.precision(), .Scale = decimal.scale()});
        ASSERT_EQ(scanned.size(), values.size()) << testCase.Type->ToString();
        for (size_t row = 0; row < values.size(); ++row) {
            EXPECT_TRUE(scanned[row] == values[row]) << testCase.Type->ToString() << " row " << row;
        }
    }
}

// A DECIMAL in a FIXED_LEN_BYTE_ARRAY wider than the 16 bytes of its storage is refused by
// name, required or nullable, not read as zero rows.
TEST(IOTest, ScanRefusesADecimalWiderThanItsStorage) {
    const TTempDir dir;
    const std::string path = (dir.Path() / "test_io_qdb_wide_decimal.parquet").string();
    {
        using parquet::schema::GroupNode;
        using parquet::schema::PrimitiveNode;
        auto decimal = [](const char* name, parquet::Repetition::type repetition) {
            return PrimitiveNode::Make(name, repetition, parquet::LogicalType::Decimal(38, 0),
                parquet::Type::FIXED_LEN_BYTE_ARRAY, 17);
        };
        auto schema = std::static_pointer_cast<GroupNode>(GroupNode::Make("schema", parquet::Repetition::REQUIRED,
            {decimal("required_wide", parquet::Repetition::REQUIRED),
             decimal("nullable_wide", parquet::Repetition::OPTIONAL)}));
        auto output = arrow::io::FileOutputStream::Open(path).ValueOrDie();
        auto writer = parquet::ParquetFileWriter::Open(output, schema);
        auto* rowGroup = writer->AppendRowGroup();
        uint8_t bytes[17] = {};
        bytes[16] = 42;
        const parquet::FixedLenByteArray value(bytes);
        const int16_t defined = 1;
        static_cast<parquet::FixedLenByteArrayWriter*>(rowGroup->NextColumn())
            ->WriteBatch(1, nullptr, nullptr, &value);
        static_cast<parquet::FixedLenByteArrayWriter*>(rowGroup->NextColumn())
            ->WriteBatch(1, &defined, nullptr, &value);
        writer->Close();
        ASSERT_TRUE(output->Close().ok());
    }
    NQdb::TParquetFile file(path);
    for (const char* column : {"required_wide", "nullable_wide"}) {
        try {
            file.MakeSource(std::nullopt, TColumnNames{column});
            ADD_FAILURE() << column << " was not refused";
        } catch (const NQumir::TError& error) {
            EXPECT_NE(std::string(error.what()).find(column), std::string::npos) << error.what();
        }
    }
}

// Every physical type of a decimal, PLAIN and dictionary encoded, REQUIRED and with NULLs,
// read through many pages, page-sized and chunk-sized reads, and row groups in one batch.
// Fixed-length values are sign-extended to their length, BYTE_ARRAY values come in minimal,
// sign-padded and empty (zero) forms. A dictionary chunk has several pages and falls back to PLAIN.
TEST(IOTest, ScanDecimalPagesOfEveryPhysicalType) {
    struct TCase {
        parquet::Type::type Physical;
        int Length;
        int Precision;
        bool Nullable;
    };
    constexpr int64_t rows = 20011;
    constexpr int64_t rowGroupRows = 9001;
    auto bigEndian = [](__int128 value, int length) {
        std::string bytes(static_cast<size_t>(length), '\0');
        for (int i = 0; i < length; ++i) {
            bytes[static_cast<size_t>(length - 1 - i)] = static_cast<char>(value >> (8 * i));
        }
        return bytes;
    };
    // A BYTE_ARRAY decimal may carry any number of redundant sign bytes, and zero may be empty.
    auto byteArrayLength = [&](__int128 value, int64_t row) {
        int length = 1;
        while (length < 16 && (value >= (static_cast<__int128>(1) << (8 * length - 1)) ||
            value < -(static_cast<__int128>(1) << (8 * length - 1))))
        {
            ++length;
        }
        if (value == 0 && row % 3 == 0) {
            return 0;
        }
        return std::min(16, length + static_cast<int>(row % 4));
    };
    for (const bool dictionary : {true, false}) {
        for (const auto& testCase : std::vector<TCase>{
            {parquet::Type::INT32, 0, 9, true},
            {parquet::Type::INT64, 0, 18, true},
            {parquet::Type::INT64, 0, 15, false},
            {parquet::Type::FIXED_LEN_BYTE_ARRAY, 1, 2, true},
            {parquet::Type::FIXED_LEN_BYTE_ARRAY, 7, 15, false},
            {parquet::Type::FIXED_LEN_BYTE_ARRAY, 8, 18, true},
            {parquet::Type::FIXED_LEN_BYTE_ARRAY, 9, 18, true},
            {parquet::Type::FIXED_LEN_BYTE_ARRAY, 16, 15, true},
            {parquet::Type::FIXED_LEN_BYTE_ARRAY, 13, 30, true},
            {parquet::Type::FIXED_LEN_BYTE_ARRAY, 16, 38, false},
            {parquet::Type::BYTE_ARRAY, 0, 15, true},
            {parquet::Type::BYTE_ARRAY, 0, 38, true},
        }) {
            const std::string label = std::string(parquet::TypeToString(testCase.Physical)) + "(" +
                std::to_string(testCase.Length) + ") p=" + std::to_string(testCase.Precision) +
                (dictionary ? " dictionary" : " plain");
            __int128 limit = 1;
            for (int digit = 0; digit < testCase.Precision; ++digit) {
                limit *= 10;
            }
            limit -= 1;
            std::vector<std::optional<__int128>> values;
            for (int64_t row = 0; row < rows; ++row) {
                if (testCase.Nullable && row % 13 == 5) {
                    values.push_back(std::nullopt);
                    continue;
                }
                const __int128 edges[] = {limit, -limit, 0, -1, 1};
                values.push_back(row % 11 < 5
                    ? edges[row % 11]
                    : (limit / (row % 997 + 2) + row % 7) * (row % 2 ? -1 : 1));
            }

            const TTempDir dir;
            const std::string path = (dir.Path() / "test_io_qdb_decimal_pages.parquet").string();
            {
                using parquet::schema::GroupNode;
                using parquet::schema::PrimitiveNode;
                auto node = PrimitiveNode::Make(
                    "d",
                    testCase.Nullable ? parquet::Repetition::OPTIONAL : parquet::Repetition::REQUIRED,
                    parquet::LogicalType::Decimal(testCase.Precision, 2),
                    testCase.Physical,
                    testCase.Physical == parquet::Type::FIXED_LEN_BYTE_ARRAY ? testCase.Length : -1);
                auto schema = std::static_pointer_cast<GroupNode>(
                    GroupNode::Make("schema", parquet::Repetition::REQUIRED, {node}));
                parquet::WriterProperties::Builder properties;
                if (dictionary) {
                    properties.enable_dictionary();
                    properties.data_pagesize(1000);
                    properties.dictionary_pagesize_limit(2000);
                    properties.write_batch_size(128);
                } else {
                    properties.disable_dictionary();
                    properties.data_pagesize(1000);
                }
                auto output = arrow::io::FileOutputStream::Open(path).ValueOrDie();
                auto writer = parquet::ParquetFileWriter::Open(output, schema, properties.build());
                for (int64_t begin = 0; begin < rows; begin += rowGroupRows) {
                    const int64_t end = std::min(rows, begin + rowGroupRows);
                    std::vector<int16_t> defLevels;
                    std::vector<int32_t> ints;
                    std::vector<int64_t> longs;
                    std::vector<std::string> bytes;
                    for (int64_t row = begin; row < end; ++row) {
                        defLevels.push_back(values[row] ? 1 : 0);
                        if (!values[row]) {
                            continue;
                        }
                        ints.push_back(static_cast<int32_t>(*values[row]));
                        longs.push_back(static_cast<int64_t>(*values[row]));
                        bytes.push_back(bigEndian(*values[row],
                            testCase.Length ? testCase.Length : byteArrayLength(*values[row], row)));
                    }
                    auto* column = writer->AppendRowGroup()->NextColumn();
                    const auto count = static_cast<int64_t>(defLevels.size());
                    const int16_t* levels = testCase.Nullable ? defLevels.data() : nullptr;
                    switch (testCase.Physical) {
                        case parquet::Type::INT32:
                            static_cast<parquet::Int32Writer*>(column)->WriteBatch(count, levels, nullptr, ints.data());
                            break;
                        case parquet::Type::INT64:
                            static_cast<parquet::Int64Writer*>(column)->WriteBatch(count, levels, nullptr, longs.data());
                            break;
                        case parquet::Type::FIXED_LEN_BYTE_ARRAY: {
                            std::vector<parquet::FixedLenByteArray> flba;
                            for (const auto& value : bytes) {
                                flba.emplace_back(reinterpret_cast<const uint8_t*>(value.data()));
                            }
                            static_cast<parquet::FixedLenByteArrayWriter*>(column)->WriteBatch(count, levels, nullptr, flba.data());
                            break;
                        }
                        default: {
                            std::vector<parquet::ByteArray> binary(bytes.begin(), bytes.end());
                            static_cast<parquet::ByteArrayWriter*>(column)->WriteBatch(count, levels, nullptr, binary.data());
                            break;
                        }
                    }
                }
                writer->Close();
                ASSERT_TRUE(output->Close().ok());
            }

            if (dictionary && testCase.Precision >= 9) {
                // Thousands of distinct values overflow the dictionary page limit mid-chunk.
                auto metadata = parquet::ParquetFileReader::OpenFile(path)->metadata();
                for (int group = 0; group < metadata->num_row_groups(); ++group) {
                    int64_t dictionaryPages = 0;
                    int64_t plainPages = 0;
                    for (const auto& stats : metadata->RowGroup(group)->ColumnChunk(0)->encoding_stats()) {
                        if (stats.page_type == parquet::PageType::DATA_PAGE) {
                            (stats.encoding == parquet::Encoding::PLAIN ? plainPages : dictionaryPages) += stats.count;
                        }
                    }
                    EXPECT_GT(dictionaryPages, 0) << label << " group " << group;
                    EXPECT_GT(plainPages, 0) << label << " group " << group;
                }
            }

            const auto scanned = ScanDecimalStorage(path, {.Precision = testCase.Precision, .Scale = 2});
            ASSERT_EQ(scanned.size(), values.size()) << label;
            int64_t mismatches = 0;
            for (size_t row = 0; row < values.size(); ++row) {
                if (scanned[row] != values[row] && mismatches++ < 5) {
                    ADD_FAILURE() << label << " row " << row;
                }
            }
            EXPECT_EQ(mismatches, 0) << label;
        }
    }
}

// String columns are read by the column scan: STRING with 32-bit and LARGE_STRING with 64-bit
// offsets, REQUIRED and with NULLs, from dictionary pages that fall back to PLAIN, PLAIN v1 and v2
// pages, and DELTA_LENGTH_BYTE_ARRAY and DELTA_BYTE_ARRAY pages (whose decoder hands out pointers
// into its own buffer). Values are empty, 1 to 23 bytes long and longer than a page; a row group
// is all NULL (all empty when REQUIRED). The pages are compressed with SNAPPY. A batch of 2^18 rows
// crosses row groups and ends inside a page. Halfway through the second batch the strings get longer,
// so that its buffer has to grow. Read as dictionary codes, the chunks that are not all
// dictionary-encoded give batch dictionaries of their values.
TEST(IOTest, ScanStringPagesOfEveryLayout) {
    constexpr int64_t rows = 300007;
    const std::vector<int64_t> rowGroupEnds = {120000, 150000, rows};
    struct TEncoding {
        std::string Name;
        bool Dictionary;
        // The encoding of the data pages that are not dictionary-encoded.
        parquet::Encoding::type Values;
        parquet::ParquetDataPageVersion Version;
    };
    for (const auto& type : {arrow::utf8(), arrow::large_utf8()}) {
        for (const bool nullable : {true, false}) {
            auto expected = [&](int64_t row) -> std::optional<std::string> {
                const bool middleGroup = row >= rowGroupEnds[0] && row < rowGroupEnds[1];
                if (nullable && (middleGroup || row % 13 == 5)) {
                    return std::nullopt;
                }
                if (middleGroup || row % 17 == 3) {
                    return std::string();
                }
                if (row % 50021 == 7) {
                    return std::string(100000 + row % 100, static_cast<char>('a' + row % 26));
                }
                return row % 5 == 0
                    ? "row-" + std::to_string(row)
                    : std::string((row < 280000 ? 1 : 60) + row % 23, static_cast<char>('a' + row % 7));
            };
            for (const auto& encoding : std::vector<TEncoding>{
                {"dictionary", true, parquet::Encoding::PLAIN, parquet::ParquetDataPageVersion::V1},
                {"plain", false, parquet::Encoding::PLAIN, parquet::ParquetDataPageVersion::V1},
                {"plain v2", false, parquet::Encoding::PLAIN, parquet::ParquetDataPageVersion::V2},
                {"delta length", false, parquet::Encoding::DELTA_LENGTH_BYTE_ARRAY, parquet::ParquetDataPageVersion::V1},
                {"delta v2", false, parquet::Encoding::DELTA_BYTE_ARRAY, parquet::ParquetDataPageVersion::V2},
            }) {
                const std::string label = type->ToString() + (nullable ? " nullable " : " required ") + encoding.Name;
                const TTempDir dir;
                const std::string path = (dir.Path() / "test_io_qdb_string_pages.parquet").string();
                {
                    auto schema = arrow::schema({
                        arrow::field("s", type, nullable),
                        arrow::field("i", arrow::int64(), false),
                    });
                    parquet::WriterProperties::Builder properties;
                    properties.data_pagesize(1000)->write_batch_size(128)->data_page_version(encoding.Version);
                    properties.compression(parquet::Compression::SNAPPY);
                    if (encoding.Dictionary) {
                        properties.enable_dictionary()->dictionary_pagesize_limit(2000);
                    } else {
                        properties.disable_dictionary()->encoding("s", encoding.Values);
                    }
                    auto output = arrow::io::FileOutputStream::Open(path).ValueOrDie();
                    auto writer = parquet::arrow::FileWriter::Open(*schema, arrow::default_memory_pool(), output,
                        properties.build(), parquet::ArrowWriterProperties::Builder().store_schema()->build()).ValueOrDie();
                    int64_t begin = 0;
                    for (const int64_t end : rowGroupEnds) {
                        std::unique_ptr<arrow::ArrayBuilder> strings;
                        ASSERT_TRUE(arrow::MakeBuilder(arrow::default_memory_pool(), type, &strings).ok());
                        arrow::Int64Builder numbers;
                        for (int64_t row = begin; row < end; ++row) {
                            const auto value = expected(row);
                            if (!value) {
                                ASSERT_TRUE(strings->AppendNull().ok());
                            } else if (type->id() == arrow::Type::STRING) {
                                ASSERT_TRUE(static_cast<arrow::StringBuilder&>(*strings).Append(*value).ok());
                            } else {
                                ASSERT_TRUE(static_cast<arrow::LargeStringBuilder&>(*strings).Append(*value).ok());
                            }
                            ASSERT_TRUE(numbers.Append(row).ok());
                        }
                        auto table = arrow::Table::Make(schema,
                            {strings->Finish().ValueOrDie(), numbers.Finish().ValueOrDie()});
                        ASSERT_TRUE(writer->WriteTable(*table, end - begin).ok());
                        begin = end;
                    }
                    ASSERT_TRUE(writer->Close().ok());
                    ASSERT_TRUE(output->Close().ok());
                }

                {
                    // With a dictionary, the high-cardinality values overflow its page limit mid-chunk.
                    int64_t dictionaryPages = 0;
                    int64_t valuePages = 0;
                    auto metadata = parquet::ParquetFileReader::OpenFile(path)->metadata();
                    for (int group = 0; group < metadata->num_row_groups(); ++group) {
                        for (const auto& stats : metadata->RowGroup(group)->ColumnChunk(0)->encoding_stats()) {
                            if (stats.page_type == parquet::PageType::DATA_PAGE ||
                                stats.page_type == parquet::PageType::DATA_PAGE_V2)
                            {
                                (stats.encoding == encoding.Values ? valuePages : dictionaryPages) += stats.count;
                            }
                        }
                    }
                    EXPECT_EQ(dictionaryPages > 0, encoding.Dictionary) << label;
                    EXPECT_GT(valuePages, 0) << label;
                }

                for (const auto& [columns, codes] : std::vector<std::pair<TColumnNames, bool>>{
                    {{"s", "i"}, false}, {{"s"}, false}, {{"s", "i"}, true}, {{"s"}, true}})
                {
                    const std::string read = label + (columns.size() == 2 ? " with i" : " alone")
                        + (codes ? " as codes" : "");
                    NQdb::TParquetFile file(path);
                    std::vector<TDictionaryColumn> dictionaryColumns;
                    if (codes) {
                        dictionaryColumns.push_back({.Name = "s"});
                    }
                    auto source = file.MakeSource(std::nullopt, columns, dictionaryColumns);
                    int64_t row = 0;
                    int64_t mismatches = 0;
                    TRowSet rowSet{};
                    while (source->Next(rowSet)) {
                        EXPECT_EQ(rowSet.RowCount, std::min(rows - row, int64_t{1} << 18)) << read;
                        const auto& column = rowSet.Columns[0];
                        if (codes) {
                            ASSERT_TRUE(column.Dictionary) << read;
                            EXPECT_GE(column.Dictionary->Size, 1) << read;
                            EXPECT_FALSE(column.Offsets) << read;
                        } else {
                            EXPECT_EQ(column.OffsetWidth, type->id() == arrow::Type::STRING ? 4 : 8) << read;
                        }
                        for (int64_t i = 0; i < rowSet.RowCount; ++i, ++row) {
                            const int64_t bit = column.MaskBitOffset + i;
                            const bool valid = !column.Mask || (column.Mask[bit / 8] >> (bit % 8) & 1);
                            auto offset = [&](int64_t at) {
                                return column.OffsetWidth == 4
                                    ? int64_t{static_cast<const int32_t*>(column.Offsets)[at]}
                                    : static_cast<const int64_t*>(column.Offsets)[at];
                            };
                            std::optional<std::string> scanned;
                            if (valid && codes) {
                                scanned = DictionaryEntry(column, i);
                            } else if (valid) {
                                scanned.emplace(column.Data + offset(i) - offset(0), offset(i + 1) - offset(i));
                            } else if (codes) {
                                EXPECT_EQ(reinterpret_cast<const int32_t*>(column.Data)[i], 0) << read;
                            }
                            if (scanned != expected(row) && mismatches++ < 5) {
                                ADD_FAILURE() << read << " row " << row;
                            }
                            if (columns.size() == 2) {
                                EXPECT_EQ(reinterpret_cast<const int64_t*>(rowSet.Columns[1].Data)[i], row) << read;
                            }
                        }
                        NQdb::Release(&rowSet);
                    }
                    EXPECT_EQ(row, rows) << read;
                    EXPECT_EQ(mismatches, 0) << read;
                }
            }
        }
    }
}

// Numbers, dates and booleans are read by the column scan: every fixed-width type, REQUIRED and
// with NULLs, from PLAIN v1 and v2 pages and from dictionary pages, one chunk of which falls back
// to PLAIN. A batch crosses row groups, small ones and one above 2^18 rows, and ends inside a
// page and off a byte of booleans; so does a string read as dictionary codes beside them, whose
// batch dictionary joins those of its row groups.
TEST(IOTest, ScanFixedWidthPagesOfEveryLayout) {
    struct TLayout {
        std::string Name;
        int64_t Rows;
        int64_t RowGroupRows;
        bool Dictionary;
        // Values repeat after this many rows; past the dictionary page limit a chunk falls back to PLAIN.
        int64_t Distinct;
        parquet::ParquetDataPageVersion Version;
    };
    const std::vector<std::shared_ptr<arrow::DataType>> types = {
        arrow::int8(), arrow::int16(), arrow::int32(), arrow::int64(), arrow::uint8(), arrow::uint16(),
        arrow::uint32(), arrow::uint64(), arrow::float32(), arrow::float64(), arrow::boolean(), arrow::date32()};
    auto bitsOf = [](auto value) {
        uint64_t bits = 0;
        std::memcpy(&bits, &value, sizeof(value));
        return bits;
    };
    // The bits of a row's value in a column of type `id`.
    auto valueOf = [&](arrow::Type::type id, int64_t row, int64_t distinct) -> uint64_t {
        const int64_t base = row % distinct - distinct / 2;
        switch (id) {
            case arrow::Type::INT8: return bitsOf(static_cast<int8_t>(base));
            case arrow::Type::INT16: return bitsOf(static_cast<int16_t>(base * 3));
            case arrow::Type::INT32: return bitsOf(static_cast<int32_t>(base * 40503));
            case arrow::Type::INT64: return bitsOf(base * 1'000'000'007);
            case arrow::Type::UINT8: return bitsOf(static_cast<uint8_t>(base));
            case arrow::Type::UINT16: return bitsOf(static_cast<uint16_t>(base * 3));
            case arrow::Type::UINT32: return bitsOf(static_cast<uint32_t>(base * 40503));
            case arrow::Type::UINT64: return bitsOf(static_cast<uint64_t>(base) * 0x9E3779B97F4A7C15ULL);
            case arrow::Type::FLOAT: return bitsOf(static_cast<float>(base) * 0.25f);
            case arrow::Type::DOUBLE: return bitsOf(static_cast<double>(base) * 1e-3);
            case arrow::Type::BOOL: return static_cast<uint64_t>(base & 1);
            default: return bitsOf(static_cast<int32_t>(base));
        }
    };
    auto stringOf = [](int64_t row) {
        return "v" + std::to_string(row % 50);
    };
    for (const auto& layout : std::vector<TLayout>{
        {"dictionary v1", 300007, 270001, true, 100, parquet::ParquetDataPageVersion::V1},
        {"fallback v2", 300007, 270001, true, 100000, parquet::ParquetDataPageVersion::V2},
        {"plain v2", 300007, 270001, false, 100000, parquet::ParquetDataPageVersion::V2},
        {"small plain v1", 39880, 997, false, 100000, parquet::ParquetDataPageVersion::V1},
        {"small dictionary v2", 39880, 997, true, 100, parquet::ParquetDataPageVersion::V2},
    }) {
        for (const bool nullable : {true, false}) {
            const std::string label = layout.Name + (nullable ? " nullable" : " required");
            auto isNull = [&](size_t column, int64_t row) {
                return nullable && (row + static_cast<int64_t>(column)) % 11 == 3;
            };
            const TTempDir dir;
            const std::string path = (dir.Path() / "test_io_qdb_fixed_pages.parquet").string();
            {
                arrow::FieldVector fields;
                arrow::ArrayVector arrays;
                for (size_t column = 0; column < types.size(); ++column) {
                    const auto& type = types[column];
                    const bool boolean = type->id() == arrow::Type::BOOL;
                    const int width = boolean ? 0 : type->byte_width();
                    auto values = arrow::AllocateBuffer(boolean ? arrow::bit_util::BytesForBits(layout.Rows)
                        : layout.Rows * width).ValueOrDie();
                    auto validity = arrow::AllocateBuffer(arrow::bit_util::BytesForBits(layout.Rows)).ValueOrDie();
                    std::memset(values->mutable_data(), 0, static_cast<size_t>(values->size()));
                    int64_t nulls = 0;
                    for (int64_t row = 0; row < layout.Rows; ++row) {
                        const uint64_t bits = valueOf(type->id(), row, layout.Distinct);
                        if (boolean) {
                            arrow::bit_util::SetBitTo(values->mutable_data(), row, bits != 0);
                        } else {
                            std::memcpy(values->mutable_data() + row * width, &bits, static_cast<size_t>(width));
                        }
                        arrow::bit_util::SetBitTo(validity->mutable_data(), row, !isNull(column, row));
                        nulls += isNull(column, row);
                    }
                    fields.push_back(arrow::field("c" + std::to_string(column), type, nullable));
                    arrays.push_back(arrow::MakeArray(arrow::ArrayData::Make(type, layout.Rows,
                        {nullable ? std::shared_ptr<arrow::Buffer>(std::move(validity)) : nullptr,
                         std::shared_ptr<arrow::Buffer>(std::move(values))}, nulls)));
                }
                arrow::StringBuilder strings;
                for (int64_t row = 0; row < layout.Rows; ++row) {
                    ASSERT_TRUE((isNull(types.size(), row) ? strings.AppendNull() : strings.Append(stringOf(row))).ok());
                }
                fields.push_back(arrow::field("s", arrow::utf8(), nullable));
                arrays.push_back(strings.Finish().ValueOrDie());
                parquet::WriterProperties::Builder properties;
                properties.data_pagesize(1000)->write_batch_size(128)->data_page_version(layout.Version);
                if (layout.Dictionary) {
                    properties.enable_dictionary()->dictionary_pagesize_limit(2000);
                } else {
                    properties.disable_dictionary();
                }
                auto output = arrow::io::FileOutputStream::Open(path).ValueOrDie();
                ASSERT_TRUE(parquet::arrow::WriteTable(*arrow::Table::Make(arrow::schema(fields), arrays),
                    arrow::default_memory_pool(), output, layout.RowGroupRows, properties.build()).ok());
                ASSERT_TRUE(output->Close().ok());
            }
            if (layout.Dictionary && layout.Distinct > 1000) {
                // The INT64 chunk overflows its dictionary page limit mid-chunk.
                std::map<bool, int64_t> pages;
                auto metadata = parquet::ParquetFileReader::OpenFile(path)->metadata();
                for (const auto& stats : metadata->RowGroup(0)->ColumnChunk(3)->encoding_stats()) {
                    if (stats.page_type != parquet::PageType::DICTIONARY_PAGE) {
                        pages[stats.encoding == parquet::Encoding::PLAIN] += stats.count;
                    }
                }
                EXPECT_GT(pages[false], 0) << label;
                EXPECT_GT(pages[true], 0) << label;
            }

            for (const bool codes : {false, true}) {
                const std::string read = label + (codes ? " beside codes" : "");
                TColumnNames names;
                for (size_t column = 0; column < types.size(); ++column) {
                    names.insert("c" + std::to_string(column));
                }
                std::vector<TDictionaryColumn> dictionaryColumns;
                if (codes) {
                    names.insert("s");
                    dictionaryColumns.push_back({.Name = "s"});
                }
                // Batches of 2^18 rows across row groups, the last one shorter.
                std::vector<int64_t> expectedBatches;
                for (int64_t begin = 0; begin < layout.Rows; begin += int64_t{1} << 18) {
                    expectedBatches.push_back(std::min(layout.Rows - begin, int64_t{1} << 18));
                }
                NQdb::TParquetFile file(path);
                auto source = file.MakeSource(std::nullopt, names, dictionaryColumns);
                std::vector<int64_t> batches;
                int64_t row = 0;
                int64_t mismatches = 0;
                TRowSet rowSet{};
                while (source->Next(rowSet)) {
                    batches.push_back(rowSet.RowCount);
                    for (int64_t i = 0; i < rowSet.RowCount; ++i, ++row) {
                        for (size_t column = 0; column < names.size(); ++column) {
                            const auto& scanned = rowSet.Columns[column];
                            const int64_t bit = scanned.MaskBitOffset + i;
                            const bool valid = !scanned.Mask || (scanned.Mask[bit / 8] >> (bit % 8) & 1);
                            bool same = valid != isNull(column, row);
                            if (same && valid && column == types.size()) {
                                same = DictionaryEntry(scanned, i) == stringOf(row);
                            } else if (same && valid && types[column]->id() == arrow::Type::BOOL) {
                                const int64_t at = scanned.DataBitOffset + i;
                                const auto* data = reinterpret_cast<const uint8_t*>(scanned.Data);
                                same = static_cast<uint64_t>(data[at / 8] >> (at % 8) & 1) == valueOf(arrow::Type::BOOL, row, layout.Distinct);
                            } else if (same && valid) {
                                const int width = types[column]->byte_width();
                                uint64_t bits = 0;
                                std::memcpy(&bits, scanned.Data + i * width, static_cast<size_t>(width));
                                same = bits == valueOf(types[column]->id(), row, layout.Distinct);
                            }
                            if (!same && mismatches++ < 5) {
                                ADD_FAILURE() << read << " column " << column << " row " << row;
                            }
                        }
                    }
                    NQdb::Release(&rowSet);
                }
                EXPECT_EQ(row, layout.Rows) << read;
                EXPECT_EQ(mismatches, 0) << read;
                EXPECT_EQ(batches, expectedBatches) << read;
            }
        }
    }
}

// The scan takes the NULL rows of a page in blocks, checked here against the rows one by one: pages
// of 13 and 5003 rows and reads of odd sizes put a page at every bit of a validity byte, and runs of
// 97 rows have no NULL, only NULLs, NULLs at either end, or mix them. Values of every width, from
// dictionary and PLAIN pages, with and without a selection.
TEST(IOTest, ScanNullRowsAtEveryOffset) {
    constexpr int64_t rows = 20011;
    const std::vector<std::shared_ptr<arrow::DataType>> types = {
        arrow::int8(), arrow::int16(), arrow::int32(), arrow::int64(), arrow::decimal128(38, 0)};
    auto isNull = [](int64_t row) {
        const int64_t at = row % 97;
        switch (row / 97 % 7) {
            case 0: return false;
            case 1: return true;
            case 2: return at < 40;
            case 3: return at >= 40;
            case 4: return row % 2 == 0;
            case 5: return row % 23 == 0;
            default: return row % 23 != 0;
        }
    };
    auto valueOf = [](int64_t row) {
        return static_cast<__int128>(row * 7 % 100 - 50);
    };
    std::vector<uint8_t> selection;
    for (int64_t row = 0; row < rows; ++row) {
        selection.push_back(row % 3 == 0 ? 0 : 1 << row % 8);
    }
    arrow::FieldVector fields;
    arrow::ArrayVector arrays;
    for (const auto& type : types) {
        auto values = arrow::AllocateBuffer(rows * type->byte_width()).ValueOrDie();
        auto validity = arrow::AllocateBuffer(arrow::bit_util::BytesForBits(rows)).ValueOrDie();
        for (int64_t row = 0; row < rows; ++row) {
            const __int128 value = valueOf(row);
            std::memcpy(values->mutable_data() + row * type->byte_width(), &value, static_cast<size_t>(type->byte_width()));
            arrow::bit_util::SetBitTo(validity->mutable_data(), row, !isNull(row));
        }
        fields.push_back(arrow::field(type->ToString(), type));
        arrays.push_back(arrow::MakeArray(arrow::ArrayData::Make(
            type, rows, {std::shared_ptr<arrow::Buffer>(std::move(validity)), std::shared_ptr<arrow::Buffer>(std::move(values))})));
    }
    const TTempDir dir;
    const std::string path = (dir.Path() / "test_io_qdb_null_rows.parquet").string();
    for (const bool dictionary : {true, false}) {
        for (const int64_t pageRows : {13, 5003}) {
            parquet::WriterProperties::Builder properties;
            // A page is cut after every write of a batch.
            properties.data_pagesize(1)->write_batch_size(pageRows);
            if (!dictionary) {
                properties.disable_dictionary();
            }
            auto output = arrow::io::FileOutputStream::Open(path).ValueOrDie();
            ASSERT_TRUE(parquet::arrow::WriteTable(*arrow::Table::Make(arrow::schema(fields), arrays),
                arrow::default_memory_pool(), output, 9001, properties.build()).ok());
            ASSERT_TRUE(output->Close().ok());
            auto input = arrow::io::ReadableFile::Open(path).ValueOrDie();
            auto file = parquet::ParquetFileReader::Open(input);
            for (size_t column = 0; column < types.size(); ++column) {
                for (const bool selected : {false, true}) {
                    const std::string label = types[column]->ToString() + (dictionary ? " dictionary" : " plain") +
                        " pages of " + std::to_string(pageRows) + (selected ? " selected" : "");
                    const auto width = static_cast<size_t>(types[column]->byte_width());
                    TParquetColumnScan scan(*file, input, static_cast<int>(column), types[column], {0, 1, 2}, arrow::default_memory_pool());
                    int64_t mismatches = 0;
                    int64_t begin = 0;
                    for (size_t read = 0; begin < rows; ++read) {
                        constexpr int64_t sizes[] = {1, 7, 64, 100, 4099, 9000};
                        const int64_t count = std::min(sizes[read % std::size(sizes)], rows - begin);
                        const auto values = scan.Read(count, selected ? selection.data() + begin : nullptr).Values;
                        ASSERT_EQ(values->length(), count) << label;
                        int64_t nulls = 0;
                        for (int64_t i = 0; i < count; ++i) {
                            const int64_t row = begin + i;
                            nulls += isNull(row);
                            // A PLAIN page stores the rows the selection drops as well.
                            const bool dropped = dictionary && selected && selection[row] == 0;
                            const __int128 expected = isNull(row) || dropped ? 0 : valueOf(row);
                            const bool same = values->IsNull(i) == isNull(row) &&
                                std::memcmp(values->data()->buffers[1]->data() + i * width, &expected, width) == 0;
                            if (!same && mismatches++ < 5) {
                                ADD_FAILURE() << label << " row " << row;
                            }
                        }
                        EXPECT_EQ(values->null_count(), nulls) << label;
                        begin += count;
                    }
                    EXPECT_EQ(mismatches, 0) << label;
                }
            }
        }
    }
}

namespace {

std::vector<parquet::ByteArray> ByteArrays(const std::vector<std::string>& values) {
    std::vector<parquet::ByteArray> entries;
    for (const auto& value : values) {
        entries.emplace_back(static_cast<uint32_t>(value.size()), reinterpret_cast<const uint8_t*>(value.data()));
    }
    return entries;
}

std::string HandleEntry(const TStringDictionary& dictionary, int64_t index) {
    return {reinterpret_cast<const char*>(dictionary.Data) + dictionary.Offsets[index],
        static_cast<size_t>(dictionary.Offsets[index + 1] - dictionary.Offsets[index])};
}

uint64_t EntryHash(const TStringDictionary& dictionary, int64_t index) {
    const auto entry = HandleEntry(dictionary, index);
    return static_cast<uint64_t>(qdb_string_hash_bytes(
        reinterpret_cast<const uint8_t*>(entry.data()), static_cast<int64_t>(entry.size())));
}

// A file of one row group and one string column, whose chunk `write` writes page by page.
std::shared_ptr<arrow::io::BufferReader> FileOfStringPages(
    parquet::Repetition::type repetition,
    const std::shared_ptr<parquet::WriterProperties>& properties,
    int64_t rows,
    const std::function<void(const std::shared_ptr<arrow::io::OutputStream>&, parquet::ColumnChunkMetaDataBuilder*)>& write)
{
    parquet::SchemaDescriptor schema;
    schema.Init(parquet::schema::GroupNode::Make("schema", parquet::Repetition::REQUIRED,
        {parquet::schema::ByteArray("s", repetition)}));
    auto output = arrow::io::BufferOutputStream::Create().ValueOrDie();
    EXPECT_TRUE(output->Write("PAR1", 4).ok());
    auto footer = parquet::FileMetaDataBuilder::Make(&schema, properties);
    auto* rowGroup = footer->AppendRowGroup();
    rowGroup->set_num_rows(rows);
    write(output, rowGroup->NextColumnChunk());
    rowGroup->Finish(output->Tell().ValueOrDie() - 4, 0);
    parquet::WriteFileMetaData(*footer->Finish(), output.get());
    return std::make_shared<arrow::io::BufferReader>(output->Finish().ValueOrDie());
}

} // namespace

// A data page may hold no values at all. The scan reads and skips past such pages, and still refuses a
// chunk with fewer or more values than rows.
TEST(IOTest, ScanReadsPastEmptyPages) {
    using EStrings = TParquetColumnScan::EStrings;
    struct TLayout {
        std::string Name;
        bool V1;
        parquet::Compression::type Codec = parquet::Compression::UNCOMPRESSED;
        // The flag in a v2 page, which Arrow before 3.0 did not set.
        bool IsCompressed = false;
        std::string CreatedBy = parquet::DEFAULT_CREATED_BY;
    };
    const std::vector<TLayout> layouts = {
        {"v1", true},
        {"v2", false},
        {"SNAPPY v1", true, parquet::Compression::SNAPPY},
        {"SNAPPY v2", false, parquet::Compression::SNAPPY, true},
        {"SNAPPY v2 of Arrow 2", false, parquet::Compression::SNAPPY, false, "parquet-cpp version 1.5.1-SNAPSHOT"},
    };
    // The pages of the rows a, a, b. A PLAIN string is its length and bytes; dictionary indices are
    // their bit width and a run: twice its length and the index.
    struct TPage {
        int32_t Values;
        std::string Body;
    };
    const std::string a("\1\0\0\0a", 5);
    const std::string b("\1\0\0\0b", 5);
    const std::vector<TPage> plain = {{0, ""}, {2, a + a}, {0, ""}, {0, ""}, {1, b}, {0, ""}};
    const std::vector<TPage> indices = {{0, {1}}, {2, {1, 4, 0}}, {0, {1}}, {0, {1}}, {1, {1, 2, 1}}, {0, {1}}};
    auto fileOf = [&](const TLayout& layout, bool dictionary, int64_t rows) {
        const auto properties = parquet::WriterProperties::Builder()
            .compression(layout.Codec)->created_by(layout.CreatedBy)->build();
        return FileOfStringPages(parquet::Repetition::REQUIRED, properties, rows, [&](const auto& output, auto* chunk) {
            auto writer = parquet::PageWriter::Open(output, layout.Codec, chunk);
            if (dictionary) {
                writer->WriteDictionaryPage({arrow::Buffer::FromString(a + b), 2, parquet::Encoding::PLAIN});
            }
            const auto encoding = dictionary ? parquet::Encoding::RLE_DICTIONARY : parquet::Encoding::PLAIN;
            for (const auto& [values, body] : dictionary ? indices : plain) {
                auto buffer = arrow::Buffer::FromString(body);
                if (writer->has_compressor()) {
                    std::shared_ptr<arrow::ResizableBuffer> block = arrow::AllocateResizableBuffer(0).ValueOrDie();
                    writer->Compress(*buffer, block.get());
                    buffer = block;
                }
                const auto size = static_cast<int64_t>(body.size());
                if (layout.V1) {
                    writer->WriteDataPage(parquet::DataPageV1(
                        buffer, values, encoding, parquet::Encoding::RLE, parquet::Encoding::RLE, size));
                } else {
                    writer->WriteDataPage(parquet::DataPageV2(
                        buffer, values, 0, values, encoding, 0, 0, size, layout.IsCompressed));
                }
            }
            writer->Close(dictionary, false);
        });
    };
    for (const auto& layout : layouts) {
        for (const bool dictionary : {true, false}) {
            for (const auto strings : {EStrings::Values, EStrings::Codes}) {
                SCOPED_TRACE(testing::Message() << layout.Name << (dictionary ? " dictionary" : " plain")
                    << (strings == EStrings::Codes ? " as codes" : " as values"));
                // The strings of a row group of `rows` rows without its first `skipped`, joined.
                auto read = [&](int64_t rows, int64_t skipped) {
                    auto input = fileOf(layout, dictionary, rows);
                    auto file = parquet::ParquetFileReader::Open(input);
                    TParquetColumnScan scan(*file, input, 0, arrow::utf8(), {0}, arrow::default_memory_pool(), strings);
                    scan.Skip(skipped);
                    const auto [values, entries] = scan.Read(rows - skipped);
                    std::string joined;
                    for (int64_t row = 0; row < values->length(); ++row) {
                        joined += entries
                            ? HandleEntry(entries->Handle, static_cast<const arrow::Int32Array&>(*values).Value(row))
                            : static_cast<const arrow::StringArray&>(*values).GetString(row);
                    }
                    return joined;
                };
                EXPECT_EQ(read(3, 0), "aab");
                EXPECT_EQ(read(3, 2), "b");
                EXPECT_THROW(read(4, 0), parquet::ParquetException);
                EXPECT_THROW(read(2, 0), parquet::ParquetException);
            }
        }
    }
}

// A SNAPPY page without values may have no block: here a dictionary without entries, and a v2 page of NULLs,
// which is only its levels. A block that ends before its page is an error.
TEST(IOTest, ScanOfSnappyPagesWithoutAWholeBlock) {
    const auto properties = parquet::WriterProperties::Builder().compression(parquet::Compression::SNAPPY)->build();
    // Three rows in a v2 page after an empty dictionary: a run of three levels, and a block of `size` bytes.
    auto read = [&](bool null, const std::string& block, int64_t size) {
        auto write = [&](const auto& output, auto* chunk) {
            // This writer stores the pages as they are given.
            auto writer = parquet::PageWriter::Open(output, parquet::Compression::UNCOMPRESSED, chunk);
            writer->WriteDictionaryPage({arrow::Buffer::FromString(""), 0, parquet::Encoding::PLAIN});
            const std::string levels = {6, null ? '\0' : '\1'};
            writer->WriteDataPage(parquet::DataPageV2(arrow::Buffer::FromString(levels + block), 3, null ? 3 : 0, 3,
                parquet::Encoding::PLAIN, 2, 0, 2 + size, true));
            writer->Close(true, false);
        };
        auto input = FileOfStringPages(parquet::Repetition::OPTIONAL, properties, 3, write);
        auto file = parquet::ParquetFileReader::Open(input);
        TParquetColumnScan scan(*file, input, 0, arrow::utf8(), {0}, arrow::default_memory_pool());
        return scan.Read(3).Values;
    };
    EXPECT_EQ(read(true, "", 0)->null_count(), 3);
    // The PLAIN strings a, b and c in one literal, then without the last byte.
    const std::string values("\1\0\0\0a\1\0\0\0b\1\0\0\0c", 15);
    const auto strings = read(false, "\x0f\x38" + values, 15);
    EXPECT_EQ(static_cast<const arrow::StringArray&>(*strings).GetString(2), "c");
    EXPECT_THROW(read(false, "\x0f\x34" + values.substr(0, 14), 15), parquet::ParquetException);
}

namespace {

// The name, offset and size of a field of a C++ struct.
template <typename T, typename TValue>
std::tuple<std::string, int, int> Field(const char* name, TValue T::* member) {
    const T object{};
    const auto offset = reinterpret_cast<const char*>(&(object.*member)) - reinterpret_cast<const char*>(&object);
    return {name, offset, sizeof(TValue)};
}

} // namespace

// C++ and the kernels share these structs: each field has the name, offset and size that the
// type of qumirdb.oz gives it.
TEST(IOTest, StructsSharedWithKernelsMatchQumirdbOz) {
    using namespace NQumir::NAst;
    using TLayout = std::vector<std::tuple<std::string, int, int>>;
    auto declared = [](const std::string& name) {
        const auto type = UnwrapNamedType(NQumir::NRegistry::QumirDbNamedType(TestTypes(), name));
        NQumir::NIR::TTypeTable table;
        const int id = NQumir::NIR::FromAstType(type, table);
        TLayout layout;
        for (const auto& [field, fieldType] : TMaybeType<TStructType>(type).Cast()->Fields) {
            layout.emplace_back(field, table.FieldOffset(id, layout.size()),
                table.SizeInBytes(NQumir::NIR::FromAstType(fieldType, table)));
        }
        layout.emplace_back(name, 0, table.SizeInBytes(id));
        return layout;
    };
    EXPECT_EQ(declared("TColumn"), (TLayout{
        Field("Data", &TColumn::Data), Field("DataBitOffset", &TColumn::DataBitOffset),
        Field("Mask", &TColumn::Mask), Field("MaskBitOffset", &TColumn::MaskBitOffset),
        Field("Offsets", &TColumn::Offsets), Field("OffsetWidth", &TColumn::OffsetWidth),
        Field("Dictionary", &TColumn::Dictionary), {"TColumn", 0, sizeof(TColumn)}}));
    EXPECT_EQ(declared("StringDictionary"), (TLayout{
        Field("Size", &TStringDictionary::Size), Field("Offsets", &TStringDictionary::Offsets),
        Field("Data", &TStringDictionary::Data), Field("Hashes", &TStringDictionary::Hashes),
        Field("Codes", &TStringDictionary::Codes), {"StringDictionary", 0, sizeof(TStringDictionary)}}));
    EXPECT_EQ(declared("TRowSet"), (TLayout{
        Field("ColumnCount", &TRowSet::ColumnCount), Field("RowCount", &TRowSet::RowCount),
        Field("Columns", &TRowSet::Columns), Field("Selection", &TRowSet::Selection),
        Field("Hash", &TRowSet::Hash), Field("Destroy", &TRowSet::Destroy),
        Field("Private", &TRowSet::Private), Field("RefCount", &TRowSet::RefCount),
        {"TRowSet", 0, sizeof(TRowSet)}}));
    EXPECT_EQ(declared("KernelParams"), (TLayout{
        Field("Regexes", &TKernelParams::Regexes), Field("Strings", &TKernelParams::Strings),
        Field("Words", &TKernelParams::Words), Field("Counters", &TKernelParams::Counters),
        {"KernelParams", 0, sizeof(TKernelParams)}}));
    EXPECT_EQ(declared("KernelCounters"), (TLayout{
        Field("LateWindowRows", &TKernelCounters::LateWindowRows), Field("Failure", &TKernelCounters::Failure),
        Field("Groups", &TKernelCounters::Groups), Field("MaxGroups", &TKernelCounters::MaxGroups),
        Field("Bound", &TKernelCounters::Bound), Field("Time", &TKernelCounters::Time),
        {"KernelCounters", 0, sizeof(TKernelCounters)}}));
    EXPECT_EQ(declared("StringView"), (TLayout{
        Field("Data", &TStringView::Data), Field("Size", &TStringView::Size),
        {"StringView", 0, sizeof(TStringView)}}));
    EXPECT_EQ(declared("OwnedString"), (TLayout{
        Field("Data", &TOwnedString::Data), Field("Size", &TOwnedString::Size),
        {"OwnedString", 0, sizeof(TOwnedString)}}));
}

// A copied chunk dictionary of an interned column hashes its entries and takes their codes
// from the graph's TStringCodes, where equal strings of any dictionary share a code.
TEST(IOTest, CopiedDictionaryInternsItsEntries) {
    const std::vector<std::string> distinct = {"a", "b", "", "abc", std::string(40, 'x')};
    auto copy = CopyChunkDictionary(ByteArrays(distinct), nullptr);
    const auto& handle = copy->Handle;
    ASSERT_EQ(handle.Size, 5);
    EXPECT_FALSE(handle.Hashes);
    EXPECT_FALSE(handle.Codes);
    EXPECT_EQ(handle.Offsets[0], 0);
    for (int64_t i = 0; i < handle.Size; ++i) {
        EXPECT_EQ(HandleEntry(handle, i), distinct[static_cast<size_t>(i)]);
    }

    TStringCodes codes;
    auto interned = CopyChunkDictionary(ByteArrays(distinct), &codes);
    auto repeated = CopyChunkDictionary(ByteArrays({"abc", "new", "abc", ""}), &codes);
    ASSERT_TRUE(interned->Handle.Hashes && interned->Handle.Codes);
    std::map<std::string, int32_t> byString;
    for (const auto* dictionary : {&interned->Handle, &repeated->Handle}) {
        for (int64_t i = 0; i < dictionary->Size; ++i) {
            EXPECT_EQ(dictionary->Hashes[i], EntryHash(*dictionary, i));
            byString.try_emplace(HandleEntry(*dictionary, i), dictionary->Codes[i]);
            EXPECT_EQ(byString.at(HandleEntry(*dictionary, i)), dictionary->Codes[i]);
        }
    }
    std::set<int32_t> distinctCodes;
    for (const auto& [_, code] : byString) {
        distinctCodes.insert(code);
    }
    EXPECT_EQ(distinctCodes.size(), byString.size());

    // An empty dictionary gets one empty entry: code 0 of a NULL row stays in bounds.
    auto empty = CopyChunkDictionary({}, &codes);
    ASSERT_EQ(empty->Handle.Size, 1);
    EXPECT_EQ(HandleEntry(empty->Handle, 0), "");
    ASSERT_TRUE(empty->Handle.Hashes && empty->Handle.Codes);
    EXPECT_EQ(empty->Handle.Hashes[0], EntryHash(empty->Handle, 0));
    EXPECT_EQ(empty->Handle.Codes[0], byString.at(""));
}

// The scans of a graph intern their chunks at once: a string gets one code whichever scan
// interns it first, and the codes are 0..n-1.
TEST(IOTest, ScansInternTheirChunksConcurrently) {
    std::vector<std::string> pool;
    for (int i = 0; i < 2000; ++i) {
        pool.push_back("s" + std::to_string(i));
    }
    constexpr int Threads = 8;
    TStringCodes codes;
    std::vector<std::vector<std::shared_ptr<const TScanDictionary>>> copies(Threads);
    std::vector<std::thread> threads;
    for (int t = 0; t < Threads; ++t) {
        threads.emplace_back([&, t] {
            // Overlapping windows of the pool, each in its own order and with duplicates.
            for (int chunk = 0; chunk < 20; ++chunk) {
                std::vector<std::string> entries;
                for (int i = 0; i < 300; ++i) {
                    entries.push_back(pool[static_cast<size_t>(t * 131 + chunk * 97 + i * (t + 1)) % pool.size()]);
                }
                copies[static_cast<size_t>(t)].push_back(CopyChunkDictionary(ByteArrays(entries), &codes));
            }
        });
    }
    for (auto& thread : threads) {
        thread.join();
    }
    std::map<std::string, int32_t> byString;
    for (const auto& chunks : copies) {
        for (const auto& copy : chunks) {
            const auto& handle = copy->Handle;
            for (int64_t i = 0; i < handle.Size; ++i) {
                const auto [found, _] = byString.try_emplace(HandleEntry(handle, i), handle.Codes[i]);
                EXPECT_EQ(found->second, handle.Codes[i]);
            }
        }
    }
    std::set<int32_t> distinctCodes;
    for (const auto& [_, code] : byString) {
        distinctCodes.insert(code);
    }
    ASSERT_EQ(distinctCodes.size(), byString.size());
    EXPECT_EQ(*distinctCodes.begin(), 0);
    EXPECT_EQ(*distinctCodes.rbegin(), static_cast<int32_t>(byString.size()) - 1);
}

// A column whose chunks are all dictionary-encoded comes as int32 codes into the dictionary
// of its chunk: a NULL row has code 0, and a batch across row groups indexes one dictionary
// that joins theirs. An interned column hashes the entries and gives a string one code in
// every batch.
TEST(IOTest, ScanDictionaryStringsAsCodes) {
    constexpr int64_t rowGroupRows = 1000;
    constexpr int64_t rows = 3 * rowGroupRows;
    const std::vector<std::vector<std::string>> values = {{"alpha", "b", ""}, {"b", "delta"}};
    // The last row group is all NULL.
    auto expected = [&](int64_t row) -> std::optional<std::string> {
        const auto group = static_cast<size_t>(row / rowGroupRows);
        if (group == values.size() || row % 7 == 3) {
            return std::nullopt;
        }
        return values[group][static_cast<size_t>(row) % values[group].size()];
    };
    const TTempDir dir;
    const std::string path = (dir.Path() / "test_io_qdb_dictionary_codes.parquet").string();
    {
        arrow::StringBuilder strings;
        arrow::Int64Builder numbers;
        for (int64_t row = 0; row < rows; ++row) {
            const auto value = expected(row);
            ASSERT_TRUE((value ? strings.Append(*value) : strings.AppendNull()).ok());
            ASSERT_TRUE(numbers.Append(row).ok());
        }
        auto schema = arrow::schema({arrow::field("s", arrow::utf8()), arrow::field("i", arrow::int64(), false)});
        auto table = arrow::Table::Make(schema, {strings.Finish().ValueOrDie(), numbers.Finish().ValueOrDie()});
        auto output = arrow::io::FileOutputStream::Open(path).ValueOrDie();
        ASSERT_TRUE(parquet::arrow::WriteTable(*table, arrow::default_memory_pool(), output, rowGroupRows).ok());
    }
    NQdb::TParquetFile file(path);
    const std::vector<std::string> names = {"s", "i"};
    EXPECT_EQ(file.DictionaryColumns(names, std::vector<int>{0, 1}), std::vector<std::string>{"s"});

    for (const bool interned : {false, true}) {
        // Every read of an interned column gives a string one code.
        auto codes = interned ? std::make_shared<TStringCodes>() : nullptr;
        std::map<std::string, int32_t> byString;
        for (const auto& columns : {TColumnNames{"s"}, TColumnNames{"s", "i"}}) {
            const bool alone = columns.size() == 1;
            const std::string read = std::string(alone ? "alone" : "with i") + (interned ? " interned" : "");
            auto source = file.MakeSource(std::nullopt, columns, {{.Name = "s", .Interned = interned}}, codes);
            int64_t row = 0;
            TRowSet rowSet{};
            while (source->Next(rowSet)) {
                const auto& column = rowSet.Columns[0];
                ASSERT_TRUE(column.Dictionary) << read;
                const auto& dictionary = *column.Dictionary;
                // One batch: the dictionaries of the row groups, the all-NULL one's a single entry.
                EXPECT_EQ(rowSet.RowCount, rows) << read;
                EXPECT_EQ(dictionary.Size, static_cast<int64_t>(values[0].size() + values[1].size() + 1)) << read;
                EXPECT_EQ(static_cast<bool>(dictionary.Hashes), interned) << read;
                EXPECT_EQ(static_cast<bool>(dictionary.Codes), interned) << read;
                for (int64_t i = 0; dictionary.Hashes && i < dictionary.Size; ++i) {
                    EXPECT_EQ(dictionary.Hashes[i], EntryHash(dictionary, i)) << read;
                    byString.try_emplace(HandleEntry(dictionary, i), dictionary.Codes[i]);
                    EXPECT_EQ(byString.at(HandleEntry(dictionary, i)), dictionary.Codes[i]) << read;
                }
                for (int64_t i = 0; i < rowSet.RowCount; ++i, ++row) {
                    const int64_t bit = column.MaskBitOffset + i;
                    const bool valid = !column.Mask || (column.Mask[bit / 8] >> (bit % 8) & 1);
                    if (!valid) {
                        EXPECT_FALSE(expected(row)) << read << " row " << row;
                        EXPECT_EQ(reinterpret_cast<const int32_t*>(column.Data)[i], 0) << read << " row " << row;
                        continue;
                    }
                    EXPECT_EQ(DictionaryEntry(column, i), expected(row)) << read << " row " << row;
                }
                NQdb::Release(&rowSet);
            }
            EXPECT_EQ(row, rows) << read;
        }
    }
}

namespace {

// Keeps the rows whose key, the scan's first column, `keep` keeps, as a runtime filter does.
class TKeyFilter final : public IScanFilter {
public:
    explicit TKeyFilter(std::function<bool(int64_t)> keep)
        : Keep_(std::move(keep))
    {}

    std::span<const int64_t> Columns() const override {
        return Columns_;
    }

    bool Begin(size_t rows, const uint8_t*) override {
        Selection_.assign(rows, 0);
        return true;
    }

    size_t Filter(TRowSet& batch) override {
        // The other columns are not decoded yet.
        KeysFirst = KeysFirst && !batch.Columns[1].Data && !batch.Columns[2].Data;
        const auto* keys = reinterpret_cast<const int64_t*>(batch.Columns[0].Data);
        for (int64_t i = 0; i < batch.RowCount; ++i) {
            Selection_[static_cast<size_t>(i)] = Keep_(keys[i]) ? 1 : 0;
        }
        ++Batches;
        return static_cast<size_t>(std::ranges::count(Selection_, 1));
    }

    const uint8_t* Selection() const override {
        return Selection_.data();
    }

    const uint64_t* Hashes() const override {
        return nullptr;
    }

    void Attach(TRowSet& batch) override {
        Kept.push_back(std::move(Selection_));
        batch.Selection = Kept.back().data();
    }

    size_t Batches = 0;
    bool KeysFirst = true;
    std::deque<std::vector<uint8_t>> Kept;

private:
    const std::function<bool(int64_t)> Keep_;
    const std::vector<int64_t> Columns_{0};
    std::vector<uint8_t> Selection_;
};

// Makes the dictionary page of a column chunk of 1000 entries claim 64, so its data pages
// index past it.
void ShrinkDictionary(const std::string& path, int rowGroup, int column) {
    std::string bytes;
    {
        std::ifstream in(path, std::ios::binary);
        bytes.assign(std::istreambuf_iterator<char>(in), {});
    }
    const int64_t dictionaryOffset = parquet::ParquetFileReader::OpenFile(path)
        ->metadata()->RowGroup(rowGroup)->ColumnChunk(column)->dictionary_page_offset();
    ASSERT_GT(dictionaryOffset, 0);
    // PageHeader in Thrift compact: field 7 is the DictionaryPageHeader, its field 1 is num_values.
    auto varintEnd = [&](size_t pos) {
        while (bytes[pos++] & 0x80) {
        }
        return pos;
    };
    size_t pos = static_cast<size_t>(dictionaryOffset);
    int field = 0;
    bool patched = false;
    while (!patched) {
        const auto header = static_cast<uint8_t>(bytes[pos++]);
        field += header >> 4;
        if (field == 7 && (header & 0x0F) == 12) {
            ASSERT_EQ(static_cast<uint8_t>(bytes[pos]), 0x15);
            ASSERT_EQ(varintEnd(pos + 1) - (pos + 1), 2u);
            // Zigzag varints: 1000 entries become 64.
            ASSERT_EQ(static_cast<uint8_t>(bytes[pos + 1]), 0xD0);
            ASSERT_EQ(static_cast<uint8_t>(bytes[pos + 2]), 0x0F);
            bytes[pos + 1] = static_cast<char>(0x80);
            bytes[pos + 2] = 0x01;
            patched = true;
        } else {
            pos = varintEnd(pos);
        }
    }
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    out.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
}

} // namespace

// A filtered scan decodes the filter's key of a batch and runs the filter before it decodes the
// other columns. A batch the filter drops whole comes back empty with its other columns skipped,
// not decoded, and the next batches still line up with their keys across row groups. From
// dictionary pages, the other columns are stored only for the rows the filter keeps. A scan read
// a window at a time does the same per window: a window the filter drops is not decoded.
TEST(IOTest, FilteredScanProbesTheKeysOfABatchFirst) {
    constexpr int64_t batchRows = int64_t{1} << 18;
    constexpr int64_t rows = 3 * batchRows;
    constexpr int64_t rowGroupRows = 100000;
    auto value = [](int64_t row) -> std::optional<int32_t> {
        if (row % 7 == 3) {
            return std::nullopt;
        }
        return static_cast<int32_t>(row % 50);
    };
    auto plainOf = [](int64_t row) {
        return row % 1000 * 3;
    };
    // The filter drops the second batch whole and keeps every tenth row of the others.
    auto keep = [](int64_t key) {
        return key / batchRows != 1 && key % 10 == 0;
    };
    const TTempDir dir;
    const std::string path = (dir.Path() / "test_io_qdb_filtered_scan.parquet").string();
    {
        arrow::Int64Builder keys;
        arrow::Int32Builder values;
        arrow::Int64Builder plain;
        for (int64_t row = 0; row < rows; ++row) {
            ASSERT_TRUE(keys.Append(row).ok());
            const auto v = value(row);
            ASSERT_TRUE((v ? values.Append(*v) : values.AppendNull()).ok());
            ASSERT_TRUE(plain.Append(plainOf(row)).ok());
        }
        auto schema = arrow::schema({
            arrow::field("k", arrow::int64(), false),
            arrow::field("v", arrow::int32()),
            arrow::field("p", arrow::int64(), false),
        });
        auto table = arrow::Table::Make(schema, {
            keys.Finish().ValueOrDie(), values.Finish().ValueOrDie(), plain.Finish().ValueOrDie()});
        auto output = arrow::io::FileOutputStream::Open(path).ValueOrDie();
        ASSERT_TRUE(parquet::arrow::WriteTable(*table, arrow::default_memory_pool(), output, rowGroupRows).ok());
        ASSERT_TRUE(output->Close().ok());
    }
    std::vector<int64_t> firstKeys;
    int64_t kept = 0;
    // Checks the rows of `rowSet` that start at key `first`.
    auto check = [&](const TRowSet& rowSet, int64_t first) {
        ASSERT_EQ(rowSet.ColumnCount, 3);
        ASSERT_NE(rowSet.Selection, nullptr);
        const auto* keys = reinterpret_cast<const int64_t*>(rowSet.Columns[0].Data);
        const auto& values = rowSet.Columns[1];
        const auto* plain = reinterpret_cast<const int64_t*>(rowSet.Columns[2].Data);
        firstKeys.push_back(keys[0]);
        for (int64_t i = 0; i < rowSet.RowCount; ++i) {
            const int64_t row = keys[i];
            ASSERT_EQ(row, first + i);
            ASSERT_EQ(rowSet.Selection[i] != 0, keep(row)) << "row " << row;
            EXPECT_EQ(plain[i], rowSet.Selection[i] ? plainOf(row) : 0) << "row " << row;
            if (!rowSet.Selection[i]) {
                continue;
            }
            ++kept;
            const int64_t bit = values.MaskBitOffset + i;
            const bool valid = !values.Mask || (values.Mask[bit / 8] >> (bit % 8) & 1);
            ASSERT_EQ(valid, value(row).has_value()) << "row " << row;
            if (valid) {
                EXPECT_EQ(reinterpret_cast<const int32_t*>(values.Data)[i], *value(row)) << "row " << row;
            }
        }
    };
    int64_t expected = 0;
    for (int64_t row = 0; row < rows; ++row) {
        expected += keep(row);
    }
    // Row group 3 lies inside the dropped batch: a decode of its column p would fail.
    ShrinkDictionary(path, 3, 2);
    ASSERT_FALSE(HasFatalFailure());
    NQdb::TParquetFile file(path);
    TRowSet rowSet{};
    // Read a window at a time, the filter runs per window: the windows of the second batch are
    // dropped before their other columns are decoded, and the windows line up with their keys.
    // Windows end at row groups, so the one of row group 3 skips its pages whole.
    TKeyFilter windowFilter(keep);
    auto windowed = file.MakeSource(std::nullopt, TColumnNames{"k", "v", "p"});
    int64_t first = 0;
    while (windowed->NextWindowed(rowSet, &windowFilter)) {
        ASSERT_EQ(rowSet.Destroy, NQdb::DestroyBatchWindows);
        EXPECT_FALSE(NQdb::NScheduler::TSlot{.RowSet = rowSet}.IsWatermark());
        auto& windows = *static_cast<NQdb::IBatchWindows*>(rowSet.Private);
        for (int64_t start = 0; start < rowSet.RowCount;) {
            const auto count = std::min(rowGroupRows - (first + start) % rowGroupRows, rowSet.RowCount - start);
            TRowSet view{};
            if (windows.Window(static_cast<size_t>(start), static_cast<size_t>(count), view)) {
                ASSERT_EQ(view.RowCount, count);
                check(view, first + start);
            }
            start += count;
        }
        first += rowSet.RowCount;
        NQdb::Release(&rowSet);
    }
    EXPECT_EQ(first, rows);
    EXPECT_EQ(firstKeys, (std::vector<int64_t>{0, 100000, 200000, 2 * batchRows, 600000, 700000}));
    EXPECT_EQ(kept, expected);
    EXPECT_EQ(windowFilter.Batches, 10u);
    EXPECT_TRUE(windowFilter.KeysFirst);
    windowed.reset();
    firstKeys.clear();
    kept = 0;

    TKeyFilter filter(keep);
    auto source = file.MakeSource(std::nullopt, TColumnNames{"k", "v", "p"});
    int64_t batches = 0;
    while (source->NextFiltered(rowSet, filter)) {
        // A dropped batch comes back empty: one call reads one batch.
        ++batches;
        if (!rowSet.RowCount) {
            continue;
        }
        check(rowSet, reinterpret_cast<const int64_t*>(rowSet.Columns[0].Data)[0]);
        NQdb::Release(&rowSet);
    }
    EXPECT_EQ(firstKeys, (std::vector<int64_t>{0, 2 * batchRows}));
    EXPECT_EQ(batches, 3);
    EXPECT_EQ(kept, expected);
    EXPECT_EQ(filter.Batches, 3u);
    EXPECT_TRUE(filter.KeysFirst);

    // Read unfiltered, the shrunk dictionary fails the scan, and the error names the file.
    auto unfiltered = file.MakeSource(std::nullopt, TColumnNames{"p"});
    try {
        while (unfiltered->Next(rowSet)) {
            NQdb::Release(&rowSet);
        }
        ADD_FAILURE() << "the shrunk dictionary was read";
    } catch (const NQumir::TError& error) {
        EXPECT_NE(std::string(error.what()).find(path + ": a dictionary index of column 'p' is out of range"),
            std::string::npos) << error.what();
    }
}

// A batch the filter drops in a row group of more than 2^18 rows ends inside a page: the skip
// passes part of the page, and the next batch reads on from the row after it. Strings read as
// codes and as values, booleans, FLBA decimals and numbers read as dictionary indices, in v1
// and v2 pages of a few kilobytes.
TEST(IOTest, FilteredScanSkipsToTheMiddleOfAPage) {
    constexpr int64_t batchRows = int64_t{1} << 18;
    constexpr int64_t rows = batchRows + 3000;
    auto label = [](int64_t row) {
        return "label-" + std::to_string(row % 37);
    };
    auto text = [](int64_t row) -> std::optional<std::string> {
        if (row % 11 == 4) {
            return std::nullopt;
        }
        return "row-" + std::to_string(row);
    };
    auto flag = [](int64_t row) {
        return row % 3 == 1;
    };
    auto decimal = [](int64_t row) {
        return (static_cast<__int128>(row) << 64) + row * 7 - 5000;
    };
    auto number = [](int64_t row) {
        return static_cast<int32_t>(row % 1000);
    };
    const auto decimalType = arrow::decimal128(30, 2);
    for (const auto version : {parquet::ParquetDataPageVersion::V1, parquet::ParquetDataPageVersion::V2}) {
        const std::string name = version == parquet::ParquetDataPageVersion::V1 ? "v1" : "v2";
        const TTempDir dir;
        const std::string path = (dir.Path() / "test_io_qdb_skip_in_page.parquet").string();
        {
            arrow::Int64Builder keys;
            arrow::StringBuilder labels;
            arrow::StringBuilder texts;
            arrow::BooleanBuilder flags;
            arrow::Decimal128Builder decimals(decimalType);
            arrow::Int32Builder numbers;
            for (int64_t row = 0; row < rows; ++row) {
                ASSERT_TRUE(keys.Append(row).ok());
                ASSERT_TRUE(labels.Append(label(row)).ok());
                const auto value = text(row);
                ASSERT_TRUE((value ? texts.Append(*value) : texts.AppendNull()).ok());
                ASSERT_TRUE(flags.Append(flag(row)).ok());
                const __int128 unscaled = decimal(row);
                ASSERT_TRUE(decimals.Append(arrow::Decimal128(
                    static_cast<int64_t>(unscaled >> 64), static_cast<uint64_t>(unscaled))).ok());
                ASSERT_TRUE(numbers.Append(number(row)).ok());
            }
            auto schema = arrow::schema({
                arrow::field("k", arrow::int64(), false),
                arrow::field("s", arrow::utf8(), false),
                arrow::field("t", arrow::utf8()),
                arrow::field("b", arrow::boolean(), false),
                arrow::field("d", decimalType, false),
                arrow::field("n", arrow::int32(), false),
            });
            auto table = arrow::Table::Make(schema, {
                keys.Finish().ValueOrDie(), labels.Finish().ValueOrDie(), texts.Finish().ValueOrDie(),
                flags.Finish().ValueOrDie(), decimals.Finish().ValueOrDie(), numbers.Finish().ValueOrDie()});
            parquet::WriterProperties::Builder properties;
            properties.data_pagesize(3000)->write_batch_size(777)->data_page_version(version);
            auto output = arrow::io::FileOutputStream::Open(path).ValueOrDie();
            ASSERT_TRUE(parquet::arrow::WriteTable(
                *table, arrow::default_memory_pool(), output, rows, properties.build()).ok());
            ASSERT_TRUE(output->Close().ok());
        }
        // The filter drops the first batch whole and keeps every tenth row of the second.
        TKeyFilter filter([](int64_t key) {
            return key >= batchRows && key % 10 == 0;
        });
        NQdb::TParquetFile file(path);
        auto source = file.MakeSource(std::nullopt, TColumnNames{"k", "s", "t", "b", "d", "n"}, {{.Name = "s"}});
        std::vector<int64_t> firstKeys;
        int64_t kept = 0;
        TRowSet rowSet{};
        while (source->NextFiltered(rowSet, filter)) {
            if (!rowSet.RowCount) {
                continue;
            }
            ASSERT_EQ(rowSet.ColumnCount, 6) << name;
            const auto* keys = reinterpret_cast<const int64_t*>(rowSet.Columns[0].Data);
            const auto& texts = rowSet.Columns[2];
            const auto& flags = rowSet.Columns[3];
            const auto* decimals = reinterpret_cast<const __int128*>(rowSet.Columns[4].Data);
            const auto* numbers = reinterpret_cast<const int32_t*>(rowSet.Columns[5].Data);
            firstKeys.push_back(keys[0]);
            for (int64_t i = 0; i < rowSet.RowCount; ++i) {
                if (!rowSet.Selection[i]) {
                    continue;
                }
                const int64_t row = keys[i];
                ++kept;
                ASSERT_EQ(DictionaryEntry(rowSet.Columns[1], i), label(row)) << name << " row " << row;
                const int64_t bit = texts.MaskBitOffset + i;
                const bool valid = !texts.Mask || (texts.Mask[bit / 8] >> (bit % 8) & 1);
                ASSERT_EQ(valid, text(row).has_value()) << name << " row " << row;
                if (valid) {
                    const auto* offsets = static_cast<const int32_t*>(texts.Offsets);
                    const std::string value(texts.Data + (offsets[i] - offsets[0]),
                        static_cast<size_t>(offsets[i + 1] - offsets[i]));
                    ASSERT_EQ(value, *text(row)) << name << " row " << row;
                }
                const int64_t flagBit = flags.DataBitOffset + i;
                ASSERT_EQ((flags.Data[flagBit / 8] >> (flagBit % 8) & 1) != 0, flag(row)) << name << " row " << row;
                ASSERT_TRUE(decimals[i] == decimal(row)) << name << " row " << row;
                ASSERT_EQ(numbers[i], number(row)) << name << " row " << row;
            }
            NQdb::Release(&rowSet);
        }
        EXPECT_EQ(firstKeys, (std::vector<int64_t>{batchRows})) << name;
        EXPECT_EQ(kept, 300) << name;
    }
}

// The scan reads a string column as codes only when the footer proves it for every chunk
// it reads: a dictionary page, only dictionary-encoded data pages, and a dictionary of less
// than half the chunk.
TEST(IOTest, DictionaryColumnsComeFromTheFooter) {
    constexpr int64_t rowGroupRows = 2000;
    const TTempDir dir;
    const std::string path = (dir.Path() / "test_io_qdb_dictionary_rule.parquet").string();
    {
        arrow::StringBuilder low;
        arrow::StringBuilder distinct;
        arrow::StringBuilder fallback;
        arrow::StringBuilder plain;
        arrow::Int64Builder numbers;
        for (int64_t row = 0; row < 2 * rowGroupRows; ++row) {
            ASSERT_TRUE(low.Append(row % 3 == 0 ? "MAIL" : "AIR").ok());
            ASSERT_TRUE(distinct.Append("row-" + std::to_string(row)).ok());
            // 200 KB of distinct values per row group: the dictionary falls back to PLAIN at 64 KB.
            ASSERT_TRUE(fallback.Append(std::string(100, static_cast<char>('a' + row % 26)) + std::to_string(row)).ok());
            ASSERT_TRUE(plain.Append(row % 2 == 0 ? "x" : "y").ok());
            ASSERT_TRUE(numbers.Append(row).ok());
        }
        auto schema = arrow::schema({
            arrow::field("low", arrow::utf8(), false),
            arrow::field("distinct", arrow::utf8(), false),
            arrow::field("fallback", arrow::utf8(), false),
            arrow::field("plain", arrow::utf8(), false),
            arrow::field("i", arrow::int64(), false),
        });
        auto table = arrow::Table::Make(schema, {low.Finish().ValueOrDie(), distinct.Finish().ValueOrDie(),
            fallback.Finish().ValueOrDie(), plain.Finish().ValueOrDie(), numbers.Finish().ValueOrDie()});
        parquet::WriterProperties::Builder properties;
        properties.disable_dictionary("plain")->dictionary_pagesize_limit(64 << 10);
        auto output = arrow::io::FileOutputStream::Open(path).ValueOrDie();
        ASSERT_TRUE(parquet::arrow::WriteTable(
            *table, arrow::default_memory_pool(), output, rowGroupRows, properties.build()).ok());
    }
    bool fellBack = false;
    auto metadata = parquet::ParquetFileReader::OpenFile(path)->metadata();
    for (const auto& stats : metadata->RowGroup(0)->ColumnChunk(2)->encoding_stats()) {
        fellBack = fellBack || (stats.page_type != parquet::PageType::DICTIONARY_PAGE && stats.encoding == parquet::Encoding::PLAIN);
    }
    ASSERT_TRUE(fellBack);

    NQdb::TParquetFile file(path);
    const std::vector<std::string> names = {"low", "distinct", "fallback", "plain", "i", "missing"};
    EXPECT_EQ(file.DictionaryColumns(names, std::nullopt), std::vector<std::string>{"low"});
    EXPECT_EQ(file.DictionaryColumns(names, std::vector<int>{1}), std::vector<std::string>{"low"});
    EXPECT_TRUE(file.DictionaryColumns(names, std::vector<int>{}).empty());
}

// A dictionary page that claims fewer entries than the data pages index fails the read of
// codes, instead of coding rows past the dictionary.
TEST(IOTest, DictionaryIndexPastTheDictionaryFailsTheScan) {
    const TTempDir dir;
    const std::string path = (dir.Path() / "test_io_qdb_corrupt_dictionary.parquet").string();
    constexpr int64_t rows = 100000;
    {
        arrow::StringBuilder strings;
        for (int64_t row = 0; row < rows; ++row) {
            ASSERT_TRUE(strings.Append("value-" + std::to_string(1000 + row % 1000)).ok());
        }
        auto table = arrow::Table::Make(arrow::schema({arrow::field("s", arrow::utf8(), false)}),
            {strings.Finish().ValueOrDie()});
        parquet::WriterProperties::Builder properties;
        properties.enable_dictionary()->compression(parquet::Compression::UNCOMPRESSED);
        auto output = arrow::io::FileOutputStream::Open(path).ValueOrDie();
        ASSERT_TRUE(parquet::arrow::WriteTable(
            *table, arrow::default_memory_pool(), output, rows, properties.build()).ok());
    }
    ShrinkDictionary(path, 0, 0);
    ASSERT_FALSE(HasFatalFailure());

    NQdb::TParquetFile file(path);
    auto source = file.MakeSource(std::nullopt, TColumnNames{"s"}, {{.Name = "s"}});
    TRowSet rowSet{};
    EXPECT_THROW(
        while (source->Next(rowSet)) {
            NQdb::Release(&rowSet);
        },
        NQumir::TError);
}

// A table is the file of the one extension that exists, Parquet when none does; two files fail.
// OpenTable opens a .synthetic file as a stream and refuses a directory of that name.
TEST(IOTest, TableFilePathFindsTheOneFileOfATable) {
    TTempDir dir;
    const auto data = dir.Path().string();
    for (const auto* file : {"s.synthetic", "both.parquet", "both.synthetic"}) {
        std::ofstream(dir.Path() / file) << "[synthetic]\nrows = 1\nrate = 1\ntime = ts\n";
    }
    std::filesystem::create_directory(dir.Path() / "d.synthetic");
    EXPECT_EQ(NQdb::TableFilePath(data, "s", NQdb::TableExtensions), data + "/s.synthetic");
    EXPECT_TRUE(NQdb::OpenTable(data + "/s.synthetic")->IsStream());
    EXPECT_EQ(NQdb::TableFilePath(data, "missing", NQdb::TableExtensions), data + "/missing.parquet");
    EXPECT_EQ(NQdb::TableFilePath(data, "other/t.synthetic", NQdb::TableExtensions), "other/t.synthetic");
    auto expectError = [](auto&& open, const std::string& expected) {
        try {
            open();
            ADD_FAILURE() << "no error, expected: " << expected;
        } catch (const NQumir::TError& error) {
            EXPECT_EQ(std::string(error.what()), expected);
        }
    };
    expectError([&] {
        NQdb::TableFilePath(data, "both", NQdb::TableExtensions);
    }, "ambiguous table: both " + data + "/both.parquet and " + data + "/both.synthetic exist");
    expectError([&] {
        NQdb::OpenTable(data + "/d.synthetic");
    }, "cannot read table file " + data + "/d.synthetic: not a regular file");
}

// An event-time scan of a synthetic partition reports the time of the last row it read, across
// batches of 2^18 rows; a time below zero leaves it at 0.
TEST(SyntheticSource, ReportsTheEventTimeOfTheLastRow) {
    auto open = [](const std::string& start) {
        const auto table = TSyntheticTable::Load(
            "[synthetic]\nrows = 300000\nrate = 1000\nstart = " + start + "\ntime = ts\n", "t").value();
        auto source = table->MakeSource(std::vector<int>{0}, std::nullopt, {}, nullptr);
        source->TrackEventTime("ts", std::numeric_limits<uint64_t>::max());
        return source;
    };
    auto source = open("1970-01-01T00:00:00Z");
    EXPECT_EQ(source->Watermark(), 0u);
    TRowSet rows;
    ASSERT_TRUE(source->Next(rows));
    EXPECT_EQ(rows.RowCount, 262144);
    EXPECT_EQ(source->Watermark(), 262143000u);
    Release(&rows);
    ASSERT_TRUE(source->Next(rows));
    EXPECT_EQ(rows.RowCount, 300000 - 262144);
    EXPECT_EQ(source->Watermark(), 299999000u);
    Release(&rows);
    EXPECT_FALSE(source->Next(rows));

    auto before = open("1969-12-31T23:00:00Z");
    ASSERT_TRUE(before->Next(rows));
    EXPECT_EQ(before->Watermark(), 0u);
    Release(&rows);
}

// Row i has the time start + i ms - u_i with u_i in [0, 20 ms]. With a lateness of 5 ms a row of the
// second batch below the max of the first less 5 ms is dropped and counted, and W is the max time read
// less 5 ms. Without `late` a lateness of 0 fails at the first time below the one before it; with
// `late = fail` a lateness of 5 ms fails at the first late row.
TEST(SyntheticSource, DropsTheRowsBelowTheWatermarkOfTheirBatch) {
    const std::string spec = "[synthetic]\nrows = 300000\nrate = 1000\nstart = 2026-01-01T00:00:00Z\n"
        "jitter = 20000\ntime = ts\n";
    auto open = [&](const std::string& keys) {
        auto source = TSyntheticTable::Load(spec + keys, "t").value()->MakeSource(std::vector<int>{0}, std::nullopt, {},
            nullptr);
        source->TrackEventTime("ts", std::numeric_limits<uint64_t>::max());
        return source;
    };
    auto times = [](const TRowSet& rows) {
        return std::span(reinterpret_cast<const int64_t*>(rows.Columns[0].Data), static_cast<size_t>(rows.RowCount));
    };
    const int64_t start = *ParseTimestamp("2026-01-01T00:00:00Z");
    auto source = open("lateness = 5000\n");
    TRowSet rows;
    ASSERT_TRUE(source->Next(rows));
    EXPECT_EQ(rows.Selection, nullptr);
    const int64_t first = std::ranges::max(times(rows));
    bool decreases = false;
    for (int64_t row = 0; row < rows.RowCount; ++row) {
        const int64_t jitter = start + row * 1000 - times(rows)[row];
        ASSERT_TRUE(jitter >= 0 && jitter <= 20000) << row;
        decreases = decreases || (row > 0 && times(rows)[row] < times(rows)[row - 1]);
    }
    EXPECT_TRUE(decreases);
    EXPECT_EQ(source->Watermark(), static_cast<uint64_t>(first - 5000));
    Release(&rows);

    ASSERT_TRUE(source->Next(rows));
    ASSERT_NE(rows.Selection, nullptr);
    uint64_t late = 0;
    for (int64_t row = 0; row < rows.RowCount; ++row) {
        EXPECT_EQ(rows.Selection[row] == 0, times(rows)[row] < first - 5000) << row;
        late += rows.Selection[row] == 0;
    }
    EXPECT_GT(late, 0u);
    EXPECT_EQ(source->DroppedRows().Late, late);
    EXPECT_EQ(source->Watermark(), static_cast<uint64_t>(std::max(first, std::ranges::max(times(rows))) - 5000));
    Release(&rows);
    EXPECT_FALSE(source->Next(rows));

    auto expectError = [&](const std::string& keys, const std::string& expected) {
        auto failing = open(keys);
        try {
            while (failing->Next(rows)) {
                Release(&rows);
            }
            ADD_FAILURE() << "no error, expected: " << expected;
        } catch (const NQumir::TError& error) {
            EXPECT_NE(std::string(error.what()).find(expected), std::string::npos) << error.what();
        }
    };
    expectError("", ", the time of the row before it; event time must not decrease within a partition");
    expectError("lateness = 5000\nlate = fail\n",
        ", the latest time of the earlier batches of the partition less the lateness 5000; late = fail fails the "
        "query on a late row");
}

// Each check of a [synthetic] text fails the load, naming the table and the key at fault.
TEST(SyntheticTable, RefusesABadSpec) {
    const std::string base = "[synthetic]\nrows = 3\nrate = 1\n";
    const std::pair<std::string, std::string> cases[] = {
        {base + "time = ts\nsead = 7\n", "t:5: unknown key 'sead' in [synthetic]"},
        {"[synthetic]\nrate = 1\ntime = ts\n", "t: no value for 'rows' in [synthetic]"},
        {base, "t: [synthetic] invalid value '' for 'time': expected the name of the time column"},
        {base + "time = ts i64\n", "t: [synthetic] invalid value 'ts i64' for 'time'"},
        {base + "time = ts\nstart = 2026-13-01T00:00:00Z\n",
            "t: [synthetic] invalid value '2026-13-01T00:00:00Z' for 'start': invalid input syntax for type timestamp"},
        {base + "time = ts\ncolumns = v f64 0 1\n", "expected '<name> partition' or '<name> i64 <min> <max>'"},
        {base + "time = ts\ncolumns = v i64 1 four\n", "for 'columns': 'four' is not an integer"},
        {base + "time = ts\ncolumns = v i64 2 1\n", "for 'columns': the min is above the max"},
        {base + "time = ts\ncolumns = part partition, ts partition\n", "t: [synthetic] column 'ts' appears twice"},
        {"[synthetic]\nrows = 9223372036854\nrate = 1\nstart = 1970-01-01T00:00:02Z\ntime = ts\n",
            "t: [synthetic] the event time of the last row is past the i64 range"},
        {base + "time = ts\njitter = -1\n", "t:5: [synthetic] invalid value '-1' for 'jitter'"},
        {base + "time = ts\nstart = 1969-12-31T23:59:59Z\njitter = 9223372036854775807\n",
            "t: [synthetic] the event time of the first row less the jitter is before the i64 range"},
        {base + "time = ts\nlateness = 5 ms\n", "t:5: [synthetic] invalid value '5 ms' for 'lateness'"},
        {base + "time = ts\nlate = keep\n",
            "t:5: [synthetic] invalid value 'keep' for 'late': expected one of: drop, fail"},
        {base + "time = ts\ncolumns = k i64 0 9\ndedup_key = k\n",
            "t: 'dedup_key' without 'dedup_ttl' in [synthetic]: set both or neither"},
        {base + "time = ts\ncolumns = k i64 0 9\ndedup_ttl = 5\n",
            "t: 'dedup_ttl' without 'dedup_key' in [synthetic]: set both or neither"},
        {base + "time = ts\ncolumns = k i64 0 9\ndedup_key = k\ndedup_ttl = 0\n",
            "t:7: [synthetic] invalid value '0' for 'dedup_ttl': expected an integer >= 1"},
        {base + "time = ts\ncolumns = k i64 0 9\ndedup_key = user\ndedup_ttl = 5\n",
            "t: 'dedup_key = user' in [synthetic]: the table has no such column"},
    };
    for (const auto& [text, expected] : cases) {
        const auto table = TSyntheticTable::Load(text, "t");
        ASSERT_FALSE(table) << text;
        const std::string error = table.error().what();
        EXPECT_NE(error.find(expected), std::string::npos) << error;
    }
}
