#pragma once

#include <qdb/io/io.h>
#include <qdb/io/string_codes.h>

#include <arrow/api.h>
#include <parquet/file_reader.h>

#include <cstdint>
#include <memory>
#include <span>
#include <vector>

namespace NQdb {

// The entries of a string dictionary and the TStringDictionary handle over them. Sealed
// once, then shared by the batches whose codes index it.
struct TScanDictionary {
    std::vector<int64_t> Offsets{0};
    std::vector<uint8_t> Data;
    // A qdb_string_hash_bytes and a TStringCodes code per entry of an interned column, or none.
    std::vector<uint64_t> Hashes;
    std::vector<int32_t> Codes;
    TStringDictionary Handle{};

    TScanDictionary() = default;
    TScanDictionary(const TScanDictionary&) = delete;
    TScanDictionary& operator=(const TScanDictionary&) = delete;

    int64_t Size() const;
    void Append(const uint8_t* data, int64_t size);
    // Hashes the entries and takes their codes from `codes`.
    void Intern(TStringCodes& codes);
    // Points Handle at the entries, of which there is at least one: code 0 of a NULL row.
    void Seal();
};

// The copy of a Parquet column chunk's dictionary, interned in `codes` when given.
std::shared_ptr<const TScanDictionary> CopyChunkDictionary(
    std::span<const parquet::ByteArray> entries, TStringCodes* codes);

// What a Read returns: the values, or the codes and the one dictionary they index.
struct TColumnRead {
    std::shared_ptr<arrow::Array> Values;
    std::shared_ptr<const TScanDictionary> Dictionary;
};

// Reads one flat column of a scan with the Parquet column reader instead of Arrow's FileReader,
// whose builders convert and append the values one by one. The values are taken from where the
// page decoder points, in the page or its dictionary, without an Arrow builder between:
// - a number, date or boolean comes out as its Arrow type: a narrower or unsigned integer is
//   converted, and a boolean is packed into bits;
// - a DECIMAL comes out in the storage of its precision (DecimalStorageOf): INT32 is widened, and
//   (FIXED_LEN_)BYTE_ARRAY is decoded from its big-endian bytes;
// - of a number, date or DECIMAL, a chunk whose pages are all dictionary-encoded is read as
//   indices into its dictionary, decoded once; the page decoder writes the values of other
//   pages straight into the output when they have its width (INT32, INT64, FLOAT or DOUBLE);
// - a string (BYTE_ARRAY) is copied into the offsets and data of its Arrow type, STRING or LARGE_STRING;
// - or, for a dictionary string column, a string comes as its int32 code (see ReadCodes).
class TParquetColumnScan {
public:
    // How a string column is read.
    enum class EStrings {
        Values,
        // Codes into a dictionary.
        Codes,
    };

    // A column read as Codes with `interned` interns its dictionaries there.
    TParquetColumnScan(
        parquet::ParquetFileReader& file,
        int column,
        const std::shared_ptr<arrow::DataType>& fieldType,
        std::vector<int> rowGroups,
        arrow::MemoryPool* memoryPool,
        EStrings strings = EStrings::Values,
        std::shared_ptr<TStringCodes> interned = nullptr);
    ~TParquetColumnScan();

    // Whether the scan reads this column, the leaf of a top-level field of Arrow type `fieldType`.
    static bool Supports(const parquet::ColumnDescriptor& descriptor, const arrow::DataType& fieldType);

    // The Arrow type of the arrays Read returns: the field's, Decimal64 or Decimal128 by storage
    // for a decimal, or int32 codes.
    const std::shared_ptr<arrow::DataType>& Type() const;

    // The next `rows` values of the column, continuing across row groups. A STRING read of more
    // than 2 GiB comes as LARGE_STRING, where Arrow would split the batch. With `selection`, a
    // nonzero byte per row, a number, date or decimal from a dictionary page is stored only for
    // the rows it keeps; the others hold zero.
    TColumnRead Read(int64_t rows, const uint8_t* selection = nullptr);

    // Whether the next `rows` values can be read in windows: those of a number, a date or a
    // decimal, which are decoded into a buffer of the batch window after window.
    bool Windowed() const;
    void Begin(int64_t rows);
    // Decodes the next `rows` rows of the batch: the column of those rows. `selection` as in Read.
    TColumn Window(int64_t rows, const uint8_t* selection = nullptr);
    // The batch, once the windows cover it.
    TColumnRead Finish();

    // Passes the next `rows` rows without storing them: a page they cover whole is not decoded.
    void Skip(int64_t rows);

private:
    // The column reader of the current row group with values left.
    parquet::ColumnReader& Reader();
    std::shared_ptr<arrow::Array> ReadBooleans(int64_t rows);
    std::shared_ptr<arrow::Array> ReadStrings(int64_t rows);
    // The codes of rows of one row group into one dictionary, NULL rows code 0. A row group
    // whose data pages are all dictionary-encoded gives the codes of its chunk's dictionary;
    // any other gives its values a batch dictionary of their own.
    TColumnRead ReadCodes(int64_t rows);

    // The batch that Begin starts.
    struct TBatch {
        int64_t Rows = 0;
        int64_t Start = 0;
        std::shared_ptr<arrow::Buffer> Values;
        std::shared_ptr<arrow::Buffer> Nulls;
        int64_t NullCount = 0;
    };
    TBatch Batch_;

    parquet::ParquetFileReader& File_;
    const int Column_;
    const std::vector<int> RowGroups_;
    size_t NextRowGroup_ = 0;
    arrow::MemoryPool* MemoryPool_;
    const parquet::ColumnDescriptor* Descriptor_;
    std::shared_ptr<arrow::DataType> Type_;
    const EStrings Strings_;
    const std::shared_ptr<TStringCodes> Interned_;
    // The reader of the current row group.
    std::shared_ptr<parquet::ColumnReader> Reader_;
    // The copy of the dictionary of the current row group's chunk, once read.
    std::shared_ptr<const TScanDictionary> ChunkDictionary_;
    // The entries of that dictionary in the storage of a number, date or decimal, once read.
    std::shared_ptr<arrow::Buffer> DecodedDictionary_;
};

} // namespace NQdb
