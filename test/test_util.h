#pragma once

#include <qdb/io/rowset.h>
#include <qdb/scheduler/connection.h>

#include <arrow/api.h>
#include <arrow/io/api.h>
#include <gtest/gtest.h>
#include <parquet/arrow/writer.h>

#include <cstdint>
#include <filesystem>
#include <memory>
#include <stdexcept>
#include <string>
#include <system_error>
#include <unistd.h>
#include <vector>

namespace NQdb {

// Whether `row` of `column` is not NULL.
inline bool IsValid(const TColumn& column, int64_t row)
{
    if (!column.Mask) {
        return true;
    }
    const int64_t bit = column.MaskBitOffset + row;
    return ((column.Mask[bit / 8] >> (bit % 8)) & 1) != 0;
}

// What a reader takes from a lane until it has nothing: "r<rows>" for a row set, which it
// releases, and "w<time>" for a watermark.
inline std::vector<std::string> LaneItems(NScheduler::IConnection& connection, size_t lane = 0)
{
    std::vector<std::string> items;
    TRowSet rowSet{};
    NScheduler::TWatermark watermark;
    for (;;) {
        const auto result = connection.Fetch(lane, rowSet, &watermark);
        if (result == NScheduler::EFetchResult::OK) {
            items.push_back("r" + std::to_string(rowSet.RowCount));
            Release(&rowSet);
        } else if (result == NScheduler::EFetchResult::WATERMARK) {
            items.push_back((watermark.Idle() ? "i" : "w") + std::to_string(watermark.Time));
        } else {
            return items;
        }
    }
}

// A two-column i64 batch over the caller's arrays; `cols` owns the columns the batch points to.
inline TRowSet KeyValBatch(int64_t* keys, int64_t* vals, int64_t rows, std::vector<TColumn>& cols)
{
    cols = {TColumn{.Data = reinterpret_cast<char*>(keys)},
            TColumn{.Data = reinterpret_cast<char*>(vals)}};
    return TRowSet{.ColumnCount = 2, .RowCount = rows, .Columns = cols.data(), .RefCount = 1};
}

// Fixture directory, removed with the test.
class TTempDir {
public:
    TTempDir()
    {
        auto pattern = (std::filesystem::temp_directory_path() / "qdb-test-XXXXXX").string();
        std::vector<char> writable(pattern.begin(), pattern.end());
        writable.push_back('\0');
        const char* created = ::mkdtemp(writable.data());
        if (!created) {
            throw std::runtime_error("failed to create temporary directory");
        }
        Path_ = created;
    }

    ~TTempDir()
    {
        std::error_code error;
        std::filesystem::remove_all(Path_, error);
    }

    const std::filesystem::path& Path() const
    {
        return Path_;
    }

private:
    std::filesystem::path Path_;
};

// Writes `batch` as a Parquet file with `rowGroupRows` rows per row group.
inline void WriteParquet(
    const std::string& path,
    std::shared_ptr<arrow::RecordBatch> batch,
    int64_t rowGroupRows = 1024)
{
    auto outfile = arrow::io::FileOutputStream::Open(path).ValueOrDie();
    auto table = arrow::Table::FromRecordBatches({batch}).ValueOrDie();
    auto status = parquet::arrow::WriteTable(
        *table, arrow::default_memory_pool(), outfile, rowGroupRows);
    ASSERT_TRUE(status.ok()) << status.ToString();
}

} // namespace NQdb
