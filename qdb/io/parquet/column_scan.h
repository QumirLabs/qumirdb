#pragma once

#include <qdb/io/rowset.h>
#include <qdb/io/string_codes.h>

#include <arrow/api.h>
#include <arrow/io/interfaces.h>
#include <parquet/file_reader.h>

#include <cstdint>
#include <memory>
#include <optional>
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

// The unit of an INT64 TIMESTAMP column, from its logical or converted type, else nullopt.
std::optional<arrow::TimeUnit::type> TimestampUnitOf(const parquet::ColumnDescriptor& descriptor);

// A TIMESTAMP value of `unit` in microseconds. Raises a TError when it is out of the i64
// range, or when nanoseconds are not a whole number of microseconds.
int64_t TimestampMicros(int64_t value, arrow::TimeUnit::type unit);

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
// - a number, date or boolean comes out as its Arrow type: the page decoder writes an INT32,
//   INT64, FLOAT or DOUBLE of that width straight into the output, a narrower or unsigned integer
//   is converted, and a boolean is packed into bits;
// - a DECIMAL comes out in the storage of its precision (DecimalStorageOf): an INT64 column at i64
//   storage is written straight into the output, INT32 is widened, and (FIXED_LEN_)BYTE_ARRAY is
//   decoded from its big-endian bytes;
// - a TIMESTAMP in milliseconds, microseconds or nanoseconds comes out in microseconds
//   (TimestampMicros), as Arrow's timestamp[us];
// - of a number, date or DECIMAL, a chunk whose data pages are all dictionary-encoded is read as
//   indices into its dictionary, which is decoded once;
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

    // `input` is the file `file` reads: Arrow does not give it back, and the scan opens SNAPPY chunks itself.
    // A column read as Codes with `interned` interns its dictionaries there.
    TParquetColumnScan(
        parquet::ParquetFileReader& file,
        std::shared_ptr<arrow::io::RandomAccessFile> input,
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
    // the rows it keeps; the others hold zero. With `pool`, the values are allocated there.
    TColumnRead Read(int64_t rows, const uint8_t* selection = nullptr, arrow::MemoryPool* pool = nullptr);

    // Whether Read gives a buffer of fixed-width values, which a scan's filter reads in place:
    // those of a number, a date or a decimal.
    bool FixedWidth() const;

    // Passes the next `rows` rows without storing them: a page they cover whole is not decoded.
    void Skip(int64_t rows);

    // Counts the row groups left after the last row: no batch reads them, as they have no rows,
    // and their chunks must yield no values either.
    void Finish();

private:
    // The reader of a row group's chunk and the rows it has yet to yield. A batch reads on into
    // the next row group, so a chunk must yield exactly the rows of its row group, whatever its
    // footer says of its values: more or fewer would shift every row after it.
    struct TChunk {
        std::shared_ptr<parquet::ColumnReader> Reader;
        int RowGroup = 0;
        int64_t RowsLeft = 0;

        // Counts `levels` rows read: once its rows are read, the reader must have no values left.
        void Yielded(int64_t levels);
    };

    // The chunk with rows left: the current row group's or the next one's, which must have values.
    TChunk& Chunk();
    void OpenNextChunk();
    std::shared_ptr<arrow::Array> ReadFixed(int64_t rows, const uint8_t* selection, arrow::MemoryPool* pool);
    std::shared_ptr<arrow::Array> ReadDecimals(int64_t rows, const uint8_t* selection, arrow::MemoryPool* pool);
    std::shared_ptr<arrow::Array> ReadStrings(int64_t rows, arrow::MemoryPool* pool);
    // The codes of the rows into one dictionary, NULL rows code 0. A row group whose data
    // pages are all dictionary-encoded gives the codes of its chunk's dictionary; any other
    // gives its values a batch dictionary of their own. Rows of several row groups take a
    // dictionary that joins theirs.
    TColumnRead ReadCodes(int64_t rows, arrow::MemoryPool* pool);

    parquet::ParquetFileReader& File_;
    const std::shared_ptr<arrow::io::RandomAccessFile> Input_;
    const int Column_;
    const std::vector<int> RowGroups_;
    size_t NextRowGroup_ = 0;
    arrow::MemoryPool* MemoryPool_;
    const parquet::ColumnDescriptor* Descriptor_;
    std::shared_ptr<arrow::DataType> Type_;
    // The unit of a TIMESTAMP column, whose values Read converts to microseconds.
    arrow::TimeUnit::type TimestampUnit_ = arrow::TimeUnit::MICRO;
    const EStrings Strings_;
    const std::shared_ptr<TStringCodes> Interned_;
    TChunk Chunk_;
    // The copy of the dictionary of the current row group's chunk, once read.
    std::shared_ptr<const TScanDictionary> ChunkDictionary_;
    // The entries of that dictionary in the storage of a number, date or decimal, once read.
    std::shared_ptr<arrow::Buffer> DecodedDictionary_;
};

} // namespace NQdb
