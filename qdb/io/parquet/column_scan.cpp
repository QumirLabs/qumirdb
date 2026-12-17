#include <qdb/io/parquet/column_scan.h>
#include <qdb/modules/qumirdb_runtime.h>
#include <qdb/plan/types/decimal.h>

#include <parquet/column_reader.h>
#include <parquet/schema.h>

#include <algorithm>
#include <bit>
#include <cstring>
#include <functional>
#include <limits>
#include <optional>
#include <span>
#include <stdexcept>
#include <string_view>
#include <type_traits>
#include <utility>

namespace NQdb {

namespace {

// Values per ReadBatch: the levels and raw values of a chunk stay in cache until stored.
constexpr int64_t ChunkRows = 4096;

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
// ReadRows is instantiated per length (32 instantiations) so the byte swap has a
// compile-time size; accepted for the measured gain over a runtime-length loop.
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

// The validity bitmap of a batch of Rows, allocated at its first NULL, as one read fills it
// from row Base on.
struct TNulls {
    void Mark(int64_t row, const int16_t* defLevels, int16_t maxDef, int64_t levels) {
        if (!Bitmap) {
            Bitmap = Allocate(arrow::bit_util::BytesForBits(Rows), MemoryPool);
            std::memset(Bitmap->mutable_data(), 0xff, Bitmap->size());
        }
        for (int64_t i = 0; i < levels; ++i) {
            if (defLevels[i] != maxDef) {
                arrow::bit_util::ClearBit(Bitmap->mutable_data(), Base + row + i);
                ++Count;
            }
        }
    }

    const int64_t Rows;
    arrow::MemoryPool* const MemoryPool;
    std::shared_ptr<arrow::Buffer> Bitmap;
    int64_t Count = 0;
    int64_t Base = 0;
};

// Reads `rows` values in chunks of at most one page and ChunkRows rows, and marks their NULLs.
// `reader` returns the column reader of the current row group with values left;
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
        int64_t valuesRead = 0;
        const int64_t levels = read(
            reader(),
            row,
            std::min(rows - row, ChunkRows),
            maxDef > 0 ? defLevels.data() : nullptr,
            &valuesRead);
        if (valuesRead != levels) {
            nulls.Mark(row, defLevels.data(), maxDef, levels);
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

// Moves the `valuesRead` dense values of a chunk of `levels` rows to the rows that are not NULL,
// as `convert` makes them; a NULL row takes zero. From the back, so `from` may be `to`.
template <typename TTo, typename TFrom, typename TConvert = std::identity>
void SpreadDense(
    const TFrom* from,
    TTo* to,
    int64_t valuesRead,
    int64_t levels,
    const int16_t* defLevels,
    int16_t maxDef,
    TConvert convert = {})
{
    int64_t next = valuesRead;
    for (int64_t i = levels; i-- > 0;) {
        to[i] = defLevels[i] == maxDef ? static_cast<TTo>(convert(from[--next])) : TTo{0};
    }
}

// The read of ReadChunks for a chunk whose pages are all dictionary-encoded: the indices of
// its values into `indices` and its dictionary into `dictionary`. Arrow does not check the
// indices against the dictionary, so they are checked here.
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
    uint32_t top = 0;
    for (int64_t i = 0; i < *valuesRead; ++i) {
        top = std::max(top, static_cast<uint32_t>(indices[i]));
    }
    if (*valuesRead > 0 && top >= static_cast<uint32_t>(size)) {
        throw std::runtime_error("parquet column scan: a dictionary index is out of range");
    }
    dictionary = {entries, static_cast<size_t>(size)};
    return levels;
}

// Where ReadRows takes a chunk whose pages are all dictionary-encoded: `Entries` holds the
// dictionary in the storage of the output, decoded at the chunk's first read and reset with
// its reader. Only the rows `Selection` keeps, when given, are stored; the others hold zero.
struct TDictionaryRows {
    std::shared_ptr<arrow::Buffer>& Entries;
    arrow::MemoryPool* MemoryPool;
    const uint8_t* Selection = nullptr;
};

// Stores the values of `levels` rows from the dictionary indices of the rows: the dense
// indices of the `valuesRead` rows that are not NULL. A NULL row, or one the selection drops,
// stores zero without a load from the dictionary, which may not fit in a cache.
template <typename TStorage>
void StoreIndexed(
    const TStorage* entries,
    int32_t* indices,
    int64_t valuesRead,
    int64_t levels,
    const int16_t* defLevels,
    int16_t maxDef,
    const uint8_t* selection,
    TStorage* target)
{
    auto store = [&](auto stored) {
        for (int64_t i = 0; i < levels; ++i) {
            const bool keep = stored(i);
            const TStorage value = entries[keep ? indices[i] : 0];
            target[i] = keep ? value : TStorage{0};
        }
    };
    if (valuesRead == levels) {
        if (selection) {
            store([&](int64_t i) { return selection[i] != 0; });
        } else {
            for (int64_t i = 0; i < levels; ++i) {
                target[i] = entries[indices[i]];
            }
        }
        return;
    }
    SpreadDense(indices, indices, valuesRead, levels, defLevels, maxDef);
    store([&](int64_t i) { return defLevels[i] == maxDef && (!selection || selection[i] != 0); });
}

// Reads `rows` values into `out`, decoding each raw value with `decode`; a NULL row stores zero.
// With `dictionary`, a chunk whose pages are all dictionary-encoded is read as indices into its
// dictionary, whose entries are decoded once.
template <typename TDType, typename TStorage, typename TReader, typename TDecode>
void ReadRows(
    int64_t rows,
    int16_t maxDef,
    TReader&& reader,
    TDecode decode,
    TStorage* out,
    TNulls& nulls,
    std::optional<TDictionaryRows> dictionary = std::nullopt)
{
    using TValue = typename TDType::c_type;
    // INT64 at i64 storage: the page decoder writes straight into the output.
    constexpr bool direct = std::is_same_v<TValue, TStorage>;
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
        indexed = dictionary && column.GetExposedEncoding() == parquet::ExposedEncoding::DICTIONARY;
        if (!indexed) {
            return readValues(column, row, batch, defLevels, valuesRead);
        }
        indices.resize(ChunkRows);
        std::span<const TValue> entries;
        const int64_t levels = ReadIndices<TDType>(column, batch, defLevels, indices.data(), valuesRead, entries);
        if (!dictionary->Entries) {
            // At least one entry: slot 0, which a NULL row or a dropped one loads before it
            // stores zero. ReadIndices checks the indices against the dictionary, not this.
            const int64_t count = std::max<int64_t>(static_cast<int64_t>(entries.size()), 1);
            dictionary->Entries = Allocate(count * static_cast<int64_t>(sizeof(TStorage)), dictionary->MemoryPool);
            auto* decoded = reinterpret_cast<TStorage*>(dictionary->Entries->mutable_data());
            decoded[0] = TStorage{0};
            for (size_t i = 0; i < entries.size(); ++i) {
                decoded[i] = static_cast<TStorage>(decode(entries[i]));
            }
        }
        return levels;
    };
    ReadChunks(rows, maxDef, reader, read, nulls,
        [&](int64_t row, int64_t levels, int64_t valuesRead, const int16_t* defLevels) {
            TStorage* target = out + row;
            if (indexed) {
                StoreIndexed(
                    reinterpret_cast<const TStorage*>(dictionary->Entries->data()),
                    indices.data(), valuesRead, levels, defLevels, maxDef,
                    dictionary->Selection ? dictionary->Selection + row : nullptr, target);
                return;
            }
            const TValue* values = valuesAt(row);
            if (valuesRead == levels) {
                if constexpr (!direct) {
                    for (int64_t i = 0; i < levels; ++i) {
                        target[i] = static_cast<TStorage>(decode(values[i]));
                    }
                }
                return;
            }
            // A direct read is spread in place.
            SpreadDense(values, target, valuesRead, levels, defLevels, maxDef, decode);
        });
}

// Copies a value of up to 16 bytes with fixed-size loads inside it: a memcpy call per value was
// 19% of a single-threaded scan of the one-byte l_returnflag.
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
// Arrow's builder reserved and checked every value, 31% of single-threaded TPC-H q1 (#811).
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
        case arrow::Type::DATE32:
        case arrow::Type::DATE64:
            return physical == parquet::Type::INT32;
        case arrow::Type::UINT32:
            return physical == parquet::Type::INT32 || physical == parquet::Type::INT64;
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

// Decodes `rows` values of a number or date column of Arrow type `type` into `out`.
template <typename TReader>
void ReadFixedRows(
    const arrow::DataType& type,
    const parquet::ColumnDescriptor& descriptor,
    TReader&& reader,
    uint8_t* out,
    int64_t rows,
    TNulls& nulls,
    const TDictionaryRows& dictionary)
{
    const int16_t maxDef = descriptor.max_definition_level();
    auto read = [&]<typename TDType, typename TStorage>(TDType, TStorage, auto decode) {
        ReadRows<TDType>(rows, maxDef, reader, decode, reinterpret_cast<TStorage*>(out), nulls, dictionary);
    };
    auto same = [](auto value) {
        return value;
    };
    switch (type.id()) {
        case arrow::Type::INT8:
            read(parquet::Int32Type{}, int8_t{}, same);
            break;
        case arrow::Type::INT16:
            read(parquet::Int32Type{}, int16_t{}, same);
            break;
        case arrow::Type::INT32:
        case arrow::Type::DATE32:
            read(parquet::Int32Type{}, int32_t{}, same);
            break;
        case arrow::Type::UINT8:
            read(parquet::Int32Type{}, uint8_t{}, same);
            break;
        case arrow::Type::UINT16:
            read(parquet::Int32Type{}, uint16_t{}, same);
            break;
        case arrow::Type::UINT32:
            if (descriptor.physical_type() == parquet::Type::INT64) {
                read(parquet::Int64Type{}, uint32_t{}, same);
            } else {
                read(parquet::Int32Type{}, uint32_t{}, same);
            }
            break;
        case arrow::Type::INT64:
            read(parquet::Int64Type{}, int64_t{}, same);
            break;
        case arrow::Type::UINT64:
            read(parquet::Int64Type{}, uint64_t{}, same);
            break;
        case arrow::Type::DATE64:
            read(parquet::Int32Type{}, int64_t{}, [](int32_t days) {
                return int64_t{days} * 86'400'000;
            });
            break;
        case arrow::Type::FLOAT:
            read(parquet::FloatType{}, float{}, same);
            break;
        case arrow::Type::DOUBLE:
            read(parquet::DoubleType{}, double{}, same);
            break;
        default:
            throw std::logic_error("parquet column scan: unsupported fixed-width type " + type.ToString());
    }
}

// Decodes `rows` values of a DECIMAL column into `out`, in the storage of its precision.
template <typename TReader>
void ReadDecimalRows(
    const parquet::ColumnDescriptor& descriptor,
    TReader&& reader,
    uint8_t* out,
    int64_t rows,
    TNulls& nulls,
    const TDictionaryRows& dictionary)
{
    const TDecimalSpec spec = DecimalSpecOf(descriptor);
    const int16_t maxDef = descriptor.max_definition_level();
    auto read = [&]<typename TStorage>(TStorage* values) {
        auto rowsOf = [&]<typename TDType>(TDType, auto decode) {
            ReadRows<TDType>(rows, maxDef, reader, decode, values, nulls, dictionary);
        };
        switch (descriptor.physical_type()) {
            case parquet::Type::INT32:
                rowsOf(parquet::Int32Type{}, [](int32_t value) { return value; });
                break;
            case parquet::Type::INT64:
                rowsOf(parquet::Int64Type{}, [](int64_t value) { return value; });
                break;
            case parquet::Type::FIXED_LEN_BYTE_ARRAY:
                WithLength(descriptor.type_length(), [&](auto length) {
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
        read(reinterpret_cast<int64_t*>(out));
    } else {
        read(reinterpret_cast<__int128*>(out));
    }
}

} // namespace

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
    int column,
    const std::shared_ptr<arrow::DataType>& fieldType,
    std::vector<int> rowGroups,
    arrow::MemoryPool* memoryPool,
    EStrings strings,
    std::shared_ptr<TStringCodes> interned)
    : File_(file)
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

TColumnRead TParquetColumnScan::Read(int64_t rows, const uint8_t* selection) {
    if (Strings_ != EStrings::Values) {
        return ReadCodes(rows);
    }
    if (IsStringType(*Type_)) {
        return {.Values = ReadStrings(rows)};
    }
    if (Type_->id() == arrow::Type::BOOL) {
        return {.Values = ReadBooleans(rows)};
    }
    Begin(rows);
    Window(rows, selection);
    return Finish();
}

bool TParquetColumnScan::Windowed() const {
    return Strings_ == EStrings::Values && !IsStringType(*Type_) && Type_->id() != arrow::Type::BOOL;
}

void TParquetColumnScan::Begin(int64_t rows) {
    const auto width = static_cast<const arrow::FixedWidthType&>(*Type_).bit_width() / 8;
    Batch_ = {.Rows = rows, .Values = Allocate(rows * width, MemoryPool_)};
}

TColumn TParquetColumnScan::Window(int64_t rows, const uint8_t* selection) {
    const auto width = static_cast<const arrow::FixedWidthType&>(*Type_).bit_width() / 8;
    auto* values = Batch_.Values->mutable_data() + Batch_.Start * width;
    TNulls nulls{.Rows = Batch_.Rows, .MemoryPool = MemoryPool_, .Bitmap = std::move(Batch_.Nulls), .Base = Batch_.Start};
    auto reader = [this]() -> parquet::ColumnReader& {
        return Reader();
    };
    const TDictionaryRows dictionary{.Entries = DecodedDictionary_, .MemoryPool = MemoryPool_, .Selection = selection};
    if (Type_->id() == arrow::Type::DECIMAL64 || Type_->id() == arrow::Type::DECIMAL128) {
        ReadDecimalRows(*Descriptor_, reader, values, rows, nulls, dictionary);
    } else {
        ReadFixedRows(*Type_, *Descriptor_, reader, values, rows, nulls, dictionary);
    }
    Batch_.Nulls = std::move(nulls.Bitmap);
    Batch_.NullCount += nulls.Count;
    const TColumn column{
        .Data = reinterpret_cast<char*>(values),
        .Mask = Batch_.Nulls ? Batch_.Nulls->data() : nullptr,
        .MaskBitOffset = static_cast<int32_t>(Batch_.Start),
        .Offsets = nullptr,
        .OffsetWidth = 0,
    };
    Batch_.Start += rows;
    return column;
}

TColumnRead TParquetColumnScan::Finish() {
    if (Batch_.Start != Batch_.Rows) {
        throw std::logic_error("parquet column scan: the windows do not cover the batch");
    }
    auto batch = std::exchange(Batch_, {});
    return {.Values = arrow::MakeArray(arrow::ArrayData::Make(
        Type_, batch.Rows, {std::move(batch.Nulls), std::move(batch.Values)}, batch.NullCount))};
}

void TParquetColumnScan::Skip(int64_t rows) {
    while (rows > 0) {
        auto& reader = Reader();
        int64_t skipped = 0;
        switch (reader.type()) {
            case parquet::Type::BOOLEAN:
                skipped = static_cast<parquet::BoolReader&>(reader).Skip(rows);
                break;
            case parquet::Type::INT32:
                skipped = static_cast<parquet::Int32Reader&>(reader).Skip(rows);
                break;
            case parquet::Type::INT64:
                skipped = static_cast<parquet::Int64Reader&>(reader).Skip(rows);
                break;
            case parquet::Type::FLOAT:
                skipped = static_cast<parquet::FloatReader&>(reader).Skip(rows);
                break;
            case parquet::Type::DOUBLE:
                skipped = static_cast<parquet::DoubleReader&>(reader).Skip(rows);
                break;
            case parquet::Type::BYTE_ARRAY:
                skipped = static_cast<parquet::ByteArrayReader&>(reader).Skip(rows);
                break;
            case parquet::Type::FIXED_LEN_BYTE_ARRAY:
                skipped = static_cast<parquet::FixedLenByteArrayReader&>(reader).Skip(rows);
                break;
            default:
                throw std::logic_error("parquet column scan: cannot skip a column of this physical type");
        }
        if (skipped == 0) {
            throw std::runtime_error("parquet column scan: the column ended before its rows");
        }
        rows -= skipped;
    }
}

parquet::ColumnReader& TParquetColumnScan::Reader() {
    while (!Reader_ || !Reader_->HasNext()) {
        if (NextRowGroup_ == RowGroups_.size()) {
            throw std::logic_error("parquet column scan ran past its row groups");
        }
        auto rowGroup = File_.RowGroup(RowGroups_[NextRowGroup_++]);
        ChunkDictionary_.reset();
        DecodedDictionary_.reset();
        // Arrow exposes the dictionary only when the encoding stats prove every data page uses it.
        Reader_ = Strings_ == EStrings::Codes || Windowed()
            ? rowGroup->ColumnWithExposeEncoding(Column_, parquet::ExposedEncoding::DICTIONARY)
            : parquet::ColumnReader::Make(Descriptor_, rowGroup->GetColumnPageReader(Column_), MemoryPool_);
    }
    return *Reader_;
}

std::shared_ptr<arrow::Array> TParquetColumnScan::ReadBooleans(int64_t rows) {
    auto reader = [this]() -> parquet::ColumnReader& {
        return Reader();
    };
    TNulls nulls{.Rows = rows, .MemoryPool = MemoryPool_};
    auto bytes = Allocate(rows, MemoryPool_);
    auto* values = reinterpret_cast<bool*>(bytes->mutable_data());
    ReadRows<parquet::BooleanType>(rows, Descriptor_->max_definition_level(), reader,
        [](bool value) { return value; }, values, nulls);
    auto bits = Allocate(arrow::bit_util::BytesForBits(rows), MemoryPool_);
    std::memset(bits->mutable_data(), 0, static_cast<size_t>(bits->size()));
    for (int64_t row = 0; row < rows; ++row) {
        if (values[row]) {
            arrow::bit_util::SetBit(bits->mutable_data(), row);
        }
    }
    return arrow::MakeArray(arrow::ArrayData::Make(
        Type_, rows, {std::move(nulls.Bitmap), std::move(bits)}, nulls.Count));
}

std::shared_ptr<arrow::Array> TParquetColumnScan::ReadStrings(int64_t rows) {
    const int16_t maxDef = Descriptor_->max_definition_level();
    bool wide = Type_->id() == arrow::Type::LARGE_STRING;
    const int64_t offsetWidth = wide
        ? sizeof(int64_t)
        : sizeof(int32_t);
    auto offsets = Allocate((rows + 1) * offsetWidth, MemoryPool_);
    std::memset(offsets->mutable_data(), 0, offsetWidth);
    // A byte per row to start; doubled when a chunk does not fit.
    auto data = AllocateResizable(rows, MemoryPool_);
    int64_t bytes = 0;
    TNulls nulls{.Rows = rows, .MemoryPool = MemoryPool_};
    std::vector<parquet::ByteArray> values(ChunkRows);
    auto reader = [this]() -> parquet::ColumnReader& {
        return Reader();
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
                auto widened = Allocate((rows + 1) * static_cast<int64_t>(sizeof(int64_t)), MemoryPool_);
                const auto* narrow = reinterpret_cast<const int32_t*>(offsets->data());
                std::copy(narrow, narrow + row + 1, reinterpret_cast<int64_t*>(widened->mutable_data()));
                offsets = std::move(widened);
                wide = true;
            }
            if (bytes + chunkBytes > data->capacity()) {
                if (auto status = data->Reserve(std::max(bytes + chunkBytes, 2 * data->capacity())); !status.ok()) {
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

TColumnRead TParquetColumnScan::ReadCodes(int64_t rows) {
    const int16_t maxDef = Descriptor_->max_definition_level();
    auto buffer = Allocate(rows * static_cast<int64_t>(sizeof(int32_t)), MemoryPool_);
    auto* codes = reinterpret_cast<int32_t*>(buffer->mutable_data());
    TNulls nulls{.Rows = rows, .MemoryPool = MemoryPool_};
    // The dictionary the codes index: their chunk's, or the values of a row group read
    // without it.
    std::shared_ptr<const TScanDictionary> dictionary;
    std::shared_ptr<TScanDictionary> plain;
    std::optional<size_t> rowGroup;
    std::vector<parquet::ByteArray> values;
    auto reader = [this]() -> parquet::ColumnReader& {
        return Reader();
    };
    auto read = [&](parquet::ColumnReader& column, int64_t row, int64_t batch, int16_t* defLevels,
        int64_t* valuesRead) -> int64_t
    {
        if (rowGroup.value_or(NextRowGroup_) != NextRowGroup_) {
            throw std::logic_error("parquet column scan: a read of codes crosses its row group");
        }
        rowGroup = NextRowGroup_;
        if (column.GetExposedEncoding() == parquet::ExposedEncoding::DICTIONARY) {
            std::span<const parquet::ByteArray> entries;
            const int64_t levels = ReadIndices<parquet::ByteArrayType>(
                column, batch, defLevels, codes + row, valuesRead, entries);
            if (!ChunkDictionary_) {
                // The page of the dictionary belongs to the reader: it is copied once per chunk.
                ChunkDictionary_ = CopyChunkDictionary(entries, Interned_.get());
            }
            dictionary = ChunkDictionary_;
            return levels;
        }
        values.resize(ChunkRows);
        const int64_t levels = static_cast<parquet::TypedColumnReader<parquet::ByteArrayType>&>(column).ReadBatch(
            batch, defLevels, nullptr, values.data(), valuesRead);
        if (!plain) {
            plain = std::make_shared<TScanDictionary>();
        }
        for (int64_t i = 0; i < *valuesRead; ++i) {
            codes[row + i] = static_cast<int32_t>(plain->Size());
            plain->Append(values[i].ptr, values[i].len);
        }
        return levels;
    };
    ReadChunks(rows, maxDef, reader, read, nulls,
        [&](int64_t row, int64_t levels, int64_t valuesRead, const int16_t* defLevels) {
            if (valuesRead == levels) {
                return;
            }
            // A NULL row takes code 0.
            SpreadDense(codes + row, codes + row, valuesRead, levels, defLevels, maxDef);
        });
    if (plain) {
        if (plain->Size() == 0) {
            plain->Append(nullptr, 0);
        }
        if (Interned_) {
            plain->Intern(*Interned_);
        }
        plain->Seal();
        dictionary = std::move(plain);
    }
    return {
        .Values = arrow::MakeArray(arrow::ArrayData::Make(
            Type_, rows, {std::move(nulls.Bitmap), std::move(buffer)}, nulls.Count)),
        .Dictionary = std::move(dictionary),
    };
}

} // namespace NQdb
