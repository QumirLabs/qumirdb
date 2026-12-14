#include <gtest/gtest.h>

#include <qdb/kernel/compiler.h>
#include <qdb/kernel/lib.h>
#include <qdb/kernel/query_modules.h>
#include <qdb/modules/qumirdb_runtime.h>

#include <arrow/api.h>
#include <arrow/io/api.h>
#include <arrow/util/compression.h>
#include <parquet/arrow/writer.h>
#include <parquet/column_reader.h>
#include <parquet/file_reader.h>
#include <parquet/metadata.h>
#include <parquet/properties.h>

#include <llvm/Object/ObjectFile.h>
#include <llvm/Support/MemoryBuffer.h>

#include <qumir/codegen/llvm/llvm_initializer.h>
#include <qumir/runner/runner_llvm.h>

#include <fcntl.h>
#include <sys/mman.h>
#include <unistd.h>

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <iostream>
#include <memory>
#include <optional>
#include <random>
#include <set>
#include <string>
#include <vector>

#include "test_types.h"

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
    int64_t Kind;
    int64_t Width;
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
static_assert(sizeof(TPqColumn) == 45 * 8);
static_assert(sizeof(TPqOutput) == 7 * 8);

// The decoder reads whole 8- and 16-byte words past the end of a chunk.
constexpr int64_t Padding = 64;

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

const std::vector<std::string> Entrypoints = {"pq_begin_chunk", "pq_decode", "pq_release"};

// The statements of decode.oz, type declarations first as in a source file.
NQumir::NAst::TExprPtr DecoderProgram() {
    auto library = NQdb::NKernel::ParseFunctionLibrary(
        NQdb::TestTypes(), NQdb::NKernel::ReadKernel("parquet", "decode.oz"), false);
    if (!library) {
        throw std::runtime_error(library.error().ToString());
    }
    std::stable_partition(library->begin(), library->end(), [](const auto& stmt) {
        return static_cast<bool>(NQumir::NAst::TMaybeNode<NQumir::NAst::TTypeDeclStmt>(stmt));
    });
    return NQumir::MakeIntrusive<NQumir::NAst::TBlockExpr>(NQumir::TLocation{}, std::move(*library));
}

// The decoder JIT-compiled once per process, as the kernel pipeline compiles kernels.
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
        TDecoder result{
            .Runner = std::make_unique<NQumir::TLLVMRunner>(options, nullptr, &NQdb::TestTypes()),
        };
        NQdb::NKernel::TQueryModules modules(NQdb::TestTypes(), NQdb::TestModuleBase());
        auto entries = NQdb::CompileKernelAst(*result.Runner, modules, {.Ast = DecoderProgram()}, Entrypoints);
        if (!entries) {
            throw std::runtime_error(entries.error().what());
        }
        result.Begin = reinterpret_cast<TDecoder::TBegin>(entries->at("pq_begin_chunk"));
        result.Decode = reinterpret_cast<TDecoder::TDecode>(entries->at("pq_decode"));
        result.Release = reinterpret_cast<TDecoder::TRelease>(entries->at("pq_release"));
        return result;
    }();
    return decoder;
}

// The host side of qdb_parquet_decompress: Arrow's codecs over libzstd and snappy.
struct TCodecs {
    std::unique_ptr<arrow::util::Codec> Snappy = arrow::util::Codec::Create(arrow::Compression::SNAPPY).ValueOrDie();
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
    auto* context = static_cast<TCodecs*>(codecs);
    arrow::util::Codec* impl = nullptr;
    if (codec == CodecSnappy) {
        impl = context->Snappy.get();
    } else if (codec == CodecZstd) {
        impl = context->Zstd.get();
    }
    if (!impl || srcSize < 0 || dstSize < 0) {
        return -1;
    }
    auto produced = impl->Decompress(srcSize, src, dstSize, dst);
    return produced.ok()
        ? *produced
        : -1;
}

namespace {

bool Bit(const uint8_t* bitmap, int64_t index) {
    return (bitmap[index >> 3] >> (index & 7)) & 1;
}

// One column chunk as parquet-cpp, Arrow's Parquet reader, reads it: a row is
// valid when its definition level is the maximum; null rows hold 0 or "".
struct TExpectedChunk {
    std::vector<uint8_t> Valid;
    std::vector<uint64_t> Fixed;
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

TExpectedChunk ReadExpected(parquet::ParquetFileReader& file, int rowGroup, int column) {
    TExpectedChunk out;
    auto reader = file.RowGroup(rowGroup)->Column(column);
    const int16_t maxDef = reader->descr()->max_definition_level();
    auto fixed = [&]<typename T>(const T* value) {
        uint64_t bits = 0;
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

// Decodes rows of a chunk batchRows at a time and compares every row with expected.
TChunkResult DecodeAndCompare(
    const std::vector<uint8_t>& chunk, TCodecs& codecs, int64_t codec, int64_t physicalType, int64_t maxDef,
    const TExpectedChunk& expected, int64_t batchRows)
{
    const auto& decoder = Decoder();
    TPqColumn column{};
    column.Chunk = chunk.data();
    column.ChunkSize = static_cast<int64_t>(chunk.size()) - Padding;
    column.Codec = codec;
    column.Codecs = &codecs;
    column.Type = physicalType;
    column.MaxDef = maxDef;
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
        const int64_t width = column.Kind == 1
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
                uint64_t got = 0;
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
        qdb_free(out.Data);
    }
    decoder.Release(&column);
    return result;
}

bool SupportedEncodings(const parquet::ColumnChunkMetaData& chunk) {
    return std::ranges::all_of(chunk.encodings(), [](parquet::Encoding::type encoding) {
        return encoding == parquet::Encoding::PLAIN || encoding == parquet::Encoding::PLAIN_DICTIONARY
            || encoding == parquet::Encoding::RLE || encoding == parquet::Encoding::RLE_DICTIONARY
            || encoding == parquet::Encoding::BIT_PACKED;
    });
}

bool SupportedType(parquet::Type::type type) {
    return type != parquet::Type::INT96 && type != parquet::Type::FIXED_LEN_BYTE_ARRAY;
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
            const bool supported = SupportedType(descr->physical_type()) && SupportedEncodings(*chunk);
            TExpectedChunk expected;
            if (SupportedType(descr->physical_type())) {
                expected = ReadExpected(*file, rowGroup, c);
            } else {
                expected.Valid.resize(static_cast<size_t>(group->num_rows()));
            }
            const auto result = DecodeAndCompare(ReadChunk(path, *chunk), codecs, *codec,
                static_cast<int64_t>(descr->physical_type()), descr->max_definition_level(), expected, batchRows);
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
// dictionary encoded, and unique strings whose dictionary falls back to PLAIN.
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

std::vector<TCase> Cases() {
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
    arrow::Decimal128Builder decimal(arrow::decimal128(15, 2));
    arrow::TimestampBuilder stamp(arrow::timestamp(arrow::TimeUnit::NANO), arrow::default_memory_pool());
    for (int64_t row = 0; row < table->num_rows(); ++row) {
        Check(decimal.Append(arrow::Decimal128(row * 101)));
        Check(stamp.Append(row * 1000));
    }
    table = table->AddColumn(table->num_columns(), arrow::field("decimal", arrow::decimal128(15, 2)),
        std::make_shared<arrow::ChunkedArray>(decimal.Finish().ValueOrDie())).ValueOrDie();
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
    EXPECT_EQ(report.Unsupported, (std::set<std::string>{"i64", "text", "unique", "f64", "decimal", "stamp"}));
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

// Decodes `rows` rows of a hand-made chunk; returns the status of the first failing call.
int64_t DecodeChunk(const std::string& bytes, int64_t type, int64_t maxDef, int64_t rows,
    int64_t codec = CodecUncompressed)
{
    const auto& decoder = Decoder();
    std::vector<uint8_t> chunk(bytes.begin(), bytes.end());
    chunk.resize(chunk.size() + Padding);
    TCodecs codecs;
    TPqColumn column{
        .Chunk = chunk.data(),
        .ChunkSize = static_cast<int64_t>(bytes.size()),
        .Codec = codec,
        .Codecs = &codecs,
        .Type = type,
        .MaxDef = maxDef,
    };
    std::vector<uint8_t> data(static_cast<size_t>(rows * 8));
    std::vector<int32_t> offsets(static_cast<size_t>(rows + 1));
    std::vector<uint8_t> mask(static_cast<size_t>((rows + 7) / 8));
    TPqOutput out{
        .Data = type == 6 ? nullptr : data.data(),
        .DataCap = type == 6 ? 0 : static_cast<int64_t>(data.size()),
        .Offsets = offsets.data(),
        .Mask = mask.data(),
    };
    int64_t status = decoder.Begin(&column);
    if (status == 0) {
        status = decoder.Decode(&column, &out, rows);
    }
    if (type == 6) {
        qdb_free(out.Data);
    }
    decoder.Release(&column);
    return status;
}

constexpr int64_t TypeInt64 = 2;
constexpr int64_t TypeByteArray = 6;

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

TEST(ParquetDecodeCorrupt, ShortChunkAndBadPages) {
    const std::string page = EncodePage({.NumValues = 4, .Body = Int64Values(4)});
    EXPECT_EQ(DecodeChunk(page, TypeInt64, 0, 5), ErrorChunkEnded);
    EXPECT_EQ(DecodeChunk(EncodePage({.NumValues = 4, .Encoding = EncodingDeltaBinaryPacked,
        .Body = Int64Values(4)}), TypeInt64, 0, 4), ErrorUnsupported);
    EXPECT_EQ(DecodeChunk(page, TypeInt64, 0, 4, CodecZstd), ErrorDecompress);
    // INT96 and FIXED_LEN_BYTE_ARRAY have no kind.
    EXPECT_EQ(DecodeChunk(page, 3, 0, 4), ErrorUnsupported);
    EXPECT_EQ(DecodeChunk(page, 7, 0, 4), ErrorUnsupported);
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

// Random byte changes of real uncompressed chunks: every decode ends with 0 or
// an error code, and nothing is read past the padding or written past the rows.
TEST(ParquetDecodeCorrupt, MutatedChunksStayInBounds) {
    auto table = MakeTable(600, 11);
    const auto path = TempPath("mutated");
    Write(path, *table, TWriteOptions{.Codec = arrow::Compression::UNCOMPRESSED, .RowGroupRows = 600,
        .PageBytes = 512, .DictionaryPageBytes = 2048});
    auto file = parquet::ParquetFileReader::OpenFile(path);
    const auto metadata = file->metadata();
    const auto& decoder = Decoder();
    std::mt19937 random(5);
    constexpr int64_t rows = 600;
    for (int c = 0; c < metadata->num_columns(); ++c) {
        const auto* descr = metadata->schema()->Column(c);
        const auto original = ReadChunk(path, *metadata->RowGroup(0)->ColumnChunk(c));
        const size_t size = original.size() - Padding;
        for (int attempt = 0; attempt < 200; ++attempt) {
            TGuardedBuffer chunk(size + Padding);
            std::memcpy(chunk.Data(), original.data(), original.size());
            for (int flips = 1 + random() % 4; flips > 0; --flips) {
                chunk.Data()[random() % size] = static_cast<uint8_t>(random());
            }
            // Exactly the rows' bytes, so a write past them crashes.
            const int64_t width = descr->physical_type() == parquet::Type::INT32
                    || descr->physical_type() == parquet::Type::FLOAT
                ? 4
                : 8;
            const int64_t dataBytes = descr->physical_type() == parquet::Type::BOOLEAN
                ? (rows + 7) / 8
                : rows * width;
            TGuardedBuffer data(static_cast<size_t>(dataBytes));
            TGuardedBuffer offsets((rows + 1) * 4);
            TGuardedBuffer mask((rows + 7) / 8);
            TPqColumn column{
                .Chunk = chunk.Data(),
                .ChunkSize = static_cast<int64_t>(size),
                .Codec = CodecUncompressed,
                .Type = static_cast<int64_t>(descr->physical_type()),
                .MaxDef = descr->max_definition_level(),
            };
            const bool strings = descr->physical_type() == parquet::Type::BYTE_ARRAY;
            TPqOutput out{
                .Data = strings ? nullptr : data.Data(),
                .DataCap = strings ? 0 : dataBytes,
                .Offsets = reinterpret_cast<int32_t*>(offsets.Data()),
                .Mask = mask.Data(),
            };
            ASSERT_EQ(decoder.Begin(&column), 0);
            const int64_t status = decoder.Decode(&column, &out, rows);
            EXPECT_TRUE(status <= 0 && status >= -7) << status;
            if (strings) {
                qdb_free(out.Data);
            }
            decoder.Release(&column);
        }
    }
    std::filesystem::remove(path);
}

// The browser loads the decoder as a static wasm32 or wasm64 module: it may
// import only the query's allocator and the decompression primitive.
TEST(ParquetDecodeWasm, ImportsOnlyAllocatorAndDecompress) {
    for (const std::string triple : {"wasm32-unknown-unknown", "wasm64-unknown-unknown"}) {
        auto options = NQdb::KernelRunnerOptions();
        options.NativeCode = false;
        options.TargetTriple = triple;
        NQumir::TLLVMRunner runner(options, nullptr, &NQdb::TestTypes());
        NQdb::NKernel::TQueryModules modules(NQdb::TestTypes(), NQdb::TestModuleBase());
        auto object = NQdb::CompileKernelAstToObject(runner, modules, {.Ast = DecoderProgram()}, Entrypoints);
        ASSERT_TRUE(object) << triple << ": " << object.error().what();
        auto parsed = llvm::object::ObjectFile::createObjectFile(
            llvm::MemoryBufferRef(llvm::StringRef(object->data(), object->size()), "decode.o"));
        ASSERT_TRUE(static_cast<bool>(parsed)) << llvm::toString(parsed.takeError());
        std::set<std::string> undefined;
        std::set<std::string> defined;
        for (const auto& symbol : (*parsed)->symbols()) {
            auto flags = symbol.getFlags();
            auto name = symbol.getName();
            if (!flags || !name) {
                llvm::consumeError(flags.takeError());
                llvm::consumeError(name.takeError());
                continue;
            }
            ((*flags & llvm::object::SymbolRef::SF_Undefined) ? undefined : defined).insert(name->str());
        }
        // __stack_pointer is the shadow stack that wasm-ld defines.
        EXPECT_EQ(undefined, (std::set<std::string>{
            "__stack_pointer", "qdb_alloc", "qdb_free", "qdb_parquet_decompress"})) << triple;
        for (const auto& entry : Entrypoints) {
            EXPECT_TRUE(defined.contains(entry)) << triple << " " << entry;
        }
    }
}

// Opt-in: QDB_PARQUET_DECODE_FILES lists Parquet files and directories of them,
// separated by ':'. Every column chunk is decoded and compared with parquet-cpp.
TEST(ParquetDecodeFiles, MatchParquetCpp) {
    const char* list = std::getenv("QDB_PARQUET_DECODE_FILES");
    if (!list) {
        GTEST_SKIP() << "QDB_PARQUET_DECODE_FILES is not set";
    }
    std::vector<std::string> paths;
    std::string_view rest(list);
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
    NQumir::NCodeGen::TLLVMInitializer llvmInit;
    return RUN_ALL_TESTS();
}
