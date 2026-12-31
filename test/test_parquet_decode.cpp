#include <gtest/gtest.h>

#include <qdb/io/parquet/column_scan.h>
#include <qdb/kernel/compiler.h>
#include <qdb/kernel/lib.h>
#include <qdb/plan/types/decimal.h>
#include <qdb/utils/module_path.h>

#include <arrow/api.h>
#include <arrow/io/api.h>
#include <arrow/util/compression.h>
#include <parquet/arrow/writer.h>
#include <parquet/column_reader.h>
#include <parquet/column_writer.h>
#include <parquet/file_reader.h>
#include <parquet/file_writer.h>
#include <parquet/metadata.h>
#include <parquet/properties.h>
#include <parquet/schema.h>

#include <qumir/codegen/llvm/llvm_initializer.h>
#include <qumir/runner/runner_llvm.h>

#include <fcntl.h>
#include <sys/mman.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <deque>
#include <filesystem>
#include <iostream>
#include <memory>
#include <optional>
#include <random>
#include <set>
#include <string>
#include <unordered_map>
#include <vector>

namespace {

// Mirrors of the decoder's structs (qdb/kernel/parquet/decode.oz); every field
// is eight bytes, so the layouts match without padding.
struct TPqBytes {
    const uint8_t* Base;
    int64_t Pos;
    int64_t End;
    int64_t Error;
};

struct TPqRle {
    const uint8_t* Base;
    int64_t Pos;
    int64_t End;
    int64_t Width;
    int64_t Left;
    int64_t Literal;
    int64_t Value;
    int64_t Bit;
};

struct TPqColumn {
    const uint8_t* Chunk;
    int64_t ChunkSize;
    int64_t Codec;
    void* Codecs;
    int64_t Type;
    int64_t MaxDef;
    int64_t MaxPageSize;
    int64_t TypeLength;
    int64_t DecimalWidth;
    int64_t Kind;
    int64_t Width;
    int64_t Status;
    int64_t Pos;
    int64_t PageLeft;
    int64_t Encoding;
    TPqBytes Plain;
    int64_t PlainBit;
    TPqRle Levels;
    TPqRle Indices;
    const uint8_t* Dict;
    int64_t DictCount;
    int64_t DictMaxLen;
    uint8_t* PageBuf;
    int64_t PageCap;
    uint8_t* DictBuf;
    int64_t DictCap;
    uint64_t* EntryBuf;
    int64_t EntryCap;
    uint32_t* LevelBuf;
    int64_t LevelCap;
    uint32_t* IndexBuf;
    int64_t IndexCap;
};

struct TPqOutput {
    uint8_t* Data;
    int64_t DataCap;
    int64_t DataSize;
    int32_t* Offsets;
    uint8_t* Mask;
    int64_t NullCount;
    int64_t Row;
};

static_assert(sizeof(TPqBytes) == 4 * 8);
static_assert(sizeof(TPqRle) == 8 * 8);
static_assert(sizeof(TPqColumn) == 49 * 8);
static_assert(sizeof(TPqOutput) == 7 * 8);

// The decoder reads whole 8- and 16-byte words past the end of a chunk.
constexpr int64_t Padding = 64;

// About four times the largest page of the TPC-H, TPC-DS and writer files checked
// (4.4 MB, a DuckDB string page); Arrow, parquet-mr and DuckDB aim at 1 MiB pages.
constexpr int64_t MaxPageSize = 16 << 20;

// parquet.thrift CompressionCodec.
constexpr int64_t CodecUncompressed = 0;
constexpr int64_t CodecSnappy = 1;
constexpr int64_t CodecZstd = 6;

// Error codes of decode.oz.
constexpr int64_t ErrorCorrupt = -1;
constexpr int64_t ErrorUnsupported = -2;
constexpr int64_t ErrorDecompress = -3;
constexpr int64_t ErrorDictionaryIndex = -4;
constexpr int64_t ErrorChunkEnded = -5;
constexpr int64_t ErrorAllocation = -6;

constexpr int64_t TypeInt64 = 2;
constexpr int64_t TypeByteArray = 6;
constexpr int64_t TypeFixedLenByteArray = 7;

void ReplaceAll(std::string& text, const std::string& from, const std::string& to) {
    for (size_t at = text.find(from); at != std::string::npos; at = text.find(from, at + to.size())) {
        text.replace(at, from.size(), to);
    }
}

// decode.oz with qdb_alloc and qdb_free renamed to the guarded heap of this test.
std::string GuardedDecoderSource() {
    auto source = NQdb::NKernel::ReadKernel("parquet", "decode.oz");
    ReplaceAll(source, "qdb_alloc", "pq_test_alloc");
    ReplaceAll(source, "qdb_free", "pq_test_free");
    source.insert(source.find("(fun qdb_parquet_decompress"),
        "(fun pq_test_alloc ((var size i64)) -> <ptr i8> (attrs extern) (block))\n"
        "(fun pq_test_free ((var ptr <ptr i8>)) -> void (attrs extern) (block))\n");
    return source;
}

// The decoder JIT-compiled once per process; its modules are found as qumirc
// finds them for the browser's module (service/parquet_reader).
struct TDecoder {
    using TBegin = int64_t (*)(TPqColumn*);
    using TDecode = int64_t (*)(TPqColumn*, TPqOutput*, int64_t);
    using TRelease = int64_t (*)(TPqColumn*);

    std::unique_ptr<NQumir::TLLVMRunner> Runner;
    TBegin Begin = nullptr;
    TDecode Decode = nullptr;
    TRelease Release = nullptr;
};

const TDecoder& Decoder() {
    static const TDecoder decoder = [] {
        auto options = NQdb::KernelRunnerOptions();
        options.NativeCode = true;
        options.ModuleSearchPaths = {(NQdb::NUtils::KernelDir() / "parquet").string()};
        TDecoder result{
            .Runner = std::make_unique<NQumir::TLLVMRunner>(options),
        };
        auto& runner = *result.Runner;
        auto program = NQdb::NKernel::ParseFunctionLibrary(runner.TypeFactory(), GuardedDecoderSource(), false);
        if (!program) {
            throw std::runtime_error(program.error().ToString());
        }
        std::string error;
        auto entries = runner.CompileKernelAst(
            NQumir::MakeIntrusive<NQumir::NAst::TBlockExpr>(NQumir::TLocation{}, std::move(*program)),
            {"pq_begin_chunk", "pq_decode", "pq_release"},
            &error);
        if (entries.empty()) {
            throw std::runtime_error(error);
        }
        result.Begin = reinterpret_cast<TDecoder::TBegin>(entries.at("pq_begin_chunk"));
        result.Decode = reinterpret_cast<TDecoder::TDecode>(entries.at("pq_decode"));
        result.Release = reinterpret_cast<TDecoder::TRelease>(entries.at("pq_release"));
        return result;
    }();
    return decoder;
}

// The decoder's allocator in this test. Every block ends at an inaccessible
// page and freed blocks stay inaccessible for a while, so an access outside the
// live blocks crashes; a chosen allocation can fail.
class TGuardedHeap {
public:
    // New blocks hold this byte, so a test can see writes into the padding.
    static constexpr uint8_t Fill = 0xA5;

    void* Allocate(int64_t size) {
        if (size < 0) {
            return nullptr;
        }
        if (FailIn_ > 0 && --FailIn_ == 0) {
            CheckColumnAtFailure();
            return nullptr;
        }
        const size_t page = static_cast<size_t>(sysconf(_SC_PAGESIZE));
        // 8-byte aligned, like the browser's qdb_alloc.
        const size_t used = (static_cast<size_t>(size) + 7) / 8 * 8;
        const size_t mapped = (used + page - 1) / page * page + page;
        auto* base = static_cast<uint8_t*>(
            mmap(nullptr, mapped, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0));
        if (base == MAP_FAILED || mprotect(base + mapped - page, page, PROT_NONE) != 0) {
            ADD_FAILURE() << "cannot map a guarded block of " << size << " bytes";
            return nullptr;
        }
        uint8_t* data = base + mapped - page - used;
        std::memset(data, Fill, used);
        Blocks_[data] = TBlock{.Base = base, .Mapped = mapped, .Size = size};
        LiveBytes_ += size;
        PeakBytes_ = std::max(PeakBytes_, LiveBytes_);
        return data;
    }

    void Free(void* ptr) {
        if (!ptr) {
            return;
        }
        const auto block = Blocks_.find(ptr);
        if (block == Blocks_.end()) {
            ADD_FAILURE() << "free of a block that is not live";
            return;
        }
        // Fresh inaccessible pages replace the block and return its memory.
        const TBlock freed = block->second;
        Blocks_.erase(block);
        LiveBytes_ -= freed.Size;
        if (mmap(freed.Base, freed.Mapped, PROT_NONE, MAP_PRIVATE | MAP_ANON | MAP_FIXED, -1, 0) == MAP_FAILED) {
            ADD_FAILURE() << "cannot unmap a freed block";
        }
        // A bounded quarantine keeps the process under the mapping count limit.
        Freed_.push_back(freed);
        if (Freed_.size() > 256) {
            munmap(Freed_.front().Base, Freed_.front().Mapped);
            Freed_.pop_front();
        }
    }

    int64_t Live() const {
        return static_cast<int64_t>(Blocks_.size());
    }

    int64_t PeakBytes() const {
        return PeakBytes_;
    }

    void ResetPeak() {
        PeakBytes_ = LiveBytes_;
    }

    // The n-th allocation from now fails. At that call every buffer the column
    // owns must be live: the browser's qdb_alloc throws there, and the host may
    // call pq_release next.
    void FailIn(int64_t n, const TPqColumn* column) {
        FailIn_ = n;
        Column_ = column;
    }

    int64_t DanglingAtFailure() const {
        return DanglingAtFailure_;
    }

private:
    struct TBlock {
        uint8_t* Base = nullptr;
        size_t Mapped = 0;
        int64_t Size = 0;
    };

    void CheckColumnAtFailure() {
        const std::array<const void*, 5> buffers = {
            Column_->PageBuf, Column_->DictBuf, Column_->EntryBuf, Column_->LevelBuf, Column_->IndexBuf};
        for (const void* buffer : buffers) {
            if (buffer && !Blocks_.contains(buffer)) {
                ++DanglingAtFailure_;
            }
        }
    }

    std::unordered_map<const void*, TBlock> Blocks_;
    std::deque<TBlock> Freed_;
    int64_t LiveBytes_ = 0;
    int64_t PeakBytes_ = 0;
    int64_t FailIn_ = 0;
    const TPqColumn* Column_ = nullptr;
    int64_t DanglingAtFailure_ = 0;
};

TGuardedHeap DecoderHeap;

// The host side of qdb_parquet_decompress: Arrow's codec over libzstd. The
// decoder decompresses SNAPPY itself.
struct TCodecs {
    std::unique_ptr<arrow::util::Codec> Zstd = arrow::util::Codec::Create(arrow::Compression::ZSTD).ValueOrDie();
};

std::optional<int64_t> ThriftCodec(arrow::Compression::type codec) {
    switch (codec) {
        case arrow::Compression::UNCOMPRESSED:
            return CodecUncompressed;
        case arrow::Compression::SNAPPY:
            return CodecSnappy;
        case arrow::Compression::ZSTD:
            return CodecZstd;
        default:
            return std::nullopt;
    }
}

} // namespace

extern "C" int64_t qdb_parquet_decompress(
    void* codecs, int64_t codec, const uint8_t* src, int64_t srcSize, uint8_t* dst, int64_t dstSize)
{
    if (codec != CodecZstd || srcSize < 0 || dstSize < 0) {
        return -1;
    }
    auto produced = static_cast<TCodecs*>(codecs)->Zstd->Decompress(srcSize, src, dstSize, dst);
    return produced.ok()
        ? *produced
        : -1;
}

extern "C" void* pq_test_alloc(int64_t size)
{
    return DecoderHeap.Allocate(size);
}

extern "C" void pq_test_free(void* ptr)
{
    DecoderHeap.Free(ptr);
}

// The native scan's entry points of snappy.oz.
extern "C" int64_t qdb_parquet_snappy_length(const uint8_t* block, int64_t size);
extern "C" int64_t qdb_parquet_snappy_page(
    const uint8_t* page, int64_t size, int64_t levels, uint8_t* out, int64_t outSize);

namespace {

bool Bit(const uint8_t* bitmap, int64_t index) {
    return (bitmap[index >> 3] >> (index & 7)) & 1;
}

// One column chunk as parquet-cpp, Arrow's Parquet reader, reads it: a row is
// valid when its definition level is the maximum; null rows hold 0 or "".
// Fixed values are zero-extended; a decimal is its storage of 8 or 16 bytes.
struct TExpectedChunk {
    std::vector<uint8_t> Valid;
    std::vector<unsigned __int128> Fixed;
    std::string Bytes;
    std::vector<int64_t> Ends;
};

template <typename TType, typename TStore>
void ReadPhysical(parquet::ColumnReader& reader, int16_t maxDef, TStore store, TExpectedChunk& out) {
    auto& typed = static_cast<parquet::TypedColumnReader<TType>&>(reader);
    constexpr int64_t batch = 4096;
    std::vector<int16_t> levels(batch);
    // Not a vector: c_type of BOOLEAN is bool.
    auto values = std::make_unique<typename TType::c_type[]>(batch);
    while (typed.HasNext()) {
        int64_t valuesRead = 0;
        const int64_t read = typed.ReadBatch(batch, levels.data(), nullptr, values.get(), &valuesRead);
        int64_t next = 0;
        for (int64_t i = 0; i < read; ++i) {
            const bool valid = maxDef == 0 || levels[i] == maxDef;
            out.Valid.push_back(valid);
            store(valid ? &values[next] : nullptr);
            next += valid ? 1 : 0;
        }
    }
}

// The bytes of the decimal storage the host has the decoder write a
// FIXED_LEN_BYTE_ARRAY column as (DecimalStorageOf); 0 when it is not a decimal.
int64_t DecimalWidth(const parquet::ColumnDescriptor& descr) {
    if (descr.physical_type() != parquet::Type::FIXED_LEN_BYTE_ARRAY
        || descr.converted_type() != parquet::ConvertedType::DECIMAL
        || descr.type_precision() < 1 || descr.type_precision() > NQdb::MaxDecimalPrecision)
    {
        return 0;
    }
    return NQdb::DecimalStorageBytes({.Precision = descr.type_precision(), .Scale = descr.type_scale()});
}

// A FIXED_LEN_BYTE_ARRAY decimal as the native engine reads it: the reference
// for the decoder is TParquetColumnScan, not a second copy of its conversion.
void ReadNativeDecimals(
    const std::string& path, parquet::ParquetFileReader& file, int rowGroup, int column, TExpectedChunk& out)
{
    const auto* descr = file.metadata()->schema()->Column(column);
    const int64_t rows = file.metadata()->RowGroup(rowGroup)->num_rows();
    NQdb::TParquetColumnScan scan(file, arrow::io::ReadableFile::Open(path).ValueOrDie(), column,
        arrow::decimal128(descr->type_precision(), descr->type_scale()), {rowGroup}, arrow::default_memory_pool());
    const auto values = scan.Read(rows).Values;
    const int64_t width = DecimalWidth(*descr);
    const uint8_t* data = values->data()->buffers[1]->data();
    for (int64_t row = 0; row < rows; ++row) {
        out.Valid.push_back(values->IsValid(row));
        unsigned __int128 bits = 0;
        std::memcpy(&bits, data + row * width, static_cast<size_t>(width));
        out.Fixed.push_back(bits);
    }
}

TExpectedChunk ReadExpected(const std::string& path, parquet::ParquetFileReader& file, int rowGroup, int column) {
    TExpectedChunk out;
    if (file.metadata()->schema()->Column(column)->physical_type() == parquet::Type::FIXED_LEN_BYTE_ARRAY) {
        ReadNativeDecimals(path, file, rowGroup, column, out);
        return out;
    }
    auto reader = file.RowGroup(rowGroup)->Column(column);
    const int16_t maxDef = reader->descr()->max_definition_level();
    auto fixed = [&]<typename T>(const T* value) {
        unsigned __int128 bits = 0;
        if (value) {
            std::memcpy(&bits, value, sizeof(T));
        }
        out.Fixed.push_back(bits);
    };
    switch (reader->descr()->physical_type()) {
        case parquet::Type::BOOLEAN:
            ReadPhysical<parquet::BooleanType>(*reader, maxDef, fixed, out);
            break;
        case parquet::Type::INT32:
            ReadPhysical<parquet::Int32Type>(*reader, maxDef, fixed, out);
            break;
        case parquet::Type::INT64:
            ReadPhysical<parquet::Int64Type>(*reader, maxDef, fixed, out);
            break;
        case parquet::Type::FLOAT:
            ReadPhysical<parquet::FloatType>(*reader, maxDef, fixed, out);
            break;
        case parquet::Type::DOUBLE:
            ReadPhysical<parquet::DoubleType>(*reader, maxDef, fixed, out);
            break;
        case parquet::Type::BYTE_ARRAY:
            ReadPhysical<parquet::ByteArrayType>(*reader, maxDef, [&](const parquet::ByteArray* value) {
                if (value) {
                    out.Bytes.append(reinterpret_cast<const char*>(value->ptr), value->len);
                }
                out.Ends.push_back(static_cast<int64_t>(out.Bytes.size()));
            }, out);
            break;
        default:
            throw std::logic_error("no expected values for " + reader->descr()->ToString());
    }
    return out;
}

// The bytes of a column chunk, read with pread from the offsets of the footer.
std::vector<uint8_t> ReadChunk(const std::string& path, const parquet::ColumnChunkMetaData& chunk) {
    int64_t start = chunk.data_page_offset();
    if (chunk.has_dictionary_page() && chunk.dictionary_page_offset() > 0
        && chunk.dictionary_page_offset() < start)
    {
        start = chunk.dictionary_page_offset();
    }
    const int64_t length = chunk.total_compressed_size();
    std::vector<uint8_t> bytes(static_cast<size_t>(length + Padding));
    const int fd = open(path.c_str(), O_RDONLY);
    if (fd < 0) {
        throw std::runtime_error("cannot open " + path);
    }
    int64_t done = 0;
    while (done < length) {
        const ssize_t got = pread(fd, bytes.data() + done, static_cast<size_t>(length - done), start + done);
        if (got <= 0) {
            close(fd);
            throw std::runtime_error("short read of a column chunk of " + path);
        }
        done += got;
    }
    close(fd);
    return bytes;
}

struct TChunkResult {
    int64_t Status = 0;
    int64_t Mismatches = 0;
    std::string FirstMismatch;
};

// Decodes rows of a chunk batchRows at a time and compares every row with
// expected; the failAt-th allocation of the decoder fails when it is not 0.
TChunkResult DecodeAndCompare(
    const std::vector<uint8_t>& chunk, TCodecs& codecs, int64_t codec, const parquet::ColumnDescriptor& descr,
    const TExpectedChunk& expected, int64_t batchRows, int64_t failAt = 0)
{
    const auto& decoder = Decoder();
    const int64_t maxDef = descr.max_definition_level();
    TPqColumn column{};
    column.Chunk = chunk.data();
    column.ChunkSize = static_cast<int64_t>(chunk.size()) - Padding;
    column.Codec = codec;
    column.Codecs = &codecs;
    column.Type = static_cast<int64_t>(descr.physical_type());
    column.MaxDef = maxDef;
    column.MaxPageSize = MaxPageSize;
    column.TypeLength = descr.type_length();
    column.DecimalWidth = DecimalWidth(descr);
    DecoderHeap.FailIn(failAt, &column);
    TChunkResult result;
    result.Status = decoder.Begin(&column);
    TPqOutput out{};
    const int64_t totalRows = static_cast<int64_t>(expected.Valid.size());
    auto mismatch = [&](int64_t row, const std::string& what) {
        if (result.Mismatches++ == 0) {
            result.FirstMismatch = "row " + std::to_string(row) + ": " + what;
        }
    };
    for (int64_t first = 0; result.Status == 0 && first < totalRows; first += batchRows) {
        const int64_t rows = std::min(batchRows, totalRows - first);
        const int64_t width = column.Kind == 1 || column.Kind == 4
            ? column.Width
            : 0;
        std::vector<uint8_t> data(static_cast<size_t>(column.Kind == 2 ? (rows + 7) / 8 : rows * width));
        std::vector<int32_t> offsets(static_cast<size_t>(rows + 1));
        std::vector<uint8_t> mask(static_cast<size_t>((rows + 7) / 8));
        if (column.Kind != 3) {
            out.Data = data.data();
            out.DataCap = static_cast<int64_t>(data.size());
        }
        out.DataSize = 0;
        out.Offsets = offsets.data();
        out.Mask = mask.data();
        out.NullCount = 0;
        out.Row = 0;
        result.Status = decoder.Decode(&column, &out, rows);
        if (result.Status != 0) {
            break;
        }
        int64_t nulls = 0;
        for (int64_t i = 0; i < rows; ++i) {
            const int64_t row = first + i;
            const bool valid = maxDef == 0 || Bit(mask.data(), i);
            nulls += valid ? 0 : 1;
            if (valid != static_cast<bool>(expected.Valid[row])) {
                mismatch(row, "validity");
                continue;
            }
            if (column.Kind == 3) {
                const int64_t begin = row == 0 ? 0 : expected.Ends[row - 1];
                const std::string_view want(expected.Bytes.data() + begin, expected.Ends[row] - begin);
                const std::string_view got(reinterpret_cast<const char*>(out.Data) + offsets[i],
                    static_cast<size_t>(offsets[i + 1] - offsets[i]));
                if (got != want) {
                    mismatch(row, "string");
                }
            } else if (column.Kind == 2) {
                if (Bit(data.data(), i) != (expected.Fixed[row] != 0)) {
                    mismatch(row, "boolean");
                }
            } else {
                unsigned __int128 got = 0;
                std::memcpy(&got, data.data() + i * width, static_cast<size_t>(width));
                if (got != expected.Fixed[row]) {
                    mismatch(row, "value");
                }
            }
        }
        if (nulls != out.NullCount) {
            mismatch(first, "null count");
        }
        if (column.Kind == 3 && offsets[0] != 0) {
            mismatch(first, "first offset");
        }
    }
    if (column.Kind == 3) {
        DecoderHeap.Free(out.Data);
    }
    decoder.Release(&column);
    DecoderHeap.FailIn(0, nullptr);
    EXPECT_EQ(DecoderHeap.Live(), 0);
    return result;
}

bool SupportedEncodings(const parquet::ColumnChunkMetaData& chunk) {
    return std::ranges::all_of(chunk.encodings(), [](parquet::Encoding::type encoding) {
        return encoding == parquet::Encoding::PLAIN || encoding == parquet::Encoding::PLAIN_DICTIONARY
            || encoding == parquet::Encoding::RLE || encoding == parquet::Encoding::RLE_DICTIONARY
            || encoding == parquet::Encoding::BIT_PACKED;
    });
}

bool SupportedType(const parquet::ColumnDescriptor& descr) {
    if (descr.physical_type() == parquet::Type::FIXED_LEN_BYTE_ARRAY) {
        return DecimalWidth(descr) > 0 && descr.type_length() <= 16;
    }
    return descr.physical_type() != parquet::Type::INT96;
}

struct TFileReport {
    int64_t RowGroups = 0;
    int64_t Rows = 0;
    int64_t Columns = 0;
    int64_t Chunks = 0;
    int64_t Values = 0;
    // Chunks the decoder refused with the unsupported code, by column.
    std::set<std::string> Unsupported;
    std::vector<std::string> Failures;
};

// Decodes every column chunk of a file and compares it with parquet-cpp. A chunk
// of an unsupported type or encoding must fail with the unsupported code.
TFileReport CheckFile(const std::string& path, int64_t batchRows) {
    TFileReport report;
    TCodecs codecs;
    auto file = parquet::ParquetFileReader::OpenFile(path);
    const auto metadata = file->metadata();
    report.RowGroups = metadata->num_row_groups();
    report.Rows = metadata->num_rows();
    report.Columns = metadata->num_columns();
    for (int rowGroup = 0; rowGroup < metadata->num_row_groups(); ++rowGroup) {
        const auto group = metadata->RowGroup(rowGroup);
        for (int c = 0; c < metadata->num_columns(); ++c) {
            const auto chunk = group->ColumnChunk(c);
            const auto* descr = metadata->schema()->Column(c);
            const std::string where = descr->path()->ToDotString() + ", row group " + std::to_string(rowGroup);
            const auto codec = ThriftCodec(chunk->compression());
            if (!codec || descr->max_repetition_level() != 0) {
                report.Failures.push_back(where + ": not a flat column with a codec of the test");
                continue;
            }
            const bool supported = SupportedType(*descr) && SupportedEncodings(*chunk);
            TExpectedChunk expected;
            if (SupportedType(*descr)) {
                expected = ReadExpected(path, *file, rowGroup, c);
            } else {
                expected.Valid.resize(static_cast<size_t>(group->num_rows()));
            }
            const auto result = DecodeAndCompare(ReadChunk(path, *chunk), codecs, *codec, *descr, expected, batchRows);
            ++report.Chunks;
            if (!supported) {
                if (result.Status != ErrorUnsupported) {
                    report.Failures.push_back(where + ": status " + std::to_string(result.Status)
                        + " for an unsupported type or encoding");
                }
                report.Unsupported.insert(descr->path()->ToDotString());
                continue;
            }
            if (result.Status != 0) {
                report.Failures.push_back(where + ": status " + std::to_string(result.Status));
            } else if (result.Mismatches > 0) {
                report.Failures.push_back(where + ": " + std::to_string(result.Mismatches)
                    + " mismatches, first at " + result.FirstMismatch);
            } else if (static_cast<int64_t>(expected.Valid.size()) != group->num_rows()) {
                report.Failures.push_back(where + ": parquet-cpp read " + std::to_string(expected.Valid.size())
                    + " rows of " + std::to_string(group->num_rows()));
            }
            report.Values += static_cast<int64_t>(expected.Valid.size());
        }
    }
    return report;
}

void ExpectFileMatches(const std::string& path, int64_t batchRows) {
    SCOPED_TRACE("batch rows " + std::to_string(batchRows));
    const auto report = CheckFile(path, batchRows);
    EXPECT_EQ(report.Unsupported, std::set<std::string>{});
    for (const auto& failure : report.Failures) {
        ADD_FAILURE() << failure;
    }
    EXPECT_EQ(report.Values, report.Rows * report.Columns);
}

std::string TempPath(const std::string& name) {
    return (std::filesystem::temp_directory_path()
        / ("qdb_parquet_decode_" + std::to_string(getpid()) + "_" + name + ".parquet")).string();
}

void Check(const arrow::Status& status) {
    if (!status.ok()) {
        throw std::runtime_error(status.ToString());
    }
}

// Every type and shape the decoder reads: required and optional columns,
// all-null columns, empty and long strings, low-cardinality strings that stay
// dictionary encoded, unique strings whose dictionary falls back to PLAIN, and
// decimals in FIXED_LEN_BYTE_ARRAY of 7, 8 and 16 bytes.
std::shared_ptr<arrow::Table> MakeTable(int64_t rows, uint32_t seed) {
    std::mt19937 random(seed);
    arrow::Int32Builder i32;
    arrow::Int32Builder i32n;
    arrow::Date32Builder date;
    arrow::UInt32Builder u32;
    arrow::Int64Builder i64;
    arrow::Int64Builder i64n;
    arrow::Int64Builder nulls;
    arrow::UInt64Builder u64;
    arrow::FloatBuilder f32n;
    arrow::DoubleBuilder f64;
    arrow::DoubleBuilder f64n;
    arrow::BooleanBuilder flag;
    arrow::BooleanBuilder flagn;
    arrow::StringBuilder mode;
    arrow::StringBuilder moden;
    arrow::StringBuilder text;
    arrow::StringBuilder unique;
    arrow::StringBuilder nullStrings;
    arrow::Decimal128Builder dec15n(arrow::decimal128(15, 2));
    arrow::Decimal128Builder dec18(arrow::decimal128(18, 2));
    arrow::Decimal128Builder dec38n(arrow::decimal128(38, 2));
    const std::vector<int64_t> prices = {199, -5, 12345678901234, 0, -999999999999999, 999999999999999};
    const __int128 limit38 = static_cast<__int128>(10000000000000000000ull) * 10000000000000000000ull;
    // Dictionary values up to 16 bytes take the decoder's single-copy path.
    const std::vector<std::string> shortModes = {"AIR", "MAIL", "SHIP", "TRUCK", "", "1-URGENT"};
    const std::vector<std::string> modes = {"AIR", "MAIL", "", "DELIVER IN PERSON",
        "TAKE BACK RETURN AND A LONG TAIL OF WORDS"};
    for (int64_t row = 0; row < rows; ++row) {
        const bool null = random() % 5 == 0;
        Check(i32.Append(static_cast<int32_t>(random())));
        Check(null ? i32n.AppendNull() : i32n.Append(static_cast<int32_t>(random() % 100)));
        Check(row % 3 == 0 ? date.AppendNull() : date.Append(static_cast<int32_t>(8000 + random() % 2000)));
        Check(u32.Append(static_cast<uint32_t>(random())));
        Check(i64.Append((static_cast<int64_t>(random()) << 32) ^ random()));
        Check(null ? i64n.AppendNull() : i64n.Append(static_cast<int64_t>(random() % 1000) - 500));
        Check(nulls.AppendNull());
        Check(u64.Append((static_cast<uint64_t>(random()) << 32) | random()));
        Check(null ? f32n.AppendNull() : f32n.Append(static_cast<float>(random() % 1000) / 8.0f));
        Check(f64.Append(static_cast<double>(random() % 10000) / 100.0));
        Check(row % 7 == 0 ? f64n.AppendNull() : f64n.Append(static_cast<double>(random()) / 7.0));
        Check(flag.Append(random() % 2 == 0));
        Check(null ? flagn.AppendNull() : flagn.Append(random() % 3 == 0));
        Check(mode.Append(modes[random() % modes.size()]));
        Check(row % 4 == 1 ? moden.AppendNull() : moden.Append(shortModes[random() % shortModes.size()]));
        std::string value(random() % 70, 'a');
        for (auto& c : value) {
            c = static_cast<char>('a' + random() % 26);
        }
        Check(text.Append(value));
        Check(unique.Append("value-" + std::to_string(row) + "-" + std::to_string(random())));
        Check(nullStrings.AppendNull());
        Check(null ? dec15n.AppendNull() : dec15n.Append(arrow::Decimal128(prices[random() % prices.size()])));
        const auto wide = static_cast<int64_t>((static_cast<uint64_t>(random()) << 32) | random());
        Check(dec18.Append(arrow::Decimal128(wide % 1000000000000000000)));
        const auto huge = static_cast<__int128>((static_cast<unsigned __int128>(wide) << 64)
            | ((static_cast<uint64_t>(random()) << 32) | random())) % limit38;
        Check(row % 6 == 2
            ? dec38n.AppendNull()
            : dec38n.Append(arrow::Decimal128(static_cast<int64_t>(huge >> 64), static_cast<uint64_t>(huge))));
    }
    std::vector<std::shared_ptr<arrow::Field>> fields;
    std::vector<std::shared_ptr<arrow::Array>> arrays;
    auto add = [&](const std::string& name, arrow::ArrayBuilder& builder, bool nullable) {
        std::shared_ptr<arrow::Array> array;
        Check(builder.Finish(&array));
        fields.push_back(arrow::field(name, array->type(), nullable));
        arrays.push_back(array);
    };
    add("i32", i32, false);
    add("i32n", i32n, true);
    add("date", date, true);
    add("u32", u32, false);
    add("i64", i64, false);
    add("i64n", i64n, true);
    add("nulls", nulls, true);
    add("u64", u64, false);
    add("f32n", f32n, true);
    add("f64", f64, false);
    add("f64n", f64n, true);
    add("flag", flag, false);
    add("flagn", flagn, true);
    add("mode", mode, false);
    add("moden", moden, true);
    add("text", text, false);
    add("unique", unique, false);
    add("null_strings", nullStrings, true);
    add("dec15n", dec15n, true);
    add("dec18", dec18, false);
    add("dec38n", dec38n, true);
    return arrow::Table::Make(arrow::schema(fields), arrays);
}

struct TWriteOptions {
    parquet::ParquetDataPageVersion PageVersion = parquet::ParquetDataPageVersion::V1;
    arrow::Compression::type Codec = arrow::Compression::ZSTD;
    bool Dictionary = true;
    int64_t RowGroupRows = 1000;
    int64_t PageBytes = 1024;
    int64_t DictionaryPageBytes = 4096;
};

void Write(const std::string& path, const arrow::Table& table, parquet::WriterProperties::Builder& properties,
    int64_t rowGroupRows)
{
    auto output = arrow::io::FileOutputStream::Open(path).ValueOrDie();
    Check(parquet::arrow::WriteTable(table, arrow::default_memory_pool(), output, rowGroupRows,
        properties.disable_write_page_index()->build()));
    Check(output->Close());
}

void Write(const std::string& path, const arrow::Table& table, const TWriteOptions& options) {
    parquet::WriterProperties::Builder properties;
    properties.data_page_version(options.PageVersion)
        ->compression(options.Codec)
        ->data_pagesize(options.PageBytes)
        ->dictionary_pagesize_limit(options.DictionaryPageBytes);
    if (!options.Dictionary) {
        properties.disable_dictionary();
    }
    Write(path, table, properties, options.RowGroupRows);
}

struct TCase {
    std::string Name;
    TWriteOptions Options;
    // The unique strings outgrow the dictionary page: their chunks have both kinds of pages.
    bool Fallback = false;
};

class ParquetDecode : public testing::TestWithParam<TCase> {};

TEST_P(ParquetDecode, MatchesParquetCpp) {
    const auto& param = GetParam();
    auto table = MakeTable(2777, 17);
    const auto path = TempPath(param.Name);
    Write(path, *table, param.Options);
    for (int64_t batchRows : {37, 1000, 1 << 20}) {
        ExpectFileMatches(path, batchRows);
    }
    if (param.Fallback) {
        auto file = parquet::ParquetFileReader::OpenFile(path);
        const auto metadata = file->metadata();
        const auto encodings = metadata->RowGroup(0)->ColumnChunk(metadata->schema()->ColumnIndex("unique"))
            ->encodings();
        EXPECT_NE(std::ranges::find(encodings, parquet::Encoding::PLAIN), encodings.end());
        EXPECT_NE(std::ranges::find(encodings, parquet::Encoding::RLE_DICTIONARY), encodings.end());
    }
    std::filesystem::remove(path);
}

// Data page v1 and v2, every codec of the test, dictionary and PLAIN.
std::vector<TCase> Layouts() {
    using V = parquet::ParquetDataPageVersion;
    std::vector<TCase> cases;
    for (auto version : {V::V1, V::V2}) {
        for (auto codec : {arrow::Compression::UNCOMPRESSED, arrow::Compression::SNAPPY, arrow::Compression::ZSTD}) {
            for (bool dictionary : {true, false}) {
                cases.push_back({
                    std::string(version == V::V1 ? "v1" : "v2") + "_" + arrow::util::Codec::GetCodecAsString(codec)
                        + "_" + (dictionary ? "dict" : "plain"),
                    TWriteOptions{.PageVersion = version, .Codec = codec, .Dictionary = dictionary},
                    dictionary,
                });
            }
        }
    }
    return cases;
}

std::vector<TCase> Cases() {
    auto cases = Layouts();
    // One page per chunk, one row group, and large dictionaries.
    cases.push_back({"single_page", TWriteOptions{
        .RowGroupRows = 1 << 20, .PageBytes = 1 << 20, .DictionaryPageBytes = 1 << 20}});
    // Row groups of two rows and a one-row tail.
    cases.push_back({"short_groups", TWriteOptions{.RowGroupRows = 2, .PageBytes = 64}});
    return cases;
}

INSTANTIATE_TEST_SUITE_P(Layouts, ParquetDecode, testing::ValuesIn(Cases()),
    [](const testing::TestParamInfo<TCase>& info) {
        return info.param.Name;
    });

// Types and encodings the decoder does not support give the unsupported code, never values.
TEST(ParquetDecodeUnsupported, TypesAndEncodings) {
    auto table = MakeTable(500, 3);
    arrow::FixedSizeBinaryBuilder fixed(arrow::fixed_size_binary(4));
    arrow::TimestampBuilder stamp(arrow::timestamp(arrow::TimeUnit::NANO), arrow::default_memory_pool());
    for (int64_t row = 0; row < table->num_rows(); ++row) {
        const auto bytes = static_cast<uint32_t>(row);
        Check(fixed.Append(reinterpret_cast<const uint8_t*>(&bytes)));
        Check(stamp.Append(row * 1000));
    }
    // A FIXED_LEN_BYTE_ARRAY that is not a decimal.
    table = table->AddColumn(table->num_columns(), arrow::field("fixed", arrow::fixed_size_binary(4)),
        std::make_shared<arrow::ChunkedArray>(fixed.Finish().ValueOrDie())).ValueOrDie();
    table = table->AddColumn(table->num_columns(), arrow::field("stamp", arrow::timestamp(arrow::TimeUnit::NANO)),
        std::make_shared<arrow::ChunkedArray>(stamp.Finish().ValueOrDie())).ValueOrDie();
    const auto path = TempPath("unsupported");
    parquet::WriterProperties::Builder properties;
    properties.disable_dictionary()
        ->encoding("i64", parquet::Encoding::DELTA_BINARY_PACKED)
        ->encoding("text", parquet::Encoding::DELTA_LENGTH_BYTE_ARRAY)
        ->encoding("unique", parquet::Encoding::DELTA_BYTE_ARRAY)
        ->encoding("f64", parquet::Encoding::BYTE_STREAM_SPLIT);
    auto output = arrow::io::FileOutputStream::Open(path).ValueOrDie();
    auto arrowProperties = parquet::ArrowWriterProperties::Builder().enable_deprecated_int96_timestamps()->build();
    Check(parquet::arrow::WriteTable(*table, arrow::default_memory_pool(), output, 1000,
        properties.build(), arrowProperties));
    Check(output->Close());

    const auto report = CheckFile(path, 128);
    for (const auto& failure : report.Failures) {
        ADD_FAILURE() << failure;
    }
    EXPECT_EQ(report.Unsupported, (std::set<std::string>{"i64", "text", "unique", "f64", "fixed", "stamp"}));
    std::filesystem::remove(path);
}

// A Thrift compact-protocol writer for hand-made page headers.
class TThriftWriter {
public:
    TThriftWriter& I32(int16_t id, int64_t value) {
        Header(id, 5);
        Varint((static_cast<uint64_t>(value) << 1) ^ static_cast<uint64_t>(value >> 63));
        return *this;
    }

    TThriftWriter& Begin(int16_t id) {
        Header(id, 12);
        Last_.push_back(0);
        return *this;
    }

    TThriftWriter& End() {
        Bytes_.push_back(0);
        Last_.pop_back();
        return *this;
    }

    std::string Finish() {
        Bytes_.push_back(0);
        return Bytes_;
    }

private:
    void Header(int16_t id, uint8_t type) {
        Bytes_.push_back(static_cast<char>(((id - Last_.back()) << 4) | type));
        Last_.back() = id;
    }

    void Varint(uint64_t value) {
        while (value >= 0x80) {
            Bytes_.push_back(static_cast<char>((value & 0x7f) | 0x80));
            value >>= 7;
        }
        Bytes_.push_back(static_cast<char>(value));
    }

    std::string Bytes_;
    std::vector<int16_t> Last_{0};
};

constexpr int64_t PageData = 0;
constexpr int64_t PageDictionary = 2;
constexpr int64_t PageDataV2 = 3;
constexpr int64_t EncodingPlain = 0;
constexpr int64_t EncodingRle = 3;
constexpr int64_t EncodingDeltaBinaryPacked = 5;
constexpr int64_t EncodingRleDictionary = 8;

struct TPage {
    int64_t Type = PageData;
    int64_t NumValues = 0;
    int64_t Encoding = EncodingPlain;
    std::string Body;
    // Overrides of the sizes the body gives.
    std::optional<int64_t> UncompressedSize;
    std::optional<int64_t> CompressedSize;
    int64_t DefLength = 0;
};

std::string EncodePage(const TPage& page) {
    TThriftWriter header;
    header.I32(1, page.Type)
        .I32(2, page.UncompressedSize.value_or(static_cast<int64_t>(page.Body.size())))
        .I32(3, page.CompressedSize.value_or(static_cast<int64_t>(page.Body.size())));
    if (page.Type == PageDictionary) {
        header.Begin(7).I32(1, page.NumValues).I32(2, page.Encoding).End();
    } else if (page.Type == PageDataV2) {
        header.Begin(8).I32(1, page.NumValues).I32(2, 0).I32(3, page.NumValues).I32(4, page.Encoding)
            .I32(5, page.DefLength).I32(6, 0).End();
    } else {
        header.Begin(5).I32(1, page.NumValues).I32(2, page.Encoding).I32(3, EncodingRle)
            .I32(4, EncodingRle).End();
    }
    return header.Finish() + page.Body;
}

std::string Le(uint64_t value, size_t bytes) {
    std::string out;
    for (size_t i = 0; i < bytes; ++i) {
        out.push_back(static_cast<char>(value >> (8 * i)));
    }
    return out;
}

// The FIXED_LEN_BYTE_ARRAY length and decimal width of a hand-made chunk.
struct TFixed {
    int64_t Length = 0;
    int64_t DecimalWidth = 0;
};

// A hand-made chunk and output buffers for batches of up to `rows` rows. The
// destructor releases the column and checks that no decoder block is left.
class THandChunk {
public:
    THandChunk(const std::string& bytes, int64_t type, int64_t maxDef, int64_t rows, int64_t codec,
        int64_t maxPageSize, TFixed fixed = {})
        : Chunk_(bytes.begin(), bytes.end())
        , Data_(static_cast<size_t>(rows * 16))
        , Offsets_(static_cast<size_t>(rows + 1))
        , Mask_(static_cast<size_t>((rows + 7) / 8))
    {
        Chunk_.resize(Chunk_.size() + Padding);
        Column_ = TPqColumn{
            .Chunk = Chunk_.data(),
            .ChunkSize = static_cast<int64_t>(bytes.size()),
            .Codec = codec,
            .Codecs = &Codecs_,
            .Type = type,
            .MaxDef = maxDef,
            .MaxPageSize = maxPageSize,
            .TypeLength = fixed.Length,
            .DecimalWidth = fixed.DecimalWidth,
        };
        Out_ = TPqOutput{
            .Data = type == TypeByteArray ? nullptr : Data_.data(),
            .DataCap = type == TypeByteArray ? 0 : static_cast<int64_t>(Data_.size()),
            .Offsets = Offsets_.data(),
            .Mask = Mask_.data(),
        };
    }

    ~THandChunk() {
        if (Column_.Type == TypeByteArray) {
            DecoderHeap.Free(Out_.Data);
        }
        Decoder().Release(&Column_);
        EXPECT_EQ(DecoderHeap.Live(), 0);
    }

    THandChunk(const THandChunk&) = delete;
    THandChunk& operator=(const THandChunk&) = delete;

    int64_t Begin() {
        return Decoder().Begin(&Column_);
    }

    // Decodes the next `rows` rows into the start of the buffers.
    int64_t Decode(int64_t rows) {
        Out_.DataSize = 0;
        Out_.NullCount = 0;
        Out_.Row = 0;
        return Decoder().Decode(&Column_, &Out_, rows);
    }

    const uint8_t* Data() const {
        return Data_.data();
    }

private:
    std::vector<uint8_t> Chunk_;
    std::vector<uint8_t> Data_;
    std::vector<int32_t> Offsets_;
    std::vector<uint8_t> Mask_;
    TCodecs Codecs_;
    TPqColumn Column_{};
    TPqOutput Out_{};
};

// Decodes `rows` rows of a hand-made chunk; returns the status of the first failing call.
int64_t DecodeChunk(const std::string& bytes, int64_t type, int64_t maxDef, int64_t rows,
    int64_t codec = CodecUncompressed, int64_t maxPageSize = MaxPageSize, TFixed fixed = {})
{
    THandChunk chunk(bytes, type, maxDef, rows, codec, maxPageSize, fixed);
    const int64_t status = chunk.Begin();
    return status != 0
        ? status
        : chunk.Decode(rows);
}

std::string Zstd(const std::string& bytes) {
    auto codec = arrow::util::Codec::Create(arrow::Compression::ZSTD).ValueOrDie();
    const auto* input = reinterpret_cast<const uint8_t*>(bytes.data());
    const auto inputSize = static_cast<int64_t>(bytes.size());
    std::string out(static_cast<size_t>(codec->MaxCompressedLen(inputSize, input)), '\0');
    const int64_t size = codec->Compress(inputSize, input, static_cast<int64_t>(out.size()),
        reinterpret_cast<uint8_t*>(out.data())).ValueOrDie();
    out.resize(static_cast<size_t>(size));
    return out;
}

std::string Int64Values(int64_t count) {
    std::string out;
    for (int64_t i = 0; i < count; ++i) {
        out += Le(static_cast<uint64_t>(i * 7), 8);
    }
    return out;
}

TEST(ParquetDecodeCorrupt, HandMadePagesAreValid) {
    // The well-formed versions of the corrupt chunks below decode.
    EXPECT_EQ(DecodeChunk(EncodePage({.NumValues = 4, .Body = Int64Values(4)}), TypeInt64, 0, 4), 0);
    const std::string dictionary = EncodePage({.Type = PageDictionary, .NumValues = 2, .Body = Int64Values(2)});
    // Bit width 1, then an RLE run of four values of 1.
    const std::string indices = std::string("\x01\x08\x01", 3);
    EXPECT_EQ(DecodeChunk(dictionary + EncodePage({.NumValues = 4, .Encoding = EncodingRleDictionary,
        .Body = indices}), TypeInt64, 0, 4), 0);
    // Definition levels of width 2 for MaxDef 2: a run of four 2s.
    EXPECT_EQ(DecodeChunk(EncodePage({.NumValues = 4, .Body = Le(2, 4) + "\x08\x02" + Int64Values(4)}),
        TypeInt64, 2, 4), 0);
}

TEST(ParquetDecodeCorrupt, DictionaryIndexOutOfRange) {
    const std::string dictionary = EncodePage({.Type = PageDictionary, .NumValues = 2, .Body = Int64Values(2)});
    // Bit width 2, then an RLE run of four values of 3 against two dictionary values.
    const std::string indices = std::string("\x02\x08\x03", 3);
    EXPECT_EQ(DecodeChunk(dictionary + EncodePage({.NumValues = 4, .Encoding = EncodingRleDictionary,
        .Body = indices}), TypeInt64, 0, 4), ErrorDictionaryIndex);
    // Indices before any dictionary page.
    EXPECT_EQ(DecodeChunk(EncodePage({.NumValues = 4, .Encoding = EncodingRleDictionary,
        .Body = std::string("\x01\x08\x00", 3)}), TypeInt64, 0, 4), ErrorDictionaryIndex);
    // A bit width above 32.
    EXPECT_EQ(DecodeChunk(dictionary + EncodePage({.NumValues = 4, .Encoding = EncodingRleDictionary,
        .Body = std::string("\x28\x08\x00", 3)}), TypeInt64, 0, 4), ErrorCorrupt);
}

TEST(ParquetDecodeCorrupt, TruncatedHeader) {
    const std::string page = EncodePage({.NumValues = 4, .Body = Int64Values(4)});
    const size_t header = page.size() - 32;
    for (size_t size = 1; size < header; ++size) {
        EXPECT_EQ(DecodeChunk(page.substr(0, size), TypeInt64, 0, 4), ErrorCorrupt) << size;
    }
    EXPECT_EQ(DecodeChunk("", TypeInt64, 0, 4), ErrorChunkEnded);
    // The body is cut short.
    EXPECT_EQ(DecodeChunk(page.substr(0, page.size() - 1), TypeInt64, 0, 4), ErrorCorrupt);
}

TEST(ParquetDecodeCorrupt, HugeDeclaredSizes) {
    const std::string values = Int64Values(4);
    // A size outside the i32 range of the header field.
    EXPECT_EQ(DecodeChunk(EncodePage({.NumValues = 4, .Body = values, .UncompressedSize = int64_t{1} << 40}),
        TypeInt64, 0, 4), ErrorCorrupt);
    EXPECT_EQ(DecodeChunk(EncodePage({.NumValues = int64_t{1} << 33, .Body = values}), TypeInt64, 0, 4),
        ErrorCorrupt);
    // A page that ends past the chunk.
    EXPECT_EQ(DecodeChunk(EncodePage({.NumValues = 4, .Body = values, .CompressedSize = 1 << 30}),
        TypeInt64, 0, 4), ErrorCorrupt);
    // More values than the page holds.
    EXPECT_EQ(DecodeChunk(EncodePage({.NumValues = 5, .Body = values}), TypeInt64, 0, 5), ErrorCorrupt);
    // A dictionary of 2^31 - 1 strings in eight bytes must not size its entry table.
    EXPECT_EQ(DecodeChunk(EncodePage({.Type = PageDictionary, .NumValues = 2147483647,
        .Body = Le(1, 4) + "a" + Le(0, 3)}) + EncodePage({.NumValues = 1, .Encoding = EncodingRleDictionary,
        .Body = std::string("\x01\x02\x00", 3)}), TypeByteArray, 0, 1), ErrorCorrupt);
    // A string longer than its page.
    EXPECT_EQ(DecodeChunk(EncodePage({.NumValues = 1, .Body = Le(1000, 4) + "abc"}), TypeByteArray, 0, 1),
        ErrorCorrupt);
    // Definition levels longer than their page.
    EXPECT_EQ(DecodeChunk(EncodePage({.NumValues = 4, .Body = Le(1000, 4) + values}), TypeInt64, 1, 4),
        ErrorCorrupt);
    // v2 definition levels longer than the page.
    EXPECT_EQ(DecodeChunk(EncodePage({.Type = PageDataV2, .NumValues = 4, .Body = values, .DefLength = 64}),
        TypeInt64, 1, 4), ErrorCorrupt);
}

// What parquet-cpp rejects as malformed.
TEST(ParquetDecodeCorrupt, MalformedLikeParquetCpp) {
    // A definition level above MaxDef: a run of four 3s for MaxDef 2.
    EXPECT_EQ(DecodeChunk(EncodePage({.NumValues = 4, .Body = Le(2, 4) + "\x08\x03" + Int64Values(4)}),
        TypeInt64, 2, 4), ErrorCorrupt);
    // A second dictionary page.
    const std::string dictionary = EncodePage({.Type = PageDictionary, .NumValues = 2, .Body = Int64Values(2)});
    EXPECT_EQ(DecodeChunk(dictionary + dictionary + EncodePage({.NumValues = 4, .Encoding = EncodingRleDictionary,
        .Body = std::string("\x01\x08\x01", 3)}), TypeInt64, 0, 4), ErrorCorrupt);
}

// A small zstd chunk that declares a large page is refused before the decoder
// allocates for it.
TEST(ParquetDecodeCorrupt, PageLargerThanTheLimit) {
    // 2^21 empty strings: an 8 MiB dictionary page and a 16 MiB entry table.
    const int64_t count = int64_t{1} << 21;
    const std::string chunk = EncodePage({.Type = PageDictionary, .NumValues = count,
            .Body = Zstd(std::string(static_cast<size_t>(count * 4), '\0')), .UncompressedSize = count * 4})
        + EncodePage({.NumValues = 1, .Encoding = EncodingRleDictionary,
            .Body = Zstd(std::string("\x01\x02\x00", 3)), .UncompressedSize = 3});
    EXPECT_LT(chunk.size(), 4096u);
    DecoderHeap.ResetPeak();
    EXPECT_EQ(DecodeChunk(chunk, TypeByteArray, 0, 1, CodecZstd, 1 << 20), ErrorCorrupt);
    EXPECT_LT(DecoderHeap.PeakBytes(), 1 << 20);
    // Under a larger limit the same chunk decodes and holds both tables.
    DecoderHeap.ResetPeak();
    EXPECT_EQ(DecodeChunk(chunk, TypeByteArray, 0, 1, CodecZstd, 16 << 20), 0);
    EXPECT_GE(DecoderHeap.PeakBytes(), count * 12);
    // A garbage page that declares 2^31 - 1 bytes.
    DecoderHeap.ResetPeak();
    EXPECT_EQ(DecodeChunk(EncodePage({.NumValues = 4, .Body = "garbage!", .UncompressedSize = 2147483647}),
        TypeInt64, 0, 4, CodecZstd), ErrorCorrupt);
    EXPECT_LT(DecoderHeap.PeakBytes(), 1 << 20);
}

// An error ends the chunk: later calls return it and touch no page state.
TEST(ParquetDecodeErrors, ErrorEndsTheChunk) {
    const std::string page = EncodePage({.NumValues = 4, .Body = Int64Values(4)});
    const std::string delta = EncodePage({.NumValues = 4, .Encoding = EncodingDeltaBinaryPacked,
        .Body = Int64Values(4)});
    THandChunk chunk(page + delta + page, TypeInt64, 0, 4, CodecUncompressed, MaxPageSize);
    ASSERT_EQ(chunk.Begin(), 0);
    EXPECT_EQ(chunk.Decode(4), 0);
    EXPECT_EQ(chunk.Decode(4), ErrorUnsupported);
    EXPECT_EQ(chunk.Decode(4), ErrorUnsupported);
}

// A failed second dictionary page left Dict pointing into the freed first one.
TEST(ParquetDecodeErrors, FailedDictionaryLeavesNoDanglingDictionary) {
    const std::string dictionary = EncodePage({.Type = PageDictionary, .NumValues = 2,
        .Body = Zstd(Int64Values(2)), .UncompressedSize = 16});
    const std::string data = EncodePage({.NumValues = 4, .Encoding = EncodingRleDictionary,
        .Body = Zstd(std::string("\x01\x08\x01", 3)), .UncompressedSize = 3});
    const std::string garbage = EncodePage({.Type = PageDictionary, .NumValues = 2, .Body = "garbage!",
        .UncompressedSize = 4096});
    THandChunk chunk(dictionary + data + garbage + data, TypeInt64, 0, 4, CodecZstd, MaxPageSize);
    ASSERT_EQ(chunk.Begin(), 0);
    EXPECT_EQ(chunk.Decode(4), 0);
    EXPECT_EQ(chunk.Decode(4), ErrorCorrupt);
    EXPECT_EQ(chunk.Decode(4), ErrorCorrupt);
}

TEST(ParquetDecodeCorrupt, ShortChunkAndBadPages) {
    const std::string page = EncodePage({.NumValues = 4, .Body = Int64Values(4)});
    EXPECT_EQ(DecodeChunk(page, TypeInt64, 0, 5), ErrorChunkEnded);
    EXPECT_EQ(DecodeChunk(EncodePage({.NumValues = 4, .Encoding = EncodingDeltaBinaryPacked,
        .Body = Int64Values(4)}), TypeInt64, 0, 4), ErrorUnsupported);
    EXPECT_EQ(DecodeChunk(page, TypeInt64, 0, 4, CodecZstd), ErrorDecompress);
    // INT96 and a FIXED_LEN_BYTE_ARRAY without a decimal width have no kind.
    EXPECT_EQ(DecodeChunk(page, 3, 0, 4), ErrorUnsupported);
    EXPECT_EQ(DecodeChunk(page, TypeFixedLenByteArray, 0, 4), ErrorUnsupported);
}

// Four decimals of 7 bytes, dictionaries of 7- and 16-byte values, each one byte short, and
// the lengths and widths the decoder refuses.
TEST(ParquetDecodeCorrupt, DecimalLengthsAndShortPages) {
    const TFixed fixed{.Length = 7, .DecimalWidth = 8};
    const std::string values(28, '\x01');
    const std::string page = EncodePage({.NumValues = 4, .Body = values});
    EXPECT_EQ(DecodeChunk(page, TypeFixedLenByteArray, 0, 4, CodecUncompressed, MaxPageSize, fixed), 0);
    const std::vector<TFixed> refused = {{-1, 8}, {0, 8}, {17, 16}, {7, 0}, {7, 4}, {7, 32}};
    for (const auto& [length, width] : refused) {
        EXPECT_EQ(DecodeChunk(page, TypeFixedLenByteArray, 0, 4, CodecUncompressed, MaxPageSize, {length, width}),
            ErrorUnsupported) << "length " << length << ", width " << width;
    }
    EXPECT_EQ(DecodeChunk(EncodePage({.NumValues = 4, .Body = values.substr(1)}), TypeFixedLenByteArray, 0, 4,
        CodecUncompressed, MaxPageSize, fixed), ErrorCorrupt);
    const std::string indices = EncodePage({.NumValues = 4, .Encoding = EncodingRleDictionary,
        .Body = std::string("\x02\x08\x01", 3)});
    for (const TFixed dictionary : {fixed, TFixed{.Length = 16, .DecimalWidth = 16}}) {
        const std::string entries(static_cast<size_t>(4 * dictionary.Length), '\x01');
        EXPECT_EQ(DecodeChunk(EncodePage({.Type = PageDictionary, .NumValues = 4, .Body = entries}) + indices,
            TypeFixedLenByteArray, 0, 4, CodecUncompressed, MaxPageSize, dictionary), 0);
        EXPECT_EQ(DecodeChunk(EncodePage({.Type = PageDictionary, .NumValues = 4, .Body = entries.substr(1)})
            + indices, TypeFixedLenByteArray, 0, 4, CodecUncompressed, MaxPageSize, dictionary), ErrorCorrupt)
            << "length " << dictionary.Length;
    }
}

// The low `length` bytes of value, big-endian.
std::string BigEndian(__int128 value, int64_t length) {
    std::string out;
    for (int64_t i = length - 1; i >= 0; --i) {
        out.push_back(static_cast<char>(static_cast<unsigned __int128>(value) >> (8 * i)));
    }
    return out;
}

// Decimals are sign-extended; an i64 keeps the low 8 bytes of a longer one, as the native reader does.
TEST(ParquetDecodeDecimal, SignExtensionAndLowBytes) {
    const __int128 big = (static_cast<__int128>(1) << 64) + 5;
    const std::vector<std::pair<int64_t, __int128>> values = {
        {1, -2}, {3, -2}, {7, 99999}, {8, -1234567890123456789}, {9, big}, {9, -big}, {16, -big}};
    for (const auto& [length, value] : values) {
        for (int64_t width : {8, 16}) {
            THandChunk chunk(EncodePage({.NumValues = 1, .Body = BigEndian(value, length)}), TypeFixedLenByteArray,
                0, 1, CodecUncompressed, MaxPageSize, {.Length = length, .DecimalWidth = width});
            ASSERT_EQ(chunk.Begin(), 0);
            ASSERT_EQ(chunk.Decode(1), 0);
            __int128 got = 0;
            std::memcpy(&got, chunk.Data(), static_cast<size_t>(width));
            const __int128 expected = width == 8
                ? static_cast<__int128>(static_cast<uint64_t>(static_cast<int64_t>(value)))
                : value;
            EXPECT_TRUE(got == expected) << "length " << length << ", width " << width;
        }
    }
}

// Every FIXED_LEN_BYTE_ARRAY length at i64 storage (precision up to 18) and, from 9 bytes on,
// at i128 storage, with random bytes: also values past the precision whose high bytes are no
// sign extension. The decoder must give what the native reader gives.
TEST(ParquetDecodeDecimal, EveryLengthMatchesTheNativeReader) {
    std::vector<std::pair<int, int>> columns;
    parquet::schema::NodeVector fields;
    for (int length = 1; length <= 16; ++length) {
        const int largest = static_cast<int>(std::floor(std::log10(2.0) * (8 * length - 1)));
        for (int precision : std::set<int>{std::min(largest, 18), largest}) {
            columns.emplace_back(length, precision);
            fields.push_back(parquet::schema::PrimitiveNode::Make(
                "d" + std::to_string(length) + "_" + std::to_string(precision), parquet::Repetition::OPTIONAL,
                parquet::Type::FIXED_LEN_BYTE_ARRAY, parquet::ConvertedType::DECIMAL, length, precision, 2));
        }
    }
    const auto schema = std::static_pointer_cast<parquet::schema::GroupNode>(
        parquet::schema::GroupNode::Make("schema", parquet::Repetition::REQUIRED, fields));
    constexpr int64_t rows = 3000;
    const auto path = TempPath("decimal_lengths");
    using V = parquet::ParquetDataPageVersion;
    for (const auto& [version, dictionary] : {std::pair{V::V1, true}, std::pair{V::V2, false}}) {
        parquet::WriterProperties::Builder properties;
        properties.data_page_version(version)->compression(arrow::Compression::SNAPPY)->data_pagesize(1024);
        if (!dictionary) {
            properties.disable_dictionary();
        }
        auto output = arrow::io::FileOutputStream::Open(path).ValueOrDie();
        auto writer = parquet::ParquetFileWriter::Open(output, schema, properties.build());
        auto* rowGroup = writer->AppendRowGroup();
        std::mt19937 random(29);
        for (const auto& [length, precision] : columns) {
            // 50 values per column, among them all zero and all one bits; every ninth row NULL.
            std::vector<std::string> patterns(50);
            for (auto& pattern : patterns) {
                for (int i = 0; i < length; ++i) {
                    pattern.push_back(static_cast<char>(random()));
                }
            }
            patterns[0].assign(static_cast<size_t>(length), '\0');
            patterns[1].assign(static_cast<size_t>(length), '\xff');
            std::vector<parquet::FixedLenByteArray> values;
            std::vector<int16_t> levels;
            for (int64_t row = 0; row < rows; ++row) {
                levels.push_back(row % 9 == 4 ? 0 : 1);
                if (levels.back() == 1) {
                    values.emplace_back(reinterpret_cast<const uint8_t*>(patterns[random() % patterns.size()].data()));
                }
            }
            static_cast<parquet::FixedLenByteArrayWriter*>(rowGroup->NextColumn())
                ->WriteBatch(rows, levels.data(), nullptr, values.data());
        }
        writer->Close();
        Check(output->Close());
        ExpectFileMatches(path, 100);
    }
    std::filesystem::remove(path);
}

// A buffer followed by an inaccessible page: an access past its end crashes the test.
class TGuardedBuffer {
public:
    explicit TGuardedBuffer(size_t size)
        : PageSize_(static_cast<size_t>(sysconf(_SC_PAGESIZE)))
        , Mapped_((size + PageSize_ - 1) / PageSize_ * PageSize_ + PageSize_)
    {
        Base_ = static_cast<uint8_t*>(mmap(nullptr, Mapped_, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0));
        if (Base_ == MAP_FAILED || mprotect(Base_ + Mapped_ - PageSize_, PageSize_, PROT_NONE) != 0) {
            throw std::runtime_error("cannot map a guarded buffer");
        }
        Data_ = Base_ + Mapped_ - PageSize_ - size;
    }

    ~TGuardedBuffer() {
        munmap(Base_, Mapped_);
    }

    TGuardedBuffer(const TGuardedBuffer&) = delete;
    TGuardedBuffer& operator=(const TGuardedBuffer&) = delete;

    uint8_t* Data() const {
        return Data_;
    }

private:
    size_t PageSize_;
    size_t Mapped_;
    uint8_t* Base_ = nullptr;
    uint8_t* Data_ = nullptr;
};

// A file of every layout with small pages, and its chunks in row group 0.
struct TLayoutFile {
    std::string Path;
    std::unique_ptr<parquet::ParquetFileReader> File;
    int64_t Codec = 0;
};

TLayoutFile WriteLayout(const TCase& layout, const arrow::Table& table) {
    auto options = layout.Options;
    options.RowGroupRows = table.num_rows();
    options.PageBytes = 512;
    options.DictionaryPageBytes = 2048;
    TLayoutFile result{.Path = TempPath("layout_" + layout.Name), .Codec = *ThriftCodec(options.Codec)};
    Write(result.Path, table, options);
    result.File = parquet::ParquetFileReader::OpenFile(result.Path);
    return result;
}

// Random byte changes of the chunks of every layout, decoded in random batches:
// every call ends with 0 or an error code that later calls repeat, nothing is
// read or written outside the chunk's padding, the rows' buffers and the
// decoder's live blocks, and pq_release leaves no block behind.
TEST(ParquetDecodeCorrupt, MutatedChunksStayInBounds) {
    auto table = MakeTable(600, 11);
    const auto& decoder = Decoder();
    TCodecs codecs;
    std::mt19937 random(5);
    for (const auto& layout : Layouts()) {
        SCOPED_TRACE(layout.Name);
        const auto file = WriteLayout(layout, *table);
        const auto metadata = file.File->metadata();
        for (int c = 0; c < metadata->num_columns(); ++c) {
            const auto* descr = metadata->schema()->Column(c);
            const auto original = ReadChunk(file.Path, *metadata->RowGroup(0)->ColumnChunk(c));
            const size_t size = original.size() - Padding;
            const bool strings = descr->physical_type() == parquet::Type::BYTE_ARRAY;
            const int64_t width = descr->physical_type() == parquet::Type::FIXED_LEN_BYTE_ARRAY
                ? DecimalWidth(*descr)
                : descr->physical_type() == parquet::Type::INT32 || descr->physical_type() == parquet::Type::FLOAT
                ? 4
                : 8;
            for (int attempt = 0; attempt < 300; ++attempt) {
                TGuardedBuffer chunk(size + Padding);
                std::memcpy(chunk.Data(), original.data(), original.size());
                for (int flips = 1 + random() % 4; flips > 0; --flips) {
                    chunk.Data()[random() % size] = static_cast<uint8_t>(random());
                }
                TPqColumn column{
                    .Chunk = chunk.Data(),
                    .ChunkSize = static_cast<int64_t>(size),
                    .Codec = file.Codec,
                    .Codecs = &codecs,
                    .Type = static_cast<int64_t>(descr->physical_type()),
                    .MaxDef = descr->max_definition_level(),
                    .MaxPageSize = MaxPageSize,
                    .TypeLength = descr->type_length(),
                    .DecimalWidth = DecimalWidth(*descr),
                };
                ASSERT_EQ(decoder.Begin(&column), 0);
                int64_t status = 0;
                for (int64_t row = 0; status == 0 && row < table->num_rows();) {
                    const int64_t rows = std::min<int64_t>(1 + random() % 700, table->num_rows() - row);
                    // Exactly the rows' bytes, so a write past them crashes.
                    const int64_t dataBytes = descr->physical_type() == parquet::Type::BOOLEAN
                        ? (rows + 7) / 8
                        : rows * width;
                    TGuardedBuffer data(static_cast<size_t>(dataBytes));
                    TGuardedBuffer offsets(static_cast<size_t>((rows + 1) * 4));
                    TGuardedBuffer mask(static_cast<size_t>((rows + 7) / 8));
                    // String storage is the decoder's: each batch starts without it.
                    TPqOutput out{
                        .Data = strings ? nullptr : data.Data(),
                        .DataCap = strings ? 0 : dataBytes,
                        .Offsets = reinterpret_cast<int32_t*>(offsets.Data()),
                        .Mask = mask.Data(),
                    };
                    status = decoder.Decode(&column, &out, rows);
                    if (strings) {
                        DecoderHeap.Free(out.Data);
                    }
                    row += rows;
                }
                EXPECT_TRUE(status <= 0 && status >= -7) << status;
                if (status != 0) {
                    // No buffers: a call after an error must not touch them.
                    TPqOutput none{};
                    EXPECT_EQ(decoder.Decode(&column, &none, 1), status);
                }
                decoder.Release(&column);
                ASSERT_EQ(DecoderHeap.Live(), 0);
            }
        }
        std::filesystem::remove(file.Path);
    }
}

// Every allocation of the decoder fails in turn: the decode ends with -6,
// the column owns only live buffers at the failing call, and pq_release frees
// them all.
TEST(ParquetDecodeAllocation, FailuresGiveTheAllocationCode) {
    auto table = MakeTable(600, 13);
    TCodecs codecs;
    int64_t failures = 0;
    for (const auto& layout : Layouts()) {
        SCOPED_TRACE(layout.Name);
        const auto file = WriteLayout(layout, *table);
        const auto metadata = file.File->metadata();
        for (int c = 0; c < metadata->num_columns(); ++c) {
            const auto* descr = metadata->schema()->Column(c);
            const auto chunk = ReadChunk(file.Path, *metadata->RowGroup(0)->ColumnChunk(c));
            const auto expected = ReadExpected(file.Path, *file.File, 0, c);
            for (int64_t failAt = 1; failAt <= 12; ++failAt) {
                const auto result = DecodeAndCompare(chunk, codecs, file.Codec, *descr, expected, 100, failAt);
                EXPECT_TRUE(result.Status == 0 || result.Status == ErrorAllocation)
                    << descr->name() << ", allocation " << failAt << ": status " << result.Status;
                EXPECT_EQ(result.Mismatches, 0) << descr->name() << ": " << result.FirstMismatch;
                failures += result.Status == ErrorAllocation ? 1 : 0;
            }
        }
        std::filesystem::remove(file.Path);
    }
    EXPECT_GT(failures, 0);
    EXPECT_EQ(DecoderHeap.DanglingAtFailure(), 0);
}

// A raw Snappy stream written element by element, and the bytes it decompresses to.
class TSnappyWriter {
public:
    // A literal with its length in the tag (up to 60 bytes) or in 1 to 4 bytes after it.
    TSnappyWriter& Literal(const std::string& bytes, size_t lengthBytes = 0) {
        const uint64_t code = bytes.size() - 1;
        if (lengthBytes == 0) {
            Elements_.push_back(static_cast<char>(code << 2));
        } else {
            Elements_.push_back(static_cast<char>((59 + lengthBytes) << 2));
            Elements_ += Le(code, lengthBytes);
        }
        Elements_ += bytes;
        Output_ += bytes;
        return *this;
    }

    // A copy of length bytes from offset bytes back with 1, 2 or 4 offset
    // bytes: copy-1 takes lengths 4..11 and offsets below 2048, the others
    // lengths 1..64.
    TSnappyWriter& Copy(size_t offsetBytes, int64_t offset, int64_t length) {
        if (offsetBytes == 1) {
            Elements_.push_back(static_cast<char>(1 | ((length - 4) << 2) | ((offset >> 8) << 5)));
            Elements_.push_back(static_cast<char>(offset));
        } else {
            Elements_.push_back(static_cast<char>((offsetBytes == 2 ? 2 : 3) | ((length - 1) << 2)));
            Elements_ += Le(static_cast<uint64_t>(offset), offsetBytes);
        }
        for (int64_t i = 0; i < length; ++i) {
            Output_.push_back(Output_[Output_.size() - static_cast<size_t>(offset)]);
        }
        return *this;
    }

    // Element bytes that do not change the output, for corrupt streams.
    TSnappyWriter& Raw(const std::string& bytes) {
        Elements_ += bytes;
        return *this;
    }

    // The varint of the declared length, by default the output's, then the elements.
    std::string Stream(std::optional<uint64_t> declared = std::nullopt) const {
        std::string out;
        for (uint64_t value = declared.value_or(Output_.size());; value >>= 7) {
            out.push_back(static_cast<char>(value < 0x80 ? value : (value & 0x7f) | 0x80));
            if (value < 0x80) {
                break;
            }
        }
        return out + Elements_;
    }

    const std::string& Output() const {
        return Output_;
    }

private:
    std::string Elements_;
    std::string Output_;
};

// The snappy library's output for a stream that decompresses to exactly size bytes.
std::optional<std::string> SnappyLibrary(const std::string& stream, size_t size) {
    static const auto codec = arrow::util::Codec::Create(arrow::Compression::SNAPPY).ValueOrDie();
    std::string out(size, '\0');
    auto produced = codec->Decompress(static_cast<int64_t>(stream.size()),
        reinterpret_cast<const uint8_t*>(stream.data()), static_cast<int64_t>(size),
        reinterpret_cast<uint8_t*>(out.data()));
    if (!produced.ok() || *produced != static_cast<int64_t>(size)) {
        return std::nullopt;
    }
    return out;
}

std::string SnappyCompress(const std::string& bytes) {
    static const auto codec = arrow::util::Codec::Create(arrow::Compression::SNAPPY).ValueOrDie();
    const auto* input = reinterpret_cast<const uint8_t*>(bytes.data());
    const auto inputSize = static_cast<int64_t>(bytes.size());
    std::string out(static_cast<size_t>(codec->MaxCompressedLen(inputSize, input)), '\0');
    const int64_t size = codec->Compress(inputSize, input, static_cast<int64_t>(out.size()),
        reinterpret_cast<uint8_t*>(out.data())).ValueOrDie();
    out.resize(static_cast<size_t>(size));
    return out;
}

// A SNAPPY data page of size / 8 INT64 values.
std::string SnappyPage(const std::string& stream, size_t size) {
    return EncodePage({.NumValues = static_cast<int64_t>(size / 8), .Body = stream,
        .UncompressedSize = static_cast<int64_t>(size)});
}

struct TSnappyResult {
    int64_t Status = 0;
    std::string Values;
};

// Decodes rows INT64 values of a chunk of SNAPPY pages. Snappy touches nothing
// past either end: an inaccessible page follows the chunk, and the page
// buffer's padding must keep the heap's fill.
TSnappyResult DecodeSnappyChunk(const std::string& bytes, int64_t rows) {
    TGuardedBuffer chunk(bytes.size());
    std::memcpy(chunk.Data(), bytes.data(), bytes.size());
    TCodecs codecs;
    TPqColumn column{
        .Chunk = chunk.Data(),
        .ChunkSize = static_cast<int64_t>(bytes.size()),
        .Codec = CodecSnappy,
        .Codecs = &codecs,
        .Type = TypeInt64,
        .MaxPageSize = MaxPageSize,
    };
    TSnappyResult result{.Values = std::string(static_cast<size_t>(rows * 8), '\0')};
    std::vector<int32_t> offsets(static_cast<size_t>(rows + 1));
    TPqOutput out{
        .Data = reinterpret_cast<uint8_t*>(result.Values.data()),
        .DataCap = rows * 8,
        .Offsets = offsets.data(),
    };
    const auto& decoder = Decoder();
    result.Status = decoder.Begin(&column);
    if (result.Status == 0) {
        result.Status = decoder.Decode(&column, &out, rows);
    }
    if (column.PageBuf) {
        const uint8_t* padding = column.PageBuf + column.PageCap;
        EXPECT_TRUE(std::all_of(padding, padding + Padding,
            [](uint8_t byte) { return byte == TGuardedHeap::Fill; }));
    }
    decoder.Release(&column);
    EXPECT_EQ(DecoderHeap.Live(), 0);
    return result;
}

// The stream of writer, padded to whole INT64 values, decodes as one SNAPPY
// page to the writer's output, which the snappy library also gives.
void ExpectSnappyDecodes(TSnappyWriter writer) {
    if (const size_t tail = writer.Output().size() % 8; tail != 0) {
        writer.Literal(std::string(8 - tail, 'p'));
    }
    const auto stream = writer.Stream();
    const auto& output = writer.Output();
    ASSERT_TRUE(SnappyLibrary(stream, output.size()) == output);
    const auto result = DecodeSnappyChunk(SnappyPage(stream, output.size()), static_cast<int64_t>(output.size() / 8));
    ASSERT_EQ(result.Status, 0);
    EXPECT_TRUE(result.Values == output);
}

std::string RandomBytes(std::mt19937& random, size_t size) {
    std::string out(size, '\0');
    for (auto& c : out) {
        c = static_cast<char>(random());
    }
    return out;
}

// Every length form of a literal: in the tag, and in 1 to 4 bytes after it,
// also where a shorter form would do.
TEST(ParquetDecodeSnappy, LiteralLengthForms) {
    std::mt19937 random(23);
    const std::vector<std::pair<size_t, size_t>> literals = {
        {1, 0}, {7, 0}, {15, 0}, {16, 0}, {17, 0}, {59, 0}, {60, 0},
        {61, 1}, {255, 1}, {256, 1}, {5, 1},
        {257, 2}, {65535, 2}, {65536, 2}, {9, 2},
        {65537, 3}, {100000, 3}, {1, 3},
        {70000, 4}, {33, 4},
    };
    TSnappyWriter all;
    for (const auto& [length, lengthBytes] : literals) {
        SCOPED_TRACE("literal of " + std::to_string(length) + ", " + std::to_string(lengthBytes) + " length bytes");
        const auto bytes = RandomBytes(random, length);
        ExpectSnappyDecodes(TSnappyWriter().Literal(bytes, lengthBytes));
        all.Literal(bytes, lengthBytes);
    }
    ExpectSnappyDecodes(all);
}

// Copies with 1, 2 and 4 offset bytes at their largest offsets and lengths,
// and overlapping copies whose offset is below their length, down to runs
// of one byte.
TEST(ParquetDecodeSnappy, Copies) {
    std::mt19937 random(29);
    TSnappyWriter writer;
    writer.Literal(RandomBytes(random, 70000), 3);
    for (int64_t offset : {1, 2, 3, 7, 8, 15, 16, 17, 31, 255, 256, 2047}) {
        for (int64_t length : {4, 7, 11}) {
            writer.Copy(1, offset, length);
        }
        writer.Literal("x");
    }
    for (int64_t offset : {1, 2, 5, 8, 15, 16, 17, 40, 65535}) {
        for (int64_t length : {1, 2, 15, 16, 17, 63, 64}) {
            writer.Copy(2, offset, length);
        }
        writer.Literal(RandomBytes(random, 3));
    }
    for (int64_t offset : {1, 16, 65535, 65536, 70000}) {
        for (int64_t length : {1, 16, 64}) {
            writer.Copy(4, offset, length);
        }
    }
    // A run of one byte, as a compressor writes a run of zeros.
    writer.Literal(std::string(1, '\0'));
    for (int i = 0; i < 100; ++i) {
        writer.Copy(2, 1, 64);
    }
    // The whole output so far, from its first byte.
    writer.Copy(4, static_cast<int64_t>(writer.Output().size()), 64);
    ExpectSnappyDecodes(writer);
    // At the end of a page other code decodes a copy, which writes nothing past it.
    for (int64_t offset : {1, 2, 5, 8, 15, 16, 17, 40}) {
        ExpectSnappyDecodes(TSnappyWriter().Literal(RandomBytes(random, 72), 1).Copy(2, offset, 64));
    }
}

// An empty SNAPPY page, then one with a value.
TEST(ParquetDecodeSnappy, EmptyPage) {
    const std::string empty = EncodePage({.NumValues = 0, .Body = TSnappyWriter().Stream(), .UncompressedSize = 0});
    const auto value = TSnappyWriter().Literal(Le(42, 8));
    const auto result = DecodeSnappyChunk(empty + SnappyPage(value.Stream(), 8), 1);
    ASSERT_EQ(result.Status, 0);
    EXPECT_EQ(result.Values, Le(42, 8));
}

// Corrupt streams fail with the decompression code and touch nothing outside
// the chunk and the page buffer; the snappy library rejects them too.
TEST(ParquetDecodeSnappy, CorruptStreamsFail) {
    const std::string eight = "01234567";
    const auto full = TSnappyWriter().Literal(eight + eight);
    const auto half = TSnappyWriter().Literal(eight);
    // The varint 16, then the elements.
    const std::string header = "\x10";
    struct TCorrupt {
        std::string Name;
        std::string Stream;
        size_t Size = 16;
    };
    std::vector<TCorrupt> streams = {
        {"truncated varint", "\x90"},
        {"six-byte varint before a full page", std::string("\x90\x80\x80\x80\x80\x00", 6) + "\x3c" + eight + eight},
        {"declared length below the page", full.Stream(8)},
        {"declared length above the page", full.Stream(24)},
        {"declared length past 32 bits", full.Stream((uint64_t{1} << 32) + 16)},
        {"output ends early", half.Stream(16)},
        {"truncated literal", header + "\x3c" + "0123456789"},
        {"truncated literal length", header + "\xf4" + "\x0f"},
        {"literal past the page", TSnappyWriter(half).Raw("\x3c" + eight + eight).Stream(16)},
        {"literal past the page and its padding", header + "\xf0\x63" + std::string(100, 'x')},
        {"literal of 2^32 bytes", header + "\xfc\xff\xff\xff\xff" + eight + eight},
        {"element after the full page", TSnappyWriter(full).Raw(std::string("\x00x", 2)).Stream()},
        {"copy-1 offset 0", TSnappyWriter(half).Raw(std::string("\x11\x00", 2)).Stream(16)},
        {"copy-2 offset 0", TSnappyWriter(half).Raw(std::string("\x1e\x00\x00", 3)).Stream(16)},
        {"copy-4 offset 0", TSnappyWriter(half).Raw(std::string("\x1f\x00\x00\x00\x00", 5)).Stream(16)},
        {"copy from before the output", TSnappyWriter(half).Raw(std::string("\x1e\x09\x00", 3)).Stream(16)},
        {"copy from before the output, far from the end of the page",
            TSnappyWriter(half).Raw(std::string("\x1e\x09\x00", 3)).Literal(std::string(104, 'q'), 1).Stream(120), 120},
        {"copy-4 offset 2^32 - 1", TSnappyWriter(half).Raw("\x1f\xff\xff\xff\xff").Stream(16)},
        {"copy past the page", TSnappyWriter(half).Raw(std::string("\x3e\x08\x00", 3)).Stream(16)},
        {"copies past the page and its padding", TSnappyWriter(half).Raw(std::string("\xfe\x08\x00\xfe\x08\x00", 6)).Stream(16)},
        // A zero offset byte after the stream would complete the page.
        {"truncated copy-1", std::string("\x88\x02\xf0\xff", 4) + std::string(256, 'q') + "\x31", 264},
        {"truncated copy-2", TSnappyWriter(half).Raw("\x1e\x08").Stream(16)},
        {"truncated copy-4", TSnappyWriter(half).Raw(std::string("\x1f\x08\x00\x00", 4)).Stream(16)},
    };
    // The longest literal and copies of the fast loop near the end of a page whose stream goes on. A copy that
    // repeats itself writes the most past its own end.
    for (size_t left = 1; left <= 80; ++left) {
        const auto at = " " + std::to_string(left) + " bytes before the end of the page";
        const auto start = TSnappyWriter().Literal(std::string(160 - left, 'q'), 1);
        const std::string next(100, 'x');
        streams.push_back({"literal" + at,
            TSnappyWriter(start).Literal(std::string(60, 'r')).Literal(next, 1).Stream(160), 160});
        for (int64_t offset : {1, 2, 3, 7, 8, 64}) {
            streams.push_back({"copy from " + std::to_string(offset) + " back" + at,
                TSnappyWriter(start).Copy(2, offset, 64).Literal(next, 1).Stream(160), 160});
        }
    }
    for (const auto& [name, stream, size] : streams) {
        SCOPED_TRACE(name);
        EXPECT_FALSE(SnappyLibrary(stream, size).has_value());
        EXPECT_EQ(DecodeSnappyChunk(SnappyPage(stream, size), static_cast<int64_t>(size / 8)).Status,
            ErrorDecompress);
    }
    // The well-formed neighbours of the corrupt streams decode.
    ExpectSnappyDecodes(full);
    ExpectSnappyDecodes(TSnappyWriter(half).Copy(1, 8, 8));
    ExpectSnappyDecodes(TSnappyWriter(half).Copy(2, 8, 8));
    ExpectSnappyDecodes(TSnappyWriter(half).Copy(4, 8, 8));
}

// Sizes that the scan takes from a file: levels longer than their page or its output, and a dictionary
// block of more than 2^31 - 1 bytes.
TEST(ParquetDecodeSnappy, ScanRefusesFalseSizes) {
    TGuardedBuffer eight(8);
    TGuardedBuffer sixteen(16);
    EXPECT_LT(qdb_parquet_snappy_page(eight.Data(), 8, 9, sixteen.Data(), 16), 0);
    EXPECT_LT(qdb_parquet_snappy_page(sixteen.Data(), 16, 9, eight.Data(), 8), 0);
    const uint8_t huge[] = {0x80, 0x80, 0x80, 0x80, 0x08};
    EXPECT_LT(qdb_parquet_snappy_length(huge, sizeof(huge)), 0);
}

// Bytes with repeats at every distance, as the snappy library compresses
// them into copies with 1 and 2 offset bytes.
std::string Repetitive(std::mt19937& random, size_t size) {
    std::string out;
    while (out.size() < size) {
        if (out.size() < 16 || random() % 3 == 0) {
            out += RandomBytes(random, 1 + random() % 40);
            continue;
        }
        const size_t distances[] = {1 + random() % 4, 1 + random() % 20, 1 + random() % 2048, 1 + random() % 70000};
        const size_t offset = std::min(distances[random() % 4], out.size());
        for (size_t length = 1 + random() % 100; length > 0; --length) {
            out.push_back(out[out.size() - offset]);
        }
    }
    out.resize(size / 8 * 8);
    return out;
}

// Streams of the snappy library decode to their input; after random byte
// changes or a cut, they decode exactly when the library accepts them, to
// what it gives, and fail with the decompression code otherwise.
TEST(ParquetDecodeSnappy, MatchesTheSnappyLibrary) {
    std::mt19937 random(31);
    int64_t accepted = 0;
    int64_t rejected = 0;
    for (size_t size : {8, 64, 1000, 4096, 65536, 70000, 300000}) {
        SCOPED_TRACE("size " + std::to_string(size));
        const auto input = Repetitive(random, size);
        const auto stream = SnappyCompress(input);
        const auto rows = static_cast<int64_t>(input.size() / 8);
        const auto clean = DecodeSnappyChunk(SnappyPage(stream, input.size()), rows);
        ASSERT_EQ(clean.Status, 0);
        ASSERT_TRUE(clean.Values == input);
        for (int attempt = 0; attempt < 400; ++attempt) {
            auto changed = stream;
            if (attempt % 8 == 0) {
                changed.resize(random() % changed.size());
            } else {
                for (int flips = 1 + random() % 3; flips > 0; --flips) {
                    changed[random() % changed.size()] = static_cast<char>(random());
                }
            }
            const auto expected = SnappyLibrary(changed, input.size());
            const auto result = DecodeSnappyChunk(SnappyPage(changed, input.size()), rows);
            if (expected) {
                ++accepted;
                ASSERT_EQ(result.Status, 0) << attempt;
                ASSERT_TRUE(result.Values == *expected) << attempt;
            } else {
                ++rejected;
                ASSERT_EQ(result.Status, ErrorDecompress) << attempt;
            }
        }
    }
    EXPECT_GT(accepted, 0);
    EXPECT_GT(rejected, 0);
}

// Set by --files=: Parquet files and directories of them, separated by ':'.
std::string FilesArg;

// Opt-in: every column chunk of the --files is decoded and compared with parquet-cpp.
TEST(ParquetDecodeFiles, MatchParquetCpp) {
    if (FilesArg.empty()) {
        GTEST_SKIP() << "needs --files";
    }
    std::vector<std::string> paths;
    std::string_view rest(FilesArg);
    while (!rest.empty()) {
        const auto colon = rest.find(':');
        const std::filesystem::path entry(rest.substr(0, colon));
        rest = colon == std::string_view::npos
            ? std::string_view()
            : rest.substr(colon + 1);
        if (std::filesystem::is_directory(entry)) {
            for (const auto& file : std::filesystem::directory_iterator(entry)) {
                if (file.path().extension() == ".parquet") {
                    paths.push_back(file.path().string());
                }
            }
        } else {
            paths.push_back(entry.string());
        }
    }
    std::ranges::sort(paths);
    for (const auto& path : paths) {
        const auto report = CheckFile(path, 65536);
        std::cout << path << ": " << report.RowGroups << " row groups, " << report.Columns << " columns, "
                  << report.Rows << " rows, " << report.Chunks << " chunks, " << report.Values << " values compared";
        if (!report.Unsupported.empty()) {
            std::cout << "; unsupported:";
            for (const auto& column : report.Unsupported) {
                std::cout << " " << column;
            }
        }
        std::cout << "; " << report.Failures.size() << " failures\n";
        for (const auto& failure : report.Failures) {
            ADD_FAILURE() << path << ": " << failure;
        }
    }
}

} // namespace

int main(int argc, char** argv) {
    ::testing::InitGoogleTest(&argc, argv);
    const std::string flag = "--files=";
    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        if (arg.rfind(flag, 0) == 0) {
            FilesArg = arg.substr(flag.size());
        }
    }
    NQumir::NCodeGen::TLLVMInitializer llvmInit;
    return RUN_ALL_TESTS();
}
