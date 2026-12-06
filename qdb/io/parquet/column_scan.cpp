#include <qdb/io/parquet/column_scan.h>
#include <qdb/plan/types/decimal.h>

#include <parquet/column_reader.h>
#include <parquet/schema.h>

#include <algorithm>
#include <bit>
#include <cstring>
#include <limits>
#include <stdexcept>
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
        throw std::runtime_error("parquet decimal scan: unsupported FIXED_LEN_BYTE_ARRAY length");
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

// The validity bitmap of one Read, allocated at its first NULL.
struct TNulls {
    void Mark(int64_t row, const int16_t* defLevels, int16_t maxDef, int64_t levels) {
        if (!Bitmap) {
            Bitmap = Allocate(arrow::bit_util::BytesForBits(Rows), MemoryPool);
            std::memset(Bitmap->mutable_data(), 0xff, Bitmap->size());
        }
        for (int64_t i = 0; i < levels; ++i) {
            if (defLevels[i] != maxDef) {
                arrow::bit_util::ClearBit(Bitmap->mutable_data(), row + i);
                ++Count;
            }
        }
    }

    const int64_t Rows;
    arrow::MemoryPool* const MemoryPool;
    std::shared_ptr<arrow::Buffer> Bitmap;
    int64_t Count = 0;
};

// Reads `rows` values in chunks of at most one page and ChunkRows rows, and marks their NULLs.
// `reader` returns the column reader of the current row group with values left, `valuesAt(row)`
// where the chunk starting at `row` is decoded to, and `store(row, levels, valuesRead, defLevels)`
// takes the chunk: `valuesRead` dense values for `levels` rows.
template <typename TDType, typename TReader, typename TValuesAt, typename TStore>
void ReadChunks(
    int64_t rows,
    int16_t maxDef,
    TReader&& reader,
    TValuesAt&& valuesAt,
    TNulls& nulls,
    TStore&& store)
{
    std::vector<int16_t> defLevels(maxDef > 0 ? ChunkRows : 0);
    for (int64_t row = 0; row < rows;) {
        auto& typed = static_cast<parquet::TypedColumnReader<TDType>&>(reader());
        int64_t valuesRead = 0;
        const int64_t levels = typed.ReadBatch(
            std::min(rows - row, ChunkRows),
            maxDef > 0 ? defLevels.data() : nullptr,
            nullptr,
            valuesAt(row),
            &valuesRead);
        if (valuesRead != levels) {
            nulls.Mark(row, defLevels.data(), maxDef, levels);
        }
        store(row, levels, valuesRead, defLevels.data());
        row += levels;
    }
}

// Reads `rows` values into `out`, decoding each raw value with `decode`; a NULL row stores zero.
template <typename TDType, typename TStorage, typename TReader, typename TDecode>
void ReadRows(
    int64_t rows,
    int16_t maxDef,
    TReader&& reader,
    TDecode decode,
    TStorage* out,
    TNulls& nulls)
{
    using TValue = typename TDType::c_type;
    // INT64 at i64 storage: the page decoder writes straight into the output.
    constexpr bool direct = std::is_same_v<TValue, TStorage>;
    std::vector<TValue> chunk(direct ? 0 : ChunkRows);
    auto valuesAt = [&](int64_t row) -> TValue* {
        if constexpr (direct) {
            return out + row;
        } else {
            return chunk.data();
        }
    };
    ReadChunks<TDType>(rows, maxDef, reader, valuesAt, nulls,
        [&](int64_t row, int64_t levels, int64_t valuesRead, const int16_t* defLevels) {
            const TValue* values = valuesAt(row);
            TStorage* target = out + row;
            if (valuesRead == levels) {
                if constexpr (!direct) {
                    for (int64_t i = 0; i < levels; ++i) {
                        target[i] = static_cast<TStorage>(decode(values[i]));
                    }
                }
                return;
            }
            // Dense values move to their rows; from the back, so a direct read is spread in place.
            int64_t next = valuesRead;
            for (int64_t i = levels; i-- > 0;) {
                target[i] = defLevels[i] == maxDef
                    ? static_cast<TStorage>(decode(values[--next]))
                    : TStorage{0};
            }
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

} // namespace

TParquetColumnScan::TParquetColumnScan(
    parquet::ParquetFileReader& file,
    int column,
    const std::shared_ptr<arrow::DataType>& fieldType,
    std::vector<int> rowGroups,
    arrow::MemoryPool* memoryPool)
    : File_(file)
    , Column_(column)
    , RowGroups_(std::move(rowGroups))
    , MemoryPool_(memoryPool)
    , Descriptor_(File_.metadata()->schema()->Column(Column_))
    , Type_(fieldType)
{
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
            return false;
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

std::shared_ptr<arrow::Array> TParquetColumnScan::Read(int64_t rows) {
    switch (Type_->id()) {
        case arrow::Type::STRING:
        case arrow::Type::LARGE_STRING:
            return ReadStrings(rows);
        default:
            return ReadDecimals(rows);
    }
}

parquet::ColumnReader& TParquetColumnScan::Reader() {
    while (!Reader_ || !Reader_->HasNext()) {
        if (NextRowGroup_ == RowGroups_.size()) {
            throw std::runtime_error("parquet column scan ran past its row groups");
        }
        auto rowGroup = File_.RowGroup(RowGroups_[NextRowGroup_++]);
        Reader_ = parquet::ColumnReader::Make(
            Descriptor_, rowGroup->GetColumnPageReader(Column_), MemoryPool_);
    }
    return *Reader_;
}

std::shared_ptr<arrow::Array> TParquetColumnScan::ReadDecimals(int64_t rows) {
    auto reader = [this]() -> parquet::ColumnReader& {
        return Reader();
    };
    const TDecimalSpec spec = DecimalSpecOf(*Descriptor_);
    const int16_t maxDef = Descriptor_->max_definition_level();
    auto values = Allocate(rows * DecimalStorageBytes(spec), MemoryPool_);
    TNulls nulls{.Rows = rows, .MemoryPool = MemoryPool_};
    auto read = [&]<typename TStorage>(TStorage* out) {
        auto rowsOf = [&]<typename TDType>(TDType, auto decode) {
            ReadRows<TDType>(rows, maxDef, reader, decode, out, nulls);
        };
        switch (Descriptor_->physical_type()) {
            case parquet::Type::INT32:
                rowsOf(parquet::Int32Type{}, [](int32_t value) { return value; });
                break;
            case parquet::Type::INT64:
                rowsOf(parquet::Int64Type{}, [](int64_t value) { return value; });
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
                throw std::runtime_error("parquet decimal scan: unsupported physical type");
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
    ReadChunks<parquet::ByteArrayType>(rows, maxDef, reader, valuesAt, nulls,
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

} // namespace NQdb
