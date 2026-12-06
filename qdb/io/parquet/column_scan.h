#pragma once

#include <arrow/api.h>
#include <parquet/file_reader.h>

#include <memory>
#include <vector>

namespace NQdb {

// Reads one flat column of a scan with the Parquet column reader instead of Arrow's FileReader,
// whose builders convert and append the values one by one. The values are taken from where the
// page decoder points, in the page or its dictionary, without an Arrow builder between:
// - a DECIMAL comes out in the storage of its precision (DecimalStorageOf): an INT64 column at i64
//   storage is written straight into the output, INT32 is widened, and (FIXED_LEN_)BYTE_ARRAY is
//   decoded from its big-endian bytes;
// - a string (BYTE_ARRAY) is copied into the offsets and data of its Arrow type, STRING or LARGE_STRING.
class TParquetColumnScan {
public:
    TParquetColumnScan(
        parquet::ParquetFileReader& file,
        int column,
        const std::shared_ptr<arrow::DataType>& fieldType,
        std::vector<int> rowGroups,
        arrow::MemoryPool* memoryPool);
    ~TParquetColumnScan();

    // Whether the scan reads this column, the leaf of a top-level field of Arrow type `fieldType`.
    static bool Supports(const parquet::ColumnDescriptor& descriptor, const arrow::DataType& fieldType);

    // The Arrow type of the arrays Read returns: Decimal64 or Decimal128 by storage, or the string type.
    const std::shared_ptr<arrow::DataType>& Type() const;

    // The next `rows` values of the column, continuing across row groups. A STRING read of more
    // than 2 GiB comes as LARGE_STRING, where Arrow would split the batch.
    std::shared_ptr<arrow::Array> Read(int64_t rows);

private:
    // The column reader of the current row group with values left.
    parquet::ColumnReader& Reader();
    std::shared_ptr<arrow::Array> ReadDecimals(int64_t rows);
    std::shared_ptr<arrow::Array> ReadStrings(int64_t rows);

    parquet::ParquetFileReader& File_;
    const int Column_;
    const std::vector<int> RowGroups_;
    size_t NextRowGroup_ = 0;
    arrow::MemoryPool* MemoryPool_;
    const parquet::ColumnDescriptor* Descriptor_;
    std::shared_ptr<arrow::DataType> Type_;
    // The reader of the current row group.
    std::shared_ptr<parquet::ColumnReader> Reader_;
};

} // namespace NQdb
