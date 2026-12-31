#include <qdb/io/parquet/column_scan.h>
#include <qdb/modules/qumirdb_runtime.h>
#include <qdb/plan/types/decimal.h>

#include <qumir/error.h>

#include <parquet/column_page.h>
#include <parquet/column_reader.h>
#include <parquet/exception.h>
#include <parquet/schema.h>

#include <algorithm>
#include <bit>
#include <cstring>
#include <limits>
#include <stdexcept>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>

// The rows of a chunk that has NULLs, qdb/kernel/parquet/nulls.oz. `width` is the size of a value.
extern "C" {
int64_t qdb_parquet_write_mask(
    uint8_t* mask, int64_t row, const int16_t* defLevels, int64_t levels, int64_t maxDef);
void qdb_parquet_spread(
    void* values, int64_t width, int64_t valuesRead, const int16_t* defLevels, int64_t levels, int64_t maxDef);
void qdb_parquet_store_indexed(
    const void* entries,
    int64_t width,
    const int32_t* indices,
    const int16_t* defLevels,
    int64_t levels,
    int64_t maxDef,
    const uint8_t* selection,
    void* out);
// SNAPPY pages, qdb/kernel/parquet/snappy.oz. The first gives the uncompressed length of a block, the second
// writes the `outSize` bytes of a page: its `levels` bytes as they are, then those of its block. Both give -1
// for a corrupt block.
int64_t qdb_parquet_snappy_length(const uint8_t* block, int64_t size);
int64_t qdb_parquet_snappy_page(const uint8_t* page, int64_t size, int64_t levels, uint8_t* out, int64_t outSize);
}

namespace NQdb {

namespace {

// The decode of a value stored as it is read: ReadRows then lets the page decoder write it
// straight into the output when the storage is the value's own type.
struct TAsRead {
    auto operator()(auto value) const {
        return value;
    }
};

// Values per ReadBatch: the levels and raw values of a chunk stay in cache until stored.
constexpr int64_t ChunkRows = 4096;

// Up to this size a string buffer is taken at once for all its rows, by the length of the first ones, as
// a hash shuffle output is up to its byte target. One huge string can put that estimate off by any factor,
// and a kept batch keeps the room, so a larger buffer grows by doubling.
constexpr int64_t StringBufferTargetBytes = 32 << 20;

// Big-endian two's complement bytes, sign-extended.
template <typename TInt, typename TUInt>
TInt BigEndianUnscaled(const uint8_t* bytes, int32_t length) {
    TUInt value = length > 0 && (bytes[0] & 0x80)
        ? ~TUInt{0}
        : TUInt{0};
    for (int32_t i = 0; i < length; ++i) {
        value = (value << 8) | bytes[i];
    }
    return static_cast<TInt>(value);
}

// The same for a length known at compile time: whole loads and a byte swap.
template <int Length>
auto BigEndianUnscaled(const uint8_t* bytes) {
    if constexpr (Length <= 8) {
        uint64_t raw = 0;
        std::memcpy(&raw, bytes, Length);
        return static_cast<int64_t>(std::byteswap(raw)) >> (64 - 8 * Length);
    } else {
        uint64_t low;
        std::memcpy(&low, bytes + Length - 8, sizeof(low));
        const auto high = static_cast<unsigned __int128>(BigEndianUnscaled<Length - 8>(bytes));
        return static_cast<__int128>(high << 64 | std::byteswap(low));
    }
}

// Calls `func` with std::integral_constant<int, length> for a FIXED_LEN_BYTE_ARRAY length.
// ReadRows is instantiated per length (32 instantiations) so that a value takes whole
// loads and a byte swap, not a loop over its bytes.
template <int Length = 1, typename TFunc>
void WithLength(int length, TFunc&& func) {
    if constexpr (Length > 16) {
        throw NQumir::TError("parquet decimal scan: unsupported FIXED_LEN_BYTE_ARRAY length");
    } else if (length == Length) {
        func(std::integral_constant<int, Length>{});
    } else {
        WithLength<Length + 1>(length, std::forward<TFunc>(func));
    }
}

std::shared_ptr<arrow::Buffer> Allocate(int64_t bytes, arrow::MemoryPool* memoryPool) {
    auto allocated = arrow::AllocateBuffer(bytes, memoryPool);
    if (!allocated.ok()) {
        throw std::runtime_error(allocated.status().ToString());
    }
    return std::move(*allocated);
}

std::shared_ptr<arrow::ResizableBuffer> AllocateResizable(int64_t bytes, arrow::MemoryPool* memoryPool) {
    auto allocated = arrow::AllocateResizableBuffer(bytes, memoryPool);
    if (!allocated.ok()) {
        throw std::runtime_error(allocated.status().ToString());
    }
    return std::move(*allocated);
}

// The pages of a SNAPPY chunk decompressed by snappy.oz. `stored` reads the chunk as if it were not compressed:
// Arrow checks the pages and gives them as they are in the file.
class TSnappyPages : public parquet::PageReader {
public:
    TSnappyPages(std::unique_ptr<parquet::PageReader> stored, arrow::MemoryPool* memoryPool)
        : Stored_(std::move(stored))
        , Buffer_(AllocateResizable(0, memoryPool))
    {}

    std::shared_ptr<parquet::Page> NextPage() override {
        Stored_->set_data_page_filter(data_page_filter_);
        auto page = Stored_->NextPage();
        if (!page) {
            return nullptr;
        }
        if (page->type() == parquet::PageType::DICTIONARY_PAGE) {
            const auto& dictionary = static_cast<const parquet::DictionaryPage&>(*page);
            // Arrow does not keep the uncompressed size from the header of this page, so nothing compares it
            // with the block.
            const int64_t size = qdb_parquet_snappy_length(page->data(), page->size());
            return std::make_shared<parquet::DictionaryPage>(
                Decompress(*page, 0, size), dictionary.num_values(), dictionary.encoding(), dictionary.is_sorted());
        }
        if (page->type() == parquet::PageType::DATA_PAGE) {
            const auto& data = static_cast<const parquet::DataPageV1&>(*page);
            return std::make_shared<parquet::DataPageV1>(
                Decompress(*page, 0, data.uncompressed_size()), data.num_values(), data.encoding(),
                data.definition_level_encoding(), data.repetition_level_encoding(), data.uncompressed_size());
        }
        const auto& data = static_cast<const parquet::DataPageV2&>(*page);
        if (!data.is_compressed()) {
            return page;
        }
        const int64_t levels = data.definition_levels_byte_length() + data.repetition_levels_byte_length();
        return std::make_shared<parquet::DataPageV2>(
            Decompress(*page, levels, data.uncompressed_size()), data.num_values(), data.num_nulls(), data.num_rows(),
            data.encoding(), data.definition_levels_byte_length(), data.repetition_levels_byte_length(),
            data.uncompressed_size());
    }

    void set_max_page_header_size(uint32_t size) override {
        Stored_->set_max_page_header_size(size);
    }

private:
    // The page's `size` bytes: its `levels` bytes as they are, then the block after them. The next page
    // overwrites them, as in Arrow's reader.
    std::shared_ptr<arrow::Buffer> Decompress(const parquet::Page& page, int64_t levels, int64_t size) {
        if (size >= 0) {
            PARQUET_THROW_NOT_OK(Buffer_->Resize(size, /*shrink_to_fit=*/false));
            size = qdb_parquet_snappy_page(page.data(), page.size(), levels, Buffer_->mutable_data(), size);
        }
        if (size < 0) {
            throw parquet::ParquetException("corrupt SNAPPY page");
        }
        return Buffer_;
    }

    std::unique_ptr<parquet::PageReader> Stored_;
    std::shared_ptr<arrow::ResizableBuffer> Buffer_;
};

// A row group whose SNAPPY pages qdb decompresses, and without its empty data pages. Those are valid, but Arrow
// before 28 takes one for the end of the chunk: HasNext() is false at a page without values (apache/arrow#54533).
class TRowGroupPages : public parquet::RowGroupReader::Contents {
public:
    TRowGroupPages(
        parquet::ParquetFileReader& file,
        std::shared_ptr<arrow::io::RandomAccessFile> input,
        int index,
        arrow::MemoryPool* memoryPool)
        : File_(file)
        , Input_(std::move(input))
        , Index_(index)
        , RowGroup_(file.RowGroup(index))
        , Properties_(memoryPool)
    {}

    std::unique_ptr<parquet::PageReader> GetColumnPageReader(int column) override {
        const auto chunk = metadata()->ColumnChunk(column);
        // An encrypted chunk is left to Arrow, and so is one without bytes, which has no range to read.
        const bool snappy = chunk->compression() == arrow::Compression::SNAPPY &&
            !chunk->crypto_metadata() && chunk->total_compressed_size() > 0;
        auto pages = snappy
            ? SnappyPages(column, chunk->num_values())
            : RowGroup_->GetColumnPageReader(column);
        pages->set_data_page_filter([](const parquet::DataPageStats& page) {
            return page.num_values == 0;
        });
        return pages;
    }

    const parquet::RowGroupMetaData* metadata() const override {
        return RowGroup_->metadata();
    }

    const parquet::ReaderProperties* properties() const override {
        return &Properties_;
    }

private:
    std::unique_ptr<parquet::PageReader> SnappyPages(int column, int64_t values) {
        const auto file = File_.metadata();
        // One chunk is one range.
        PARQUET_ASSIGN_OR_THROW(const auto ranges, File_.GetReadRanges({Index_}, {column}));
        // Arrow before 3.0 marked its compressed v2 pages as not compressed.
        const bool alwaysCompressed = file->writer_version().VersionLt(
            parquet::ApplicationVersion::PARQUET_CPP_10353_FIXED_VERSION());
        auto stored = parquet::PageReader::Open(
            Properties_.GetStream(Input_, ranges[0].offset, ranges[0].length), values,
            arrow::Compression::UNCOMPRESSED, Properties_, *file->schema()->Column(column), alwaysCompressed);
        return std::make_unique<TSnappyPages>(std::move(stored), Properties_.memory_pool());
    }

    parquet::ParquetFileReader& File_;
    std::shared_ptr<arrow::io::RandomAccessFile> Input_;
    const int Index_;
    std::shared_ptr<parquet::RowGroupReader> RowGroup_;
    parquet::ReaderProperties Properties_;
};

// The validity bitmap of one Read, allocated at its first NULL.
struct TNulls {
    // Returns how many of the rows have a value.
    int64_t Mark(int64_t row, const int16_t* defLevels, int16_t maxDef, int64_t levels) {
        if (!Bitmap) {
            Bitmap = Allocate(arrow::bit_util::BytesForBits(Rows), MemoryPool);
            std::memset(Bitmap->mutable_data(), 0xff, Bitmap->size());
        }
        const int64_t valid = qdb_parquet_write_mask(Bitmap->mutable_data(), row, defLevels, levels, maxDef);
        Count += levels - valid;
        return valid;
    }

    const int64_t Rows;
    arrow::MemoryPool* const MemoryPool;
    std::shared_ptr<arrow::Buffer> Bitmap;
    int64_t Count = 0;
};

// Reads `rows` values in chunks of at most one page and ChunkRows rows, and marks their NULLs.
// `reader` returns the chunk of the current row group with rows left;
// `read(reader, row, batch, defLevels, valuesRead)` reads at most `batch` rows of the chunk
// starting at `row` and returns their levels; `store(row, levels, valuesRead, defLevels)`
// takes the chunk: `valuesRead` dense values for `levels` rows.
template <typename TReader, typename TRead, typename TStore>
void ReadChunks(
    int64_t rows,
    int16_t maxDef,
    TReader&& reader,
    TRead&& read,
    TNulls& nulls,
    TStore&& store)
{
    std::vector<int16_t> defLevels(maxDef > 0 ? ChunkRows : 0);
    for (int64_t row = 0; row < rows;) {
        auto& chunk = reader();
        int64_t valuesRead = 0;
        const int64_t levels = read(
            *chunk.Reader,
            row,
            std::min({rows - row, ChunkRows, chunk.RowsLeft}),
            maxDef > 0 ? defLevels.data() : nullptr,
            &valuesRead);
        chunk.Yielded(levels);
        if (valuesRead != levels) {
            const int64_t valid = nulls.Mark(row, defLevels.data(), maxDef, levels);
            // Arrow returns the values a corrupt page has, even when its definition levels promise more.
            if (valuesRead != valid) {
                throw parquet::ParquetException("row group ", chunk.RowGroup, " has fewer values of column '",
                    chunk.Reader->descr()->name(), "' than its definition levels promise");
            }
        }
        store(row, levels, valuesRead, defLevels.data());
        row += levels;
    }
}

// The read of ReadChunks that decodes the values of the chunk starting at `row` to `valuesAt(row)`.
template <typename TDType, typename TValuesAt>
auto ReadValuesTo(TValuesAt& valuesAt) {
    return [&valuesAt](
        parquet::ColumnReader& reader, int64_t row, int64_t batch, int16_t* defLevels, int64_t* valuesRead)
    {
        return static_cast<parquet::TypedColumnReader<TDType>&>(reader).ReadBatch(
            batch, defLevels, nullptr, valuesAt(row), valuesRead);
    };
}

std::string_view Entry(const TScanDictionary& dictionary, int64_t index) {
    const auto begin = dictionary.Offsets[index];
    return {reinterpret_cast<const char*>(dictionary.Data.data()) + begin,
        static_cast<size_t>(dictionary.Offsets[index + 1] - begin)};
}

std::vector<uint64_t> HashEntries(const TScanDictionary& dictionary) {
    std::vector<uint64_t> hashes(static_cast<size_t>(dictionary.Size()));
    for (size_t i = 0; i < hashes.size(); ++i) {
        const auto entry = Entry(dictionary, static_cast<int64_t>(i));
        hashes[i] = static_cast<uint64_t>(qdb_string_hash_bytes(
            reinterpret_cast<const uint8_t*>(entry.data()), static_cast<int64_t>(entry.size())));
    }
    return hashes;
}

// The read of ReadChunks for a chunk whose data pages are all dictionary-encoded: the indices of
// its values into `indices`, and its dictionary into `dictionary`. Arrow does not check the
// indices against the dictionary, and a corrupt file can index past it.
template <typename TDType>
int64_t ReadIndices(
    parquet::ColumnReader& column,
    int64_t batch,
    int16_t* defLevels,
    int32_t* indices,
    int64_t* valuesRead,
    std::span<const typename TDType::c_type>& dictionary)
{
    const typename TDType::c_type* entries = nullptr;
    int32_t size = 0;
    const int64_t levels = static_cast<parquet::TypedColumnReader<TDType>&>(column).ReadBatchWithDictionary(
        batch, defLevels, nullptr, indices, valuesRead, &entries, &size);
    // An OR of compares, not an unsigned max: baseline x86-64 lacks that max (SSE4.1), and its
    // emulation takes several instructions a vector, chained through the running maximum.
    const auto limit = static_cast<uint32_t>(size);
    uint32_t outside = 0;
    for (int64_t i = 0; i < *valuesRead; ++i) {
        outside |= static_cast<uint32_t>(indices[i]) >= limit;
    }
    if (outside) {
        throw parquet::ParquetException("a dictionary index of column '", column.descr()->name(), "' is out of range");
    }
    dictionary = {entries, static_cast<size_t>(size)};
    return levels;
}

// Where ReadRows takes a chunk whose data pages are all dictionary-encoded: `Entries` holds a zero
// and then the dictionary in the storage of the output, decoded at the chunk's first read and reset
// with the chunk. Only the rows `Selection` keeps, when given, are stored; the others hold zero.
struct TDictionaryRows {
    std::shared_ptr<arrow::Buffer>& Entries;
    arrow::MemoryPool* MemoryPool;
    const uint8_t* Selection = nullptr;
};

// Stores the values of `levels` rows from the dictionary indices of the rows: the dense
// indices of the `valuesRead` rows that are not NULL. A NULL row, or one the selection drops,
// takes the zero at entries[-1]: its own entry may not be in a cache.
template <typename TStorage>
void StoreIndexed(
    const TStorage* entries,
    const int32_t* indices,
    int64_t valuesRead,
    int64_t levels,
    const int16_t* defLevels,
    int16_t maxDef,
    const uint8_t* selection,
    TStorage* target)
{
    if (valuesRead != levels) {
        qdb_parquet_store_indexed(
            entries, sizeof(TStorage), indices, defLevels, levels, maxDef, selection, target);
    } else if (selection) {
        for (int64_t i = 0; i < levels; ++i) {
            target[i] = entries[indices[i] | -static_cast<int32_t>(selection[i] == 0)];
        }
    } else {
        for (int64_t i = 0; i < levels; ++i) {
            target[i] = entries[indices[i]];
        }
    }
}

// Reads `rows` values into `out`, decoding each raw value with `decode`; a NULL row stores zero.
// A chunk whose data pages are all dictionary-encoded is read as indices into `dictionary`.
template <typename TDType, typename TStorage, typename TReader, typename TDecode>
void ReadRows(
    int64_t rows,
    int16_t maxDef,
    TReader&& reader,
    TDecode decode,
    TStorage* out,
    TNulls& nulls,
    const TDictionaryRows& dictionary)
{
    using TValue = typename TDType::c_type;
    // INT64 at i64 storage: the page decoder writes straight into the output.
    constexpr bool direct = std::is_same_v<TValue, TStorage> && std::is_same_v<TDecode, TAsRead>;
    std::vector<TValue> chunk(direct ? 0 : ChunkRows);
    std::vector<int32_t> indices;
    bool indexed = false;
    auto valuesAt = [&](int64_t row) -> TValue* {
        if constexpr (direct) {
            return out + row;
        } else {
            return chunk.data();
        }
    };
    auto readValues = ReadValuesTo<TDType>(valuesAt);
    auto read = [&](parquet::ColumnReader& column, int64_t row, int64_t batch, int16_t* defLevels,
        int64_t* valuesRead) -> int64_t
    {
        indexed = column.GetExposedEncoding() == parquet::ExposedEncoding::DICTIONARY;
        if (!indexed) {
            return readValues(column, row, batch, defLevels, valuesRead);
        }
        indices.resize(ChunkRows);
        std::span<const TValue> entries;
        const int64_t levels = ReadIndices<TDType>(column, batch, defLevels, indices.data(), valuesRead, entries);
        if (!dictionary.Entries) {
            const auto count = static_cast<int64_t>(entries.size()) + 1;
            dictionary.Entries = Allocate(count * static_cast<int64_t>(sizeof(TStorage)), dictionary.MemoryPool);
            auto* decoded = reinterpret_cast<TStorage*>(dictionary.Entries->mutable_data());
            decoded[0] = TStorage{0};
            for (size_t i = 0; i < entries.size(); ++i) {
                decoded[i + 1] = static_cast<TStorage>(decode(entries[i]));
            }
        }
        return levels;
    };
    ReadChunks(rows, maxDef, reader, read, nulls,
        [&](int64_t row, int64_t levels, int64_t valuesRead, const int16_t* defLevels) {
            TStorage* target = out + row;
            if (indexed) {
                StoreIndexed(reinterpret_cast<const TStorage*>(dictionary.Entries->data()) + 1,
                    indices.data(), valuesRead, levels, defLevels, maxDef,
                    dictionary.Selection ? dictionary.Selection + row : nullptr, target);
                return;
            }
            if constexpr (!direct) {
                for (int64_t i = 0; i < valuesRead; ++i) {
                    target[i] = static_cast<TStorage>(decode(chunk[i]));
                }
            }
            if (valuesRead != levels) {
                qdb_parquet_spread(target, sizeof(TStorage), valuesRead, defLevels, levels, maxDef);
            }
        });
}

// Copies a value of up to 16 bytes with fixed-size loads inside it: a memcpy of its length would
// be a libc call per value, which costs more than the copy of a few bytes.
void CopyValue(uint8_t* to, const parquet::ByteArray& value) {
    const uint8_t* from = value.ptr;
    const uint32_t length = value.len;
    auto copy = [&]<typename TWord>(TWord) {
        TWord head;
        TWord tail;
        std::memcpy(&head, from, sizeof(TWord));
        std::memcpy(&tail, from + length - sizeof(TWord), sizeof(TWord));
        std::memcpy(to, &head, sizeof(TWord));
        std::memcpy(to + length - sizeof(TWord), &tail, sizeof(TWord));
    };
    if (length > 16) {
        std::memcpy(to, from, length);
    } else if (length >= 8) {
        copy(uint64_t{});
    } else if (length >= 4) {
        copy(uint32_t{});
    } else if (length > 0) {
        to[0] = from[0];
        to[length / 2] = from[length / 2];
        to[length - 1] = from[length - 1];
    }
}

// Stores the strings of a chunk of `levels` rows after offsets[0], the end of the rows before; a
// NULL row is empty. The chunk's bytes are reserved before, so a value is one copy and one store:
// Arrow's builder checks and reserves the room of every value.
template <typename TOffset>
void StoreStrings(
    const parquet::ByteArray* values,
    int64_t valuesRead,
    const int16_t* defLevels,
    int16_t maxDef,
    int64_t levels,
    TOffset* offsets,
    uint8_t* data)
{
    TOffset end = offsets[0];
    if (valuesRead == levels) {
        for (int64_t i = 0; i < levels; ++i) {
            CopyValue(data + end, values[i]);
            end += static_cast<TOffset>(values[i].len);
            offsets[i + 1] = end;
        }
        return;
    }
    for (int64_t i = 0; i < levels; ++i) {
        if (defLevels[i] == maxDef) {
            CopyValue(data + end, *values);
            end += static_cast<TOffset>(values->len);
            ++values;
        }
        offsets[i + 1] = end;
    }
}

TDecimalSpec DecimalSpecOf(const parquet::ColumnDescriptor& descriptor) {
    return {.Precision = descriptor.type_precision(), .Scale = descriptor.type_scale()};
}

bool IsStringType(const arrow::DataType& type) {
    return type.id() == arrow::Type::STRING || type.id() == arrow::Type::LARGE_STRING;
}

// Whether a column of `physical` type reads as the fixed-width Arrow type `type`, as Arrow
// converts it: an INT32 also holds the narrower integers and the dates.
bool ReadsFixed(parquet::Type::type physical, const arrow::DataType& type) {
    switch (type.id()) {
        case arrow::Type::INT8:
        case arrow::Type::INT16:
        case arrow::Type::INT32:
        case arrow::Type::UINT8:
        case arrow::Type::UINT16:
        case arrow::Type::UINT32:
        case arrow::Type::DATE32:
            return physical == parquet::Type::INT32;
        case arrow::Type::INT64:
        case arrow::Type::UINT64:
            return physical == parquet::Type::INT64;
        case arrow::Type::FLOAT:
            return physical == parquet::Type::FLOAT;
        case arrow::Type::DOUBLE:
            return physical == parquet::Type::DOUBLE;
        case arrow::Type::BOOL:
            return physical == parquet::Type::BOOLEAN;
        default:
            return false;
    }
}

} // namespace

std::optional<arrow::TimeUnit::type> TimestampUnitOf(const parquet::ColumnDescriptor& descriptor) {
    if (descriptor.physical_type() != parquet::Type::INT64) {
        return std::nullopt;
    }
    const auto& logical = descriptor.logical_type();
    if (logical && logical->is_timestamp()) {
        switch (static_cast<const parquet::TimestampLogicalType&>(*logical).time_unit()) {
            case parquet::LogicalType::TimeUnit::MILLIS:
                return arrow::TimeUnit::MILLI;
            case parquet::LogicalType::TimeUnit::MICROS:
                return arrow::TimeUnit::MICRO;
            case parquet::LogicalType::TimeUnit::NANOS:
                return arrow::TimeUnit::NANO;
            default:
                return std::nullopt;
        }
    }
    switch (descriptor.converted_type()) {
        case parquet::ConvertedType::TIMESTAMP_MILLIS:
            return arrow::TimeUnit::MILLI;
        case parquet::ConvertedType::TIMESTAMP_MICROS:
            return arrow::TimeUnit::MICRO;
        default:
            return std::nullopt;
    }
}

int64_t TimestampMicros(int64_t value, arrow::TimeUnit::type unit) {
    if (unit == arrow::TimeUnit::NANO) {
        if (value % 1'000 != 0) {
            throw NQumir::TError("parquet TIMESTAMP value " + std::to_string(value)
                + " ns is not a whole number of microseconds");
        }
        return value / 1'000;
    }
    int64_t micros = value;
    if (unit == arrow::TimeUnit::MILLI && __builtin_mul_overflow(value, int64_t{1'000}, &micros)) {
        throw NQumir::TError("parquet TIMESTAMP value " + std::to_string(value) + " ms is out of range");
    }
    return micros;
}

int64_t TScanDictionary::Size() const {
    return static_cast<int64_t>(Offsets.size()) - 1;
}

void TScanDictionary::Append(const uint8_t* data, int64_t size) {
    Data.insert(Data.end(), data, data + size);
    Offsets.push_back(static_cast<int64_t>(Data.size()));
}

void TScanDictionary::Intern(TStringCodes& codes) {
    Hashes = HashEntries(*this);
    Codes = codes.Intern(Offsets.data(), Data.data(), Hashes.data(), Size());
}

void TScanDictionary::Seal() {
    Handle = {
        .Size = Size(),
        .Offsets = Offsets.data(),
        .Data = Data.data(),
        .Hashes = Hashes.empty() ? nullptr : Hashes.data(),
        .Codes = Codes.empty() ? nullptr : Codes.data(),
    };
}

std::shared_ptr<const TScanDictionary> CopyChunkDictionary(
    std::span<const parquet::ByteArray> entries, TStringCodes* codes)
{
    auto dictionary = std::make_shared<TScanDictionary>();
    int64_t bytes = 0;
    for (const auto& entry : entries) {
        bytes += entry.len;
    }
    dictionary->Data.reserve(static_cast<size_t>(bytes));
    dictionary->Offsets.reserve(entries.size() + 1);
    for (const auto& entry : entries) {
        dictionary->Append(entry.ptr, entry.len);
    }
    if (entries.empty()) {
        dictionary->Append(nullptr, 0);
    }
    if (codes) {
        dictionary->Intern(*codes);
    }
    dictionary->Seal();
    return dictionary;
}

TParquetColumnScan::TParquetColumnScan(
    parquet::ParquetFileReader& file,
    std::shared_ptr<arrow::io::RandomAccessFile> input,
    int column,
    const std::shared_ptr<arrow::DataType>& fieldType,
    std::vector<int> rowGroups,
    arrow::MemoryPool* memoryPool,
    EStrings strings,
    std::shared_ptr<TStringCodes> interned)
    : File_(file)
    , Input_(std::move(input))
    , Column_(column)
    , RowGroups_(std::move(rowGroups))
    , MemoryPool_(memoryPool)
    , Descriptor_(File_.metadata()->schema()->Column(Column_))
    , Type_(fieldType)
    , Strings_(strings)
    , Interned_(std::move(interned))
{
    if (Strings_ != EStrings::Values) {
        if (!IsStringType(*Type_)) {
            throw std::logic_error("parquet column scan: dictionary codes of a column that is not a string");
        }
        Type_ = arrow::int32();
    }
    if (Type_->id() == arrow::Type::TIMESTAMP) {
        TimestampUnit_ = *TimestampUnitOf(*Descriptor_);
        Type_ = arrow::timestamp(arrow::TimeUnit::MICRO);
    }
    if (Type_->id() == arrow::Type::DECIMAL128) {
        const auto spec = DecimalSpecOf(*Descriptor_);
        Type_ = DecimalStorageOf(spec) == EDecimalStorage::I64
            ? arrow::decimal64(spec.Precision, spec.Scale)
            : arrow::decimal128(spec.Precision, spec.Scale);
    }
}

TParquetColumnScan::~TParquetColumnScan() = default;

bool TParquetColumnScan::Supports(const parquet::ColumnDescriptor& descriptor, const arrow::DataType& fieldType) {
    if (descriptor.max_repetition_level() != 0) {
        return false;
    }
    switch (fieldType.id()) {
        case arrow::Type::STRING:
        case arrow::Type::LARGE_STRING:
            return descriptor.physical_type() == parquet::Type::BYTE_ARRAY;
        case arrow::Type::DECIMAL128:
            break;
        case arrow::Type::TIMESTAMP:
            return TimestampUnitOf(descriptor).has_value();
        default:
            return ReadsFixed(descriptor.physical_type(), fieldType);
    }
    if (descriptor.converted_type() != parquet::ConvertedType::DECIMAL ||
        descriptor.type_precision() <= 0 ||
        descriptor.type_precision() > MaxDecimalPrecision)
    {
        return false;
    }
    switch (descriptor.physical_type()) {
        case parquet::Type::INT32:
        case parquet::Type::INT64:
        case parquet::Type::BYTE_ARRAY:
            return true;
        case parquet::Type::FIXED_LEN_BYTE_ARRAY:
            return descriptor.type_length() <= 16;
        default:
            return false;
    }
}

const std::shared_ptr<arrow::DataType>& TParquetColumnScan::Type() const {
    return Type_;
}

TColumnRead TParquetColumnScan::Read(int64_t rows, const uint8_t* selection, arrow::MemoryPool* pool) {
    if (!pool) {
        pool = MemoryPool_;
    }
    if (Strings_ != EStrings::Values) {
        return ReadCodes(rows, pool);
    }
    if (IsStringType(*Type_)) {
        return {.Values = ReadStrings(rows, pool)};
    }
    if (Type_->id() == arrow::Type::DECIMAL64 || Type_->id() == arrow::Type::DECIMAL128) {
        return {.Values = ReadDecimals(rows, selection, pool)};
    }
    return {.Values = ReadFixed(rows, selection, pool)};
}

bool TParquetColumnScan::FixedWidth() const {
    return Strings_ == EStrings::Values && !IsStringType(*Type_) && Type_->id() != arrow::Type::BOOL;
}

void TParquetColumnScan::TChunk::Yielded(int64_t levels) {
    RowsLeft -= levels;
    if (RowsLeft == 0 && Reader->HasNext()) {
        throw parquet::ParquetException(
            "row group ", RowGroup, " has more values of column '", Reader->descr()->name(), "' than rows");
    }
}

void TParquetColumnScan::OpenNextChunk() {
    const int index = RowGroups_[NextRowGroup_++];
    parquet::RowGroupReader rowGroup(std::make_unique<TRowGroupPages>(File_, Input_, index, MemoryPool_));
    ChunkDictionary_.reset();
    DecodedDictionary_.reset();
    // Arrow exposes the dictionary only when the encoding stats prove every data page uses it.
    Chunk_ = {
        .Reader = Strings_ == EStrings::Codes || FixedWidth()
            ? rowGroup.ColumnWithExposeEncoding(Column_, parquet::ExposedEncoding::DICTIONARY)
            : rowGroup.Column(Column_),
        .RowGroup = index,
        .RowsLeft = rowGroup.metadata()->num_rows(),
    };
    Chunk_.Yielded(0);
}

void TParquetColumnScan::Finish() {
    while (NextRowGroup_ < RowGroups_.size()) {
        OpenNextChunk();
    }
}

void TParquetColumnScan::Skip(int64_t rows) {
    while (rows > 0) {
        auto& chunk = Chunk();
        const int64_t count = std::min(rows, chunk.RowsLeft);
        auto skip = [&]<typename TDType>(TDType) {
            return static_cast<parquet::TypedColumnReader<TDType>&>(*chunk.Reader).Skip(count);
        };
        int64_t skipped = 0;
        switch (Descriptor_->physical_type()) {
            case parquet::Type::BOOLEAN:
                skipped = skip(parquet::BooleanType{});
                break;
            case parquet::Type::INT32:
                skipped = skip(parquet::Int32Type{});
                break;
            case parquet::Type::INT64:
                skipped = skip(parquet::Int64Type{});
                break;
            case parquet::Type::FLOAT:
                skipped = skip(parquet::FloatType{});
                break;
            case parquet::Type::DOUBLE:
                skipped = skip(parquet::DoubleType{});
                break;
            case parquet::Type::BYTE_ARRAY:
                skipped = skip(parquet::ByteArrayType{});
                break;
            case parquet::Type::FIXED_LEN_BYTE_ARRAY:
                skipped = skip(parquet::FLBAType{});
                break;
            default:
                throw std::logic_error("parquet column scan: cannot skip a column of this physical type");
        }
        // A chunk that runs out of values first fails at Chunk().
        chunk.Yielded(skipped);
        rows -= skipped;
    }
}

TParquetColumnScan::TChunk& TParquetColumnScan::Chunk() {
    while (Chunk_.RowsLeft == 0) {
        if (NextRowGroup_ == RowGroups_.size()) {
            throw std::logic_error("parquet column scan ran past its row groups");
        }
        OpenNextChunk();
    }
    if (!Chunk_.Reader->HasNext()) {
        throw parquet::ParquetException(
            "row group ", Chunk_.RowGroup, " has fewer values of column '", Descriptor_->name(), "' than rows");
    }
    return Chunk_;
}

std::shared_ptr<arrow::Array> TParquetColumnScan::ReadFixed(
    int64_t rows, const uint8_t* selection, arrow::MemoryPool* pool)
{
    auto reader = [this]() -> TChunk& {
        return Chunk();
    };
    const int16_t maxDef = Descriptor_->max_definition_level();
    TNulls nulls{.Rows = rows, .MemoryPool = pool};
    const TDictionaryRows dictionary{.Entries = DecodedDictionary_, .MemoryPool = MemoryPool_, .Selection = selection};
    std::shared_ptr<arrow::Buffer> values;
    auto read = [&]<typename TDType, typename TStorage, typename TDecode = TAsRead>(
        TDType, TStorage, TDecode decode = {})
    {
        values = Allocate(rows * static_cast<int64_t>(sizeof(TStorage)), pool);
        ReadRows<TDType>(rows, maxDef, reader, decode,
            reinterpret_cast<TStorage*>(values->mutable_data()), nulls, dictionary);
    };
    switch (Type_->id()) {
        case arrow::Type::INT8:
            read(parquet::Int32Type{}, int8_t{});
            break;
        case arrow::Type::INT16:
            read(parquet::Int32Type{}, int16_t{});
            break;
        case arrow::Type::INT32:
        case arrow::Type::DATE32:
            read(parquet::Int32Type{}, int32_t{});
            break;
        case arrow::Type::UINT8:
            read(parquet::Int32Type{}, uint8_t{});
            break;
        case arrow::Type::UINT16:
            read(parquet::Int32Type{}, uint16_t{});
            break;
        case arrow::Type::UINT32:
            read(parquet::Int32Type{}, uint32_t{});
            break;
        case arrow::Type::INT64:
            read(parquet::Int64Type{}, int64_t{});
            break;
        case arrow::Type::TIMESTAMP:
            if (TimestampUnit_ == arrow::TimeUnit::MICRO) {
                read(parquet::Int64Type{}, int64_t{});
            } else {
                read(parquet::Int64Type{}, int64_t{}, [unit = TimestampUnit_](int64_t value) {
                    return TimestampMicros(value, unit);
                });
            }
            break;
        case arrow::Type::UINT64:
            read(parquet::Int64Type{}, uint64_t{});
            break;
        case arrow::Type::FLOAT:
            read(parquet::FloatType{}, float{});
            break;
        case arrow::Type::DOUBLE:
            read(parquet::DoubleType{}, double{});
            break;
        case arrow::Type::BOOL: {
            read(parquet::BooleanType{}, bool{});
            const auto* bytes = reinterpret_cast<const bool*>(values->data());
            auto bits = Allocate(arrow::bit_util::BytesForBits(rows), pool);
            std::memset(bits->mutable_data(), 0, static_cast<size_t>(bits->size()));
            for (int64_t row = 0; row < rows; ++row) {
                if (bytes[row]) {
                    arrow::bit_util::SetBit(bits->mutable_data(), row);
                }
            }
            values = std::move(bits);
            break;
        }
        default:
            throw std::logic_error("parquet column scan: unsupported fixed-width type " + Type_->ToString());
    }
    return arrow::MakeArray(arrow::ArrayData::Make(
        Type_, rows, {std::move(nulls.Bitmap), std::move(values)}, nulls.Count));
}

std::shared_ptr<arrow::Array> TParquetColumnScan::ReadDecimals(
    int64_t rows, const uint8_t* selection, arrow::MemoryPool* pool)
{
    auto reader = [this]() -> TChunk& {
        return Chunk();
    };
    const TDecimalSpec spec = DecimalSpecOf(*Descriptor_);
    const int16_t maxDef = Descriptor_->max_definition_level();
    auto values = Allocate(rows * DecimalStorageBytes(spec), pool);
    TNulls nulls{.Rows = rows, .MemoryPool = pool};
    const TDictionaryRows dictionary{.Entries = DecodedDictionary_, .MemoryPool = MemoryPool_, .Selection = selection};
    auto read = [&]<typename TStorage>(TStorage* out) {
        auto rowsOf = [&]<typename TDType>(TDType, auto decode) {
            ReadRows<TDType>(rows, maxDef, reader, decode, out, nulls, dictionary);
        };
        switch (Descriptor_->physical_type()) {
            case parquet::Type::INT32:
                rowsOf(parquet::Int32Type{}, [](int32_t value) { return value; });
                break;
            case parquet::Type::INT64:
                rowsOf(parquet::Int64Type{}, TAsRead{});
                break;
            case parquet::Type::FIXED_LEN_BYTE_ARRAY:
                WithLength(Descriptor_->type_length(), [&](auto length) {
                    rowsOf(parquet::FLBAType{}, [](parquet::FixedLenByteArray value) {
                        return BigEndianUnscaled<decltype(length)::value>(value.ptr);
                    });
                });
                break;
            case parquet::Type::BYTE_ARRAY:
                rowsOf(parquet::ByteArrayType{}, [](parquet::ByteArray value) {
                    const auto length = static_cast<int32_t>(value.len);
                    return length <= 8
                        ? static_cast<__int128>(BigEndianUnscaled<int64_t, uint64_t>(value.ptr, length))
                        : BigEndianUnscaled<__int128, unsigned __int128>(value.ptr, length);
                });
                break;
            default:
                throw NQumir::TError("parquet decimal scan: unsupported physical type");
        }
    };
    if (DecimalStorageOf(spec) == EDecimalStorage::I64) {
        read(reinterpret_cast<int64_t*>(values->mutable_data()));
    } else {
        read(reinterpret_cast<__int128*>(values->mutable_data()));
    }
    return arrow::MakeArray(arrow::ArrayData::Make(
        Type_, rows, {std::move(nulls.Bitmap), std::move(values)}, nulls.Count));
}

std::shared_ptr<arrow::Array> TParquetColumnScan::ReadStrings(int64_t rows, arrow::MemoryPool* pool) {
    const int16_t maxDef = Descriptor_->max_definition_level();
    bool wide = Type_->id() == arrow::Type::LARGE_STRING;
    const int64_t offsetWidth = wide
        ? sizeof(int64_t)
        : sizeof(int32_t);
    auto offsets = Allocate((rows + 1) * offsetWidth, pool);
    std::memset(offsets->mutable_data(), 0, offsetWidth);
    // Sized by the first chunk with bytes.
    auto data = AllocateResizable(0, pool);
    int64_t bytes = 0;
    TNulls nulls{.Rows = rows, .MemoryPool = pool};
    std::vector<parquet::ByteArray> values(ChunkRows);
    auto reader = [this]() -> TChunk& {
        return Chunk();
    };
    auto valuesAt = [&](int64_t) {
        return values.data();
    };
    ReadChunks(rows, maxDef, reader, ReadValuesTo<parquet::ByteArrayType>(valuesAt), nulls,
        [&](int64_t row, int64_t levels, int64_t valuesRead, const int16_t* defLevels) {
            int64_t chunkBytes = 0;
            for (int64_t i = 0; i < valuesRead; ++i) {
                chunkBytes += values[i].len;
            }
            if (!wide && bytes + chunkBytes > std::numeric_limits<int32_t>::max()) {
                // Past 2 GiB the read goes on with 64-bit offsets, as LARGE_STRING.
                auto widened = Allocate((rows + 1) * static_cast<int64_t>(sizeof(int64_t)), pool);
                const auto* narrow = reinterpret_cast<const int32_t*>(offsets->data());
                std::copy(narrow, narrow + row + 1, reinterpret_cast<int64_t*>(widened->mutable_data()));
                offsets = std::move(widened);
                wide = true;
            }
            if (bytes + chunkBytes > data->capacity()) {
                // Room for all the rows at the length seen so far, as every growth copies the strings
                // read. An eighth more, so that slightly longer strings do not cost another copy.
                const int64_t needed = bytes + chunkBytes;
                const double seen = static_cast<double>(row + levels) / static_cast<double>(rows);
                const auto expected = static_cast<int64_t>(1.125 * static_cast<double>(needed) / seen);
                const int64_t capacity = std::max(
                    {needed, 2 * data->capacity(), std::min(expected, StringBufferTargetBytes)});
                if (auto status = data->Reserve(capacity); !status.ok()) {
                    throw std::runtime_error(status.ToString());
                }
            }
            auto store = [&]<typename TOffset>(TOffset* out) {
                StoreStrings(values.data(), valuesRead, defLevels, maxDef, levels, out + row, data->mutable_data());
            };
            if (wide) {
                store(reinterpret_cast<int64_t*>(offsets->mutable_data()));
            } else {
                store(reinterpret_cast<int32_t*>(offsets->mutable_data()));
            }
            bytes += chunkBytes;
        });
    if (auto status = data->Resize(bytes, /*shrink_to_fit=*/false); !status.ok()) {
        throw std::runtime_error(status.ToString());
    }
    auto type = wide
        ? arrow::large_utf8()
        : Type_;
    return arrow::MakeArray(arrow::ArrayData::Make(
        std::move(type), rows, {std::move(nulls.Bitmap), std::move(offsets), std::move(data)}, nulls.Count));
}

TColumnRead TParquetColumnScan::ReadCodes(int64_t rows, arrow::MemoryPool* pool) {
    const int16_t maxDef = Descriptor_->max_definition_level();
    auto buffer = Allocate(rows * static_cast<int64_t>(sizeof(int32_t)), pool);
    auto* codes = reinterpret_cast<int32_t*>(buffer->mutable_data());
    TNulls nulls{.Rows = rows, .MemoryPool = pool};
    // The rows of one row group and the dictionary their codes index.
    struct TPart {
        size_t RowGroup = 0;
        // Where the part's dictionary starts in the batch's: its codes are read shifted by it,
        // so joining the dictionaries does not take another pass over the rows.
        int32_t First = 0;
        std::shared_ptr<const TScanDictionary> Dictionary;
        // The values of a row group read without its dictionary.
        std::shared_ptr<TScanDictionary> Values;
    };
    std::vector<TPart> parts;
    // Once its row group is read, a part read as values takes them as its dictionary.
    auto seal = [this](TPart& part) {
        if (!part.Values) {
            return;
        }
        auto& entries = *part.Values;
        if (entries.Size() == 0) {
            entries.Append(nullptr, 0);
        }
        if (Interned_) {
            entries.Intern(*Interned_);
        }
        entries.Seal();
        part.Dictionary = std::move(part.Values);
    };
    std::vector<parquet::ByteArray> values;
    auto reader = [this]() -> TChunk& {
        return Chunk();
    };
    auto read = [&](parquet::ColumnReader& column, int64_t row, int64_t batch, int16_t* defLevels,
        int64_t* valuesRead) -> int64_t
    {
        if (parts.empty() || parts.back().RowGroup != NextRowGroup_) {
            int32_t first = 0;
            if (!parts.empty()) {
                seal(parts.back());
                first = parts.back().First + static_cast<int32_t>(parts.back().Dictionary->Size());
            }
            parts.push_back({.RowGroup = NextRowGroup_, .First = first});
        }
        auto& part = parts.back();
        auto& typed = static_cast<parquet::TypedColumnReader<parquet::ByteArrayType>&>(column);
        if (column.GetExposedEncoding() == parquet::ExposedEncoding::DICTIONARY) {
            std::span<const parquet::ByteArray> entries;
            const int64_t levels = ReadIndices<parquet::ByteArrayType>(
                column, batch, defLevels, codes + row, valuesRead, entries);
            for (int64_t i = 0; i < *valuesRead; ++i) {
                codes[row + i] += part.First;
            }
            if (!ChunkDictionary_) {
                // The page of the dictionary belongs to the reader: it is copied once per chunk.
                ChunkDictionary_ = CopyChunkDictionary(entries, Interned_.get());
            }
            part.Dictionary = ChunkDictionary_;
            return levels;
        }
        values.resize(ChunkRows);
        const int64_t levels = typed.ReadBatch(batch, defLevels, nullptr, values.data(), valuesRead);
        if (!part.Values) {
            part.Values = std::make_shared<TScanDictionary>();
        }
        for (int64_t i = 0; i < *valuesRead; ++i) {
            codes[row + i] = part.First + static_cast<int32_t>(part.Values->Size());
            part.Values->Append(values[i].ptr, values[i].len);
        }
        return levels;
    };
    ReadChunks(rows, maxDef, reader, read, nulls,
        [&](int64_t row, int64_t levels, int64_t valuesRead, const int16_t* defLevels) {
            if (valuesRead != levels) {
                // A NULL row takes code 0.
                qdb_parquet_spread(codes + row, sizeof(int32_t), valuesRead, defLevels, levels, maxDef);
            }
        });
    if (!parts.empty()) {
        seal(parts.back());
    }

    std::shared_ptr<const TScanDictionary> dictionary;
    if (parts.size() == 1) {
        dictionary = parts.front().Dictionary;
    } else {
        // A batch has one dictionary: rows of several row groups index the join of theirs.
        auto joined = std::make_shared<TScanDictionary>();
        for (const auto& part : parts) {
            const auto& entries = *part.Dictionary;
            const auto base = static_cast<int64_t>(joined->Data.size());
            joined->Data.insert(joined->Data.end(), entries.Data.begin(), entries.Data.end());
            for (size_t i = 1; i < entries.Offsets.size(); ++i) {
                joined->Offsets.push_back(base + entries.Offsets[i]);
            }
            joined->Hashes.insert(joined->Hashes.end(), entries.Hashes.begin(), entries.Hashes.end());
            joined->Codes.insert(joined->Codes.end(), entries.Codes.begin(), entries.Codes.end());
        }
        joined->Seal();
        dictionary = std::move(joined);
    }
    return {
        .Values = arrow::MakeArray(arrow::ArrayData::Make(
            Type_, rows, {std::move(nulls.Bitmap), std::move(buffer)}, nulls.Count)),
        .Dictionary = std::move(dictionary),
    };
}

} // namespace NQdb
