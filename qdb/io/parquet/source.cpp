#include <qdb/io/parquet/source.h>
#include <qdb/io/parquet/column_scan.h>
#include <qdb/io/parquet/decimal_storage.h>
#include <qdb/io/parquet/row_reader.h>
#include <qdb/io/parquet/row_id.h>
#include <qdb/io/parquet/row_group_predicate.h>
#include <qdb/kernel/extent_cache.h>
#include <qdb/plan/types/date.h>
#include <qdb/plan/types/decimal.h>
#include <qdb/plan/types/nullable.h>
#include <qdb/scheduler/pipeline_window.h>

#include <atomic>
#include <stdexcept>

#include <arrow/api.h>
#include <arrow/io/api.h>
#include <arrow/memory_pool.h>
#include <arrow/util/key_value_metadata.h>
#include <parquet/arrow/reader.h>
#include <parquet/arrow/schema.h>
#include <parquet/exception.h>
#include <parquet/metadata.h>
#include <parquet/schema.h>
#include <parquet/statistics.h>

#include <llvm/Support/JSON.h>

#include <algorithm>
#include <bit>
#include <cmath>
#include <limits>
#include <numeric>
#include <optional>
#include <unordered_map>
#include <utility>

#include <qumir/parser/type.h>

namespace NQdb {

namespace {

// Rows per batch of a scan.
constexpr int64_t BatchRows = 1 << 18;

using NQumir::NAst::TIntegerType;
using NQumir::NAst::TTypePtr;

TTypePtr ArrowTypeToQumir(NQumir::NAst::TTypeFactory& types, const std::shared_ptr<arrow::DataType>& type) {
    switch (type->id()) {
        case arrow::Type::INT8: return types.MakeInteger(TIntegerType::I8);
        case arrow::Type::INT16: return types.MakeInteger(TIntegerType::I16);
        case arrow::Type::INT32: return types.MakeInteger(TIntegerType::I32);
        case arrow::Type::INT64: return types.MakeInteger(TIntegerType::I64);
        case arrow::Type::UINT8: return types.MakeInteger(TIntegerType::U8);
        case arrow::Type::UINT16: return types.MakeInteger(TIntegerType::U16);
        case arrow::Type::UINT32: return types.MakeInteger(TIntegerType::U32);
        case arrow::Type::UINT64: return types.MakeInteger(TIntegerType::U64);
        case arrow::Type::FLOAT: return types.MakeFloat(NQumir::NAst::TFloatType::F32);
        case arrow::Type::DOUBLE: return types.MakeFloat();
        case arrow::Type::BOOL: return types.Make<NQumir::NAst::TBoolType>();
        case arrow::Type::STRING:
        case arrow::Type::LARGE_STRING: return types.Make<NQumir::NAst::TStringType>();
        case arrow::Type::DATE32: return MakeDateType(types);
        case arrow::Type::DATE64: return types.MakeInteger(TIntegerType::I64);
        case arrow::Type::TIMESTAMP: return MakeTimestampType(types);
        case arrow::Type::DECIMAL128: {
            auto decimal = std::static_pointer_cast<arrow::Decimal128Type>(type);
            return MakeDecimalType(types, {decimal->precision(), decimal->scale()});
        }
        case arrow::Type::DECIMAL256:
            throw NQumir::TError("DECIMAL256 parquet columns are not supported");
        default: return nullptr;
    }
}

TTypePtr ArrowFieldToQumir(NQumir::NAst::TTypeFactory& types, const std::shared_ptr<arrow::Field>& field) {
    auto type = ArrowTypeToQumir(types, field->type());
    if (type && field->nullable()) {
        return MakeNullableType(types, std::move(type));
    }
    return type;
}

// `scanned`: whether the column scan reads the column. A TIMESTAMP it does not read is an
// INT96 one, deprecated by Parquet, which qdb leaves untyped rather than convert inexactly.
TColumnSchema ColumnSchemaOf(
    NQumir::NAst::TTypeFactory& types, std::string_view name, const std::shared_ptr<arrow::Field>& field, bool scanned)
{
    if (field->type()->id() == arrow::Type::TIMESTAMP && !scanned) {
        return {.Name = name, .Type = nullptr, .UnsupportedType = "INT96"};
    }
    TColumnSchema column{.Name = name, .Type = ArrowFieldToQumir(types, field)};
    if (!column.Type) {
        column.UnsupportedType = field->type()->name();
        std::ranges::transform(column.UnsupportedType, column.UnsupportedType.begin(), [](unsigned char c) {
            return static_cast<char>(std::toupper(c));
        });
    }
    return column;
}

struct TBatchData {
    std::shared_ptr<arrow::RecordBatch> Batch;
    std::vector<TColumn> Columns;
    // Decimal values copied to the width of their storage, timestamps converted to microseconds.
    std::vector<std::shared_ptr<arrow::Buffer>> ConvertedValues;
    // Per column: the dictionary that its codes index, else null.
    std::vector<std::shared_ptr<const TScanDictionary>> Dictionaries;
};

void DestroyBatch(TRowSet* rs) {
    delete static_cast<TBatchData*>(rs->Private);
}

char* NumericData(const std::shared_ptr<arrow::Array>& arr) {
    auto fwType = static_cast<const arrow::FixedWidthType*>(arr->type().get());
    int byteWidth = fwType->bit_width() / 8;
    const uint8_t* raw = arr->data()->buffers[1]->data();
    return const_cast<char*>(reinterpret_cast<const char*>(raw)) + arr->offset() * byteWidth;
}

arrow::MemoryPool* GetMemoryPool();

// A TIMESTAMP statistic of `unit` in microseconds, nanoseconds rounded down or `up` so that a
// bound stays one; nullopt when a coarser unit overflows.
std::optional<int64_t> TimestampStatMicros(int64_t value, arrow::TimeUnit::type unit, bool up) {
    if (unit == arrow::TimeUnit::NANO) {
        return value / 1'000 + (up ? value % 1'000 > 0 : -(value % 1'000 < 0));
    }
    int64_t micros = 0;
    if (__builtin_mul_overflow(value, unit == arrow::TimeUnit::MILLI ? 1'000 : 1, &micros)) {
        return std::nullopt;
    }
    return micros;
}

// The microseconds of a timestamp array of another unit, from Arrow's reader of a lookup.
std::shared_ptr<arrow::Buffer> TimestampMicrosValues(const arrow::Array& arr) {
    const auto unit = static_cast<const arrow::TimestampType&>(*arr.type()).unit();
    const auto& typed = static_cast<const arrow::TimestampArray&>(arr);
    auto values = arrow::AllocateBuffer(arr.length() * static_cast<int64_t>(sizeof(int64_t)), GetMemoryPool());
    if (!values.ok()) {
        throw std::runtime_error(values.status().ToString());
    }
    auto* micros = reinterpret_cast<int64_t*>((*values)->mutable_data());
    for (int64_t row = 0; row < arr.length(); ++row) {
        micros[row] = arr.IsNull(row) ? 0 : TimestampMicros(typed.Value(row), unit);
    }
    return std::move(*values);
}

// The column of `arr`; a decimal stored wider than its storage, or a timestamp not in
// microseconds, leaves its copy in `converted`.
TColumn ArrayColumn(const std::shared_ptr<arrow::Array>& arr, std::vector<std::shared_ptr<arrow::Buffer>>& converted)
{
    TColumn col{};
    if (arr->null_count() > 0) {
        col.Mask = arr->null_bitmap_data();
        col.MaskBitOffset = static_cast<int32_t>(arr->offset());
    }

    switch (arr->type_id()) {
        case arrow::Type::INT8:
        case arrow::Type::INT16:
        case arrow::Type::INT32:
        case arrow::Type::INT64:
        case arrow::Type::UINT8:
        case arrow::Type::UINT16:
        case arrow::Type::UINT32:
        case arrow::Type::UINT64:
        case arrow::Type::FLOAT:
        case arrow::Type::DOUBLE:
        case arrow::Type::DATE32:
        case arrow::Type::DATE64: {
            col.Data = NumericData(arr);
            break;
        }
        case arrow::Type::DECIMAL32:
        case arrow::Type::DECIMAL64:
        case arrow::Type::DECIMAL128: {
            auto values = DecimalStorageValues(*arr, GetMemoryPool());
            col.Data = const_cast<char*>(reinterpret_cast<const char*>(values->data()));
            converted.push_back(std::move(values));
            break;
        }
        case arrow::Type::TIMESTAMP: {
            if (static_cast<const arrow::TimestampType&>(*arr->type()).unit() == arrow::TimeUnit::MICRO) {
                col.Data = NumericData(arr);
                break;
            }
            auto values = TimestampMicrosValues(*arr);
            col.Data = const_cast<char*>(reinterpret_cast<const char*>(values->data()));
            converted.push_back(std::move(values));
            break;
        }
        case arrow::Type::BOOL: {
            auto bitmap = arr->data()->buffers[1];
            col.Data = const_cast<char*>(reinterpret_cast<const char*>(bitmap->data()));
            col.DataBitOffset = static_cast<int32_t>(arr->offset());
            break;
        }
        case arrow::Type::STRING: {
            auto typed = std::static_pointer_cast<arrow::StringArray>(arr);
            const int32_t* src = typed->raw_value_offsets() + arr->offset();
            int32_t base = src[0];
            col.Offsets = const_cast<int32_t*>(src);
            col.OffsetWidth = 4;
            col.Data = const_cast<char*>(reinterpret_cast<const char*>(typed->raw_data()) + base);
            break;
        }
        case arrow::Type::LARGE_STRING: {
            auto typed = std::static_pointer_cast<arrow::LargeStringArray>(arr);
            const int64_t* src = typed->raw_value_offsets() + arr->offset();
            int64_t base = src[0];
            col.Offsets = const_cast<int64_t*>(src);
            col.OffsetWidth = 8;
            col.Data = const_cast<char*>(reinterpret_cast<const char*>(typed->raw_data()) + base);
            break;
        }
        default: {
            col.Data = nullptr;
            break;
        }
    }
    return col;
}

// `dictionaries` holds the dictionary of each column read as codes, by position.
void RecordBatchToRowSet(
    std::shared_ptr<arrow::RecordBatch> batch,
    TRowSet& rowSet,
    std::vector<std::shared_ptr<const TScanDictionary>> dictionaries = {})
{
    int32_t numCols = static_cast<int32_t>(batch->num_columns());
    int64_t len = batch->num_rows();

    auto* data = new TBatchData;
    data->Batch = std::move(batch);
    data->Columns.resize(numCols);
    data->Dictionaries = std::move(dictionaries);

    for (int32_t i = 0; i < numCols; ++i) {
        data->Columns[i] = ArrayColumn(data->Batch->column(i), data->ConvertedValues);
        if (static_cast<size_t>(i) < data->Dictionaries.size() && data->Dictionaries[i]) {
            data->Columns[i].Dictionary = &data->Dictionaries[i]->Handle;
        }
    }

    rowSet = {
        .ColumnCount = numCols,
        .RowCount = len,
        .Columns = data->Columns.data(),
        .Selection = nullptr,
        .Destroy = DestroyBatch,
        .Private = data,
        .RefCount = 1,
    };
}

class TParquetPhysicalRowReader final : public IPhysicalRowReader {
public:
    TParquetPhysicalRowReader(
        std::string path,
        std::shared_ptr<parquet::arrow::FileReader> reader,
        std::span<const std::string> columnNames,
        arrow::MemoryPool* memoryPool)
        : Path_(std::move(path))
        , Reader_(std::move(reader), columnNames, memoryPool)
    {}

    std::expected<void, NQumir::TError> ReadRows(
        std::span<const TPhysicalRowId> rowIds,
        TRowSet& output) const override
    {
        auto batch = Reader_.ReadRows(rowIds);
        if (!batch.ok()) {
            return std::unexpected(NQumir::TError(Path_ + ": " + batch.status().ToString()));
        }
        RecordBatchToRowSet(std::move(*batch), output);
        return {};
    }

private:
    std::string Path_;
    TParquetRowReader Reader_;
};

std::atomic<EMemoryAllocator> ConfiguredAllocator{EMemoryAllocator::System};

arrow::MemoryPool* GetMemoryPool() {
    static arrow::MemoryPool* pool = []() -> arrow::MemoryPool* {
        switch (ConfiguredAllocator.load()) {
        case EMemoryAllocator::System:
            break;
        case EMemoryAllocator::Extent:
            return ExtentMemoryPool();
        case EMemoryAllocator::Arrow:
            return arrow::default_memory_pool();
        }
        return arrow::system_memory_pool();
    }();
    return pool;
}

} // namespace

void SetArrowMemoryPool(EMemoryAllocator allocator) {
    ConfiguredAllocator.store(allocator);
}

struct TParquetFileData {
    explicit TParquetFileData(const std::string& path)
        : Path(path)
    {
        Open();
    }

    void Open();
    void LoadColumnStats();
    void LoadStandardColumnStats(TStats& stats);
    void LoadRowGroupRanges();
    void LoadStringBytes();

    std::string Path;
    std::shared_ptr<arrow::io::RandomAccessFile> Input;
    std::shared_ptr<parquet::arrow::FileReader> FileReader;
    std::shared_ptr<arrow::Schema> FileSchema;
    std::vector<std::string> FileNames;
    // Per field: the leaf column TParquetColumnScan reads, else -1: the column comes without values.
    // The footer is by leaf: a nested field shifts the numbers, and its leaf may have a field's name.
    std::vector<int> ColumnScanColumns;
    // Per field that is a string: the bytes of a row in a decoded batch, its offset included.
    std::vector<double> StringBytes;
    std::vector<NScheduler::TScanRowGroup> RowGroups;
    std::vector<std::vector<TRowGroupColumnRange>> RowGroupRanges;
    TStatsPtr Stats;
};

namespace {

// Random row access to a parquet file, for late materialization.
class TParquetRowLookup final : public IRowLookupSource {
public:
    explicit TParquetRowLookup(std::shared_ptr<TParquetFileData> data)
        : Data_(std::move(data))
    {}

    std::shared_ptr<const IPhysicalRowReader> CompileReader(
        std::span<const std::string> columnNames) const override;
    std::optional<TLateMaterializationCost> EstimateLookup(
        std::span<const std::string> earlyColumns,
        std::span<const std::string> fetchColumns,
        uint64_t maxRows) const override;

private:
    std::shared_ptr<TParquetFileData> Data_;
};

// Indices into the full file schema of the named columns.
std::vector<int> FileColumnIndexes(
    const TParquetFileData& file, const std::unordered_set<std::string>& columnNames)
{
    std::vector<int> indices;
    for (int i = 0; i < static_cast<int>(file.FileNames.size()); ++i) {
        if (columnNames.contains(file.FileNames[i])) {
            indices.push_back(i);
        }
    }
    return indices;
}

bool IsStringField(const arrow::Field& field)
{
    const auto type = field.type()->id();
    return type == arrow::Type::STRING || type == arrow::Type::LARGE_STRING;
}

// An I/O failure stays a runtime error; anything else means the file is not valid Parquet.
[[noreturn]] void ThrowOpenFailure(const arrow::Status& status)
{
    if (status.IsIOError()) {
        throw std::runtime_error(status.ToString());
    }
    throw NQumir::TError(status.ToString());
}

} // namespace

void TParquetFileData::Open()
{
    // Compiled physical readers share this FileReader across scheduler tasks.
    // That concurrency contract relies on a ReadableFile, disabled Arrow
    // pre-buffering, and lookup code that uses neither page-index nor bloom-
    // filter readers. Revisit sharing if any of those conditions changes.
    auto infileResult = arrow::io::ReadableFile::Open(Path, GetMemoryPool());
    if (!infileResult.ok()) {
        throw std::runtime_error(infileResult.status().ToString());
    }
    Input = infileResult.ValueOrDie();

    parquet::ArrowReaderProperties arrowProps;
    arrowProps.set_batch_size(1 << 18);
    // Row locators assume batches arrive in row-group order.
    arrowProps.set_use_threads(false);
    // QDB schedules reads itself; Arrow pre-buffering would perform data I/O
    // while constructing the logical source, before scan pruning.
    arrowProps.set_pre_buffer(false);
    parquet::arrow::FileReaderBuilder builder;
    auto status = builder
        .memory_pool(GetMemoryPool())
        ->properties(arrowProps)
        ->Open(Input, parquet::ReaderProperties(GetMemoryPool()));
    if (!status.ok()) {
        ThrowOpenFailure(status);
    }
    auto fileReaderResult = builder.Build();
    if (!fileReaderResult.ok()) {
        ThrowOpenFailure(fileReaderResult.status());
    }
    FileReader = std::move(*fileReaderResult);

    auto schemaStatus = FileReader->GetSchema(&FileSchema);
    if (!schemaStatus.ok()) {
        ThrowOpenFailure(schemaStatus);
    }
    FileNames.reserve(FileSchema->num_fields());
    for (const auto& field : FileSchema->fields()) {
        FileNames.push_back(field->name());
    }

    const auto& manifest = FileReader->manifest();
    ColumnScanColumns.assign(static_cast<size_t>(FileSchema->num_fields()), -1);
    for (size_t field = 0; field < manifest.schema_fields.size() &&
        field < ColumnScanColumns.size(); ++field)
    {
        const auto& schemaField = manifest.schema_fields[field];
        if (!schemaField.is_leaf()) {
            continue;
        }
        const auto* descriptor =
            FileReader->parquet_reader()->metadata()->schema()->Column(schemaField.column_index);
        if (TParquetColumnScan::Supports(*descriptor, *FileSchema->field(static_cast<int>(field))->type())) {
            ColumnScanColumns[field] = schemaField.column_index;
        }
    }

    LoadColumnStats();
    LoadRowGroupRanges();
    LoadStringBytes();

    auto metadata = FileReader->parquet_reader()->metadata();
    RowGroups.reserve(static_cast<size_t>(metadata->num_row_groups()));
    for (int i = 0; i < metadata->num_row_groups(); ++i) {
        auto rowGroup = metadata->RowGroup(i);
        if (rowGroup->num_rows() < 0 ||
            static_cast<uint64_t>(rowGroup->num_rows()) >
                ParquetRowOffsetMask + 1)
        {
            throw NQumir::TError(
                "parquet row group is too large for a physical row locator");
        }
        RowGroups.push_back({
            .RowGroup = static_cast<size_t>(i),
            .RowCount = rowGroup->num_rows(),
            .ByteSize = rowGroup->total_byte_size(),
        });
    }
}

// A PLAIN string is its bytes after a 4-byte length, as many as a batch has with its offset. Other
// encodings store less than the scan decodes, a dictionary its entries once, so the file only
// raises the width of a string of unknown length.
void TParquetFileData::LoadStringBytes()
{
    const auto metadata = FileReader->parquet_reader()->metadata();
    StringBytes.assign(FileNames.size(), NScheduler::UnknownStringBytes);
    if (metadata->num_rows() == 0) {
        return;
    }
    for (size_t field = 0; field < FileNames.size(); ++field) {
        const int column = ColumnScanColumns[field];
        if (column < 0 || !IsStringField(*FileSchema->field(static_cast<int>(field)))) {
            continue;
        }
        int64_t bytes = 0;
        for (int rowGroup = 0; rowGroup < metadata->num_row_groups(); ++rowGroup) {
            bytes += metadata->RowGroup(rowGroup)->ColumnChunk(column)->total_uncompressed_size();
        }
        StringBytes[field] = std::max(StringBytes[field],
            static_cast<double>(bytes) / static_cast<double>(metadata->num_rows()));
    }
}

// Parquet stores a DECIMAL as its unscaled integer: INT32, INT64, or big-endian
// two's complement bytes of a (FIXED_LEN_)BYTE_ARRAY.
std::optional<std::pair<__int128, __int128>> DecimalStatisticsBounds(
    const parquet::ColumnDescriptor& descriptor,
    const parquet::Statistics& stats)
{
    auto bigEndian = [](const uint8_t* data, int32_t length)
        -> std::optional<__int128>
    {
        auto decoded = arrow::Decimal128::FromBigEndian(data, length);
        if (!decoded.ok()) {
            return std::nullopt;
        }
        const auto high = static_cast<unsigned __int128>(
            static_cast<uint64_t>(decoded->high_bits()));
        return static_cast<__int128>((high << 64) | decoded->low_bits());
    };
    switch (descriptor.physical_type()) {
        case parquet::Type::INT32: {
            const auto& typed = static_cast<const parquet::Int32Statistics&>(stats);
            return std::pair<__int128, __int128>{typed.min(), typed.max()};
        }
        case parquet::Type::INT64: {
            const auto& typed = static_cast<const parquet::Int64Statistics&>(stats);
            return std::pair<__int128, __int128>{typed.min(), typed.max()};
        }
        case parquet::Type::FIXED_LEN_BYTE_ARRAY: {
            const auto& typed = static_cast<const parquet::FLBAStatistics&>(stats);
            const int32_t length = descriptor.type_length();
            const auto lo = bigEndian(typed.min().ptr, length);
            const auto hi = bigEndian(typed.max().ptr, length);
            if (!lo || !hi) {
                return std::nullopt;
            }
            return std::pair{*lo, *hi};
        }
        case parquet::Type::BYTE_ARRAY: {
            const auto& typed = static_cast<const parquet::ByteArrayStatistics&>(stats);
            const auto lo = bigEndian(
                typed.min().ptr, static_cast<int32_t>(typed.min().len));
            const auto hi = bigEndian(
                typed.max().ptr, static_cast<int32_t>(typed.max().len));
            if (!lo || !hi) {
                return std::nullopt;
            }
            return std::pair{*lo, *hi};
        }
        default:
            return std::nullopt;
    }
}

void TParquetFileData::LoadRowGroupRanges()
{
    auto metadata = FileReader->parquet_reader()->metadata();
    const int numRowGroups = metadata->num_row_groups();
    RowGroupRanges.resize(static_cast<size_t>(numRowGroups));

    for (int rg = 0; rg < numRowGroups; ++rg) {
        const auto rowGroup = metadata->RowGroup(rg);
        auto& ranges = RowGroupRanges[static_cast<size_t>(rg)];
        ranges.resize(FileNames.size());
        for (size_t field = 0; field < FileNames.size(); ++field) {
            ranges[field].MayBeNull = FileSchema->field(static_cast<int>(field))->nullable();
            ranges[field].MayBeValue = rowGroup->num_rows() > 0;
        }

        for (size_t field = 0; field < FileNames.size(); ++field) {
            const int column = ColumnScanColumns[field];
            if (column < 0) {
                continue;
            }
            const auto* descriptor = metadata->schema()->Column(column);
            auto& range = ranges[field];
            const auto typeId = FileSchema->field(static_cast<int>(field))->type()->id();
            range.MayBeNaN =
                typeId == arrow::Type::FLOAT || typeId == arrow::Type::DOUBLE;

            auto chunk = rowGroup->ColumnChunk(column);
            if (!chunk->is_stats_set()) {
                continue;
            }
            auto stats = chunk->statistics();
            if (!stats) {
                continue;
            }
            if (stats->HasNullCount()) {
                const int64_t nulls = stats->null_count();
                range.MayBeNull = nulls > 0;
                range.MayBeValue = nulls < rowGroup->num_rows();
            }
            if (!range.MayBeValue || !stats->HasMinMax()) {
                continue;
            }

            switch (typeId) {
                case arrow::Type::INT8:
                case arrow::Type::INT16:
                case arrow::Type::INT32:
                case arrow::Type::DATE32: {
                    if (descriptor->physical_type() != parquet::Type::INT32) {
                        break;
                    }
                    auto typed = std::static_pointer_cast<parquet::Int32Statistics>(stats);
                    const int64_t lo = typed->min();
                    const int64_t hi = typed->max();
                    if (lo <= hi) {
                        range.MinValue = std::bit_cast<uint64_t>(lo);
                        range.MaxValue = std::bit_cast<uint64_t>(hi);
                        range.HasBounds = true;
                        range.I64Bounds = true;
                    }
                    break;
                }
                case arrow::Type::INT64:
                case arrow::Type::DATE64: {
                    if (descriptor->physical_type() != parquet::Type::INT64) {
                        break;
                    }
                    auto typed = std::static_pointer_cast<parquet::Int64Statistics>(stats);
                    const int64_t lo = typed->min();
                    const int64_t hi = typed->max();
                    if (lo <= hi) {
                        range.MinValue = std::bit_cast<uint64_t>(lo);
                        range.MaxValue = std::bit_cast<uint64_t>(hi);
                        range.HasBounds = true;
                        range.I64Bounds = true;
                    }
                    break;
                }
                case arrow::Type::TIMESTAMP: {
                    const auto unit = TimestampUnitOf(*descriptor);
                    if (!unit) {
                        break;
                    }
                    auto typed = std::static_pointer_cast<parquet::Int64Statistics>(stats);
                    const auto lo = TimestampStatMicros(typed->min(), *unit, false);
                    const auto hi = TimestampStatMicros(typed->max(), *unit, true);
                    if (lo && hi && *lo <= *hi) {
                        range.MinValue = std::bit_cast<uint64_t>(*lo);
                        range.MaxValue = std::bit_cast<uint64_t>(*hi);
                        range.HasBounds = true;
                        range.I64Bounds = true;
                    }
                    break;
                }
                case arrow::Type::UINT8:
                case arrow::Type::UINT16:
                case arrow::Type::UINT32: {
                    if (descriptor->physical_type() != parquet::Type::INT32) {
                        break;
                    }
                    auto typed = std::static_pointer_cast<parquet::Int32Statistics>(stats);
                    const uint64_t lo = static_cast<uint32_t>(typed->min());
                    const uint64_t hi = static_cast<uint32_t>(typed->max());
                    if (lo <= hi) {
                        range.MinValue = lo;
                        range.MaxValue = hi;
                        range.HasBounds = true;
                        range.I64Bounds = true;
                    }
                    break;
                }
                case arrow::Type::UINT64: {
                    if (descriptor->physical_type() != parquet::Type::INT64) {
                        break;
                    }
                    auto typed = std::static_pointer_cast<parquet::Int64Statistics>(stats);
                    const uint64_t lo = static_cast<uint64_t>(typed->min());
                    const uint64_t hi = static_cast<uint64_t>(typed->max());
                    if (lo <= hi) {
                        range.MinValue = lo;
                        range.MaxValue = hi;
                        range.HasBounds = true;
                    }
                    break;
                }
                case arrow::Type::FLOAT: {
                    if (descriptor->physical_type() != parquet::Type::FLOAT) {
                        break;
                    }
                    auto typed = std::static_pointer_cast<parquet::FloatStatistics>(stats);
                    const double lo = typed->min();
                    const double hi = typed->max();
                    if (!std::isnan(lo) && !std::isnan(hi) && lo <= hi) {
                        range.MinValue = std::bit_cast<uint64_t>(lo);
                        range.MaxValue = std::bit_cast<uint64_t>(hi);
                        range.HasBounds = true;
                    }
                    break;
                }
                case arrow::Type::DOUBLE: {
                    if (descriptor->physical_type() != parquet::Type::DOUBLE) {
                        break;
                    }
                    auto typed = std::static_pointer_cast<parquet::DoubleStatistics>(stats);
                    const double lo = typed->min();
                    const double hi = typed->max();
                    if (!std::isnan(lo) && !std::isnan(hi) && lo <= hi) {
                        range.MinValue = std::bit_cast<uint64_t>(lo);
                        range.MaxValue = std::bit_cast<uint64_t>(hi);
                        range.HasBounds = true;
                    }
                    break;
                }
                case arrow::Type::DECIMAL128: {
                    auto bounds = DecimalStatisticsBounds(*descriptor, *stats);
                    if (bounds && bounds->first <= bounds->second) {
                        range.MinValue = static_cast<unsigned __int128>(bounds->first);
                        range.MaxValue = static_cast<unsigned __int128>(bounds->second);
                        range.HasBounds = true;
                        range.I64Bounds = bounds->first >= std::numeric_limits<int64_t>::min()
                            && bounds->second <= std::numeric_limits<int64_t>::max();
                    }
                    break;
                }
                default:
                    break;
            }
        }
    }
}

TParquetFile::TParquetFile(const std::string& path)
    : Data_(std::make_shared<TParquetFileData>(path))
{}

TParquetFile::~TParquetFile() = default;

namespace {

// The pool of a scan's window reads: a block freed is handed out again to the next allocation of
// its size, so a window decodes into the buffers of the window before, still in cache, and the
// allocator sees no traffic per window.
class TWindowPool final : public arrow::MemoryPool {
public:
    explicit TWindowPool(arrow::MemoryPool* base)
        : Base_(base)
    {}

    ~TWindowPool() override
    {
        Trim();
    }

    arrow::Status Allocate(int64_t size, int64_t alignment, uint8_t** out) override
    {
        const auto found = std::ranges::find_if(Free_, [&](const TBlock& block) {
            return block.Size == size && block.Alignment == alignment;
        });
        if (found == Free_.end()) {
            return Base_->Allocate(size, alignment, out);
        }
        *out = found->Data;
        Free_.erase(found);
        return arrow::Status::OK();
    }

    arrow::Status Reallocate(int64_t oldSize, int64_t newSize, int64_t alignment, uint8_t** ptr) override
    {
        return Base_->Reallocate(oldSize, newSize, alignment, ptr);
    }

    void Free(uint8_t* buffer, int64_t size, int64_t alignment) override
    {
        Free_.push_back({.Data = buffer, .Size = size, .Alignment = alignment});
    }

    // Gives the blocks no allocation took since they were freed back to the base pool: the pool
    // keeps at most the blocks of one window.
    void Trim()
    {
        for (const auto& block : Free_) {
            Base_->Free(block.Data, block.Size, block.Alignment);
        }
        Free_.clear();
    }

    int64_t bytes_allocated() const override
    {
        return Base_->bytes_allocated();
    }

    int64_t total_bytes_allocated() const override
    {
        return Base_->total_bytes_allocated();
    }

    int64_t num_allocations() const override
    {
        return Base_->num_allocations();
    }

    std::string backend_name() const override
    {
        return Base_->backend_name();
    }

private:
    struct TBlock {
        uint8_t* Data = nullptr;
        int64_t Size = 0;
        int64_t Alignment = 0;
    };

    arrow::MemoryPool* const Base_;
    std::vector<TBlock> Free_;
};

} // namespace

// The batch NextWindowed handed out last, which Window decodes.
struct TParquetSource::TWindowed {
    TWindowed(size_t scans, size_t columns)
        : BatchReads(scans)
        , Reads(scans)
        , Columns(columns)
    {}

    // First: the reads below go back to it before it goes.
    TWindowPool Pool{GetMemoryPool()};
    IScanFilter* Filter = nullptr;
    std::vector<size_t> KeyScans;
    int64_t Rows = 0;
    int64_t Next = 0;
    // Codes index one dictionary per batch (TParquetColumnScan::ReadCodes): they are read for the
    // whole batch.
    std::vector<TColumnRead> BatchReads;
    std::vector<TColumnRead> Reads;
    std::vector<std::shared_ptr<arrow::Buffer>> Decimals;
    std::shared_ptr<arrow::Array> RowIds;
    std::vector<TColumn> Columns;
};

std::unique_ptr<ISource> TParquetFile::MakeSource(
    std::optional<std::vector<int>> rowGroups,
    std::optional<std::unordered_set<std::string>> restrictedColumns,
    std::vector<TDictionaryColumn> dictionaryColumns,
    std::shared_ptr<TStringCodes> stringCodes) const
{
    return std::unique_ptr<ISource>(new TParquetSource(Data_, std::move(rowGroups), std::move(restrictedColumns),
        std::move(dictionaryColumns), std::move(stringCodes)));
}

namespace {

// Arrow exposes the codes of a chunk whose encoding stats show a dictionary page and only
// dictionary-encoded data pages. The dictionary must also be under half the chunk: a scan
// copies all its entries, which pays only when many rows share them.
bool ReadsAsCodes(const parquet::ColumnChunkMetaData& chunk) {
    const auto& pages = chunk.encoding_stats();
    if (!chunk.has_dictionary_page() || pages.empty()) {
        return false;
    }
    for (const auto& page : pages) {
        const bool dictionaryPage = page.page_type == parquet::PageType::DICTIONARY_PAGE;
        const bool codes = page.encoding == parquet::Encoding::RLE_DICTIONARY
            || page.encoding == parquet::Encoding::PLAIN_DICTIONARY;
        if (!dictionaryPage && !codes) {
            return false;
        }
    }
    return 2 * (chunk.data_page_offset() - chunk.dictionary_page_offset()) < chunk.total_compressed_size();
}

} // namespace

std::vector<std::string> TParquetFile::DictionaryColumns(
    std::span<const std::string> columns,
    const std::optional<std::vector<int>>& rowGroups) const
{
    const auto metadata = Data_->FileReader->parquet_reader()->metadata();
    std::vector<int> scanned;
    if (rowGroups) {
        scanned = *rowGroups;
    } else {
        scanned.resize(static_cast<size_t>(metadata->num_row_groups()));
        std::iota(scanned.begin(), scanned.end(), 0);
    }
    std::vector<std::string> result;
    if (scanned.empty()) {
        return result;
    }
    for (const auto& name : columns) {
        const auto found = std::ranges::find(Data_->FileNames, name);
        if (found == Data_->FileNames.end()) {
            continue;
        }
        const auto field = static_cast<size_t>(found - Data_->FileNames.begin());
        const int leaf = Data_->ColumnScanColumns[field];
        if (leaf < 0 || !IsStringField(*Data_->FileSchema->field(static_cast<int>(field)))) {
            continue;
        }
        const bool codes = std::ranges::all_of(scanned, [&](int rowGroup) {
            return ReadsAsCodes(*metadata->RowGroup(rowGroup)->ColumnChunk(leaf));
        });
        if (codes) {
            result.push_back(name);
        }
    }
    return result;
}

double TParquetFile::StringBytes(std::string_view column) const
{
    const auto found = std::ranges::find(Data_->FileNames, column);
    return found == Data_->FileNames.end()
        ? NScheduler::UnknownStringBytes
        : Data_->StringBytes[static_cast<size_t>(found - Data_->FileNames.begin())];
}

TParquetSource::TParquetSource(
    std::shared_ptr<TParquetFileData> file,
    std::optional<std::vector<int>> rowGroups,
    std::optional<std::unordered_set<std::string>> restrictedColumns,
    std::vector<TDictionaryColumn> dictionaryColumns,
    std::shared_ptr<TStringCodes> stringCodes)
    : File_(std::move(file))
    , RowGroups_(std::move(rowGroups))
    , RestrictedColumns_(std::move(restrictedColumns))
    , DictionaryColumns_(std::move(dictionaryColumns))
    , StringCodes_(std::move(stringCodes))
{
    SelectColumns();
}

std::vector<int> TParquetSource::EffectiveRowGroups() const
{
    if (RowGroups_) {
        return *RowGroups_;
    }

    const int numRgs = static_cast<int>(File_->RowGroups.size());
    std::vector<int> rowGroups(numRgs);
    std::iota(rowGroups.begin(), rowGroups.end(), 0);
    return rowGroups;
}

void TParquetSource::SelectColumns() {
    auto rowGroups = EffectiveRowGroups();
    SelectedColumns_.clear();
    if (RestrictedColumns_) {
        SelectedColumns_ = EffectiveFileColumnIndexes();
    } else {
        for (int i = 0; i < static_cast<int>(File_->FileNames.size()); ++i) {
            SelectedColumns_.push_back(i);
        }
    }
    ColumnScans_.clear();
    for (size_t position = 0; position < SelectedColumns_.size(); ++position) {
        const int field = SelectedColumns_[position];
        const int leaf = File_->ColumnScanColumns[static_cast<size_t>(field)];
        const auto& name = File_->FileNames[static_cast<size_t>(field)];
        const auto dictionary = std::ranges::find(DictionaryColumns_, name, &TDictionaryColumn::Name);
        if (leaf < 0) {
            if (dictionary != DictionaryColumns_.end()) {
                throw std::logic_error("parquet scan: '" + name + "' cannot be read as dictionary codes");
            }
            // The schema types the column as DECIMAL but the scan cannot read its layout
            // (FIXED_LEN_BYTE_ARRAY over 16 bytes): NULLs would be wrong answers.
            if (File_->FileSchema->field(field)->type()->id() == arrow::Type::DECIMAL128) {
                throw NQumir::TError("parquet column '" + name + "' stores its DECIMAL in an unsupported layout");
            }
            // A column of a type qdb has no type for comes without values.
            continue;
        }
        auto strings = TParquetColumnScan::EStrings::Values;
        std::shared_ptr<TStringCodes> interned;
        if (dictionary != DictionaryColumns_.end()) {
            strings = TParquetColumnScan::EStrings::Codes;
            if (dictionary->Interned) {
                if (!StringCodes_) {
                    throw std::logic_error("parquet scan: '" + name + "' is interned without the graph's string codes");
                }
                interned = StringCodes_;
            }
        }
        ColumnScans_.push_back({
            .Position = position,
            .Codes = strings == TParquetColumnScan::EStrings::Codes,
            .Scan = std::make_unique<TParquetColumnScan>(
                *File_->FileReader->parquet_reader(), File_->Input, leaf, File_->FileSchema->field(field)->type(),
                rowGroups, GetMemoryPool(), strings, std::move(interned)),
        });
    }
    ReaderRowGroups_ = std::move(rowGroups);
    ReaderRowGroupIndex_ = 0;
    ReaderRowOffset_ = 0;
    RefreshSchema();
}

bool TParquetSource::RowIdRequested() const {
    return RestrictedColumns_ && RestrictedColumns_->contains(InternalRowIdColumnName);
}

std::vector<int> TParquetSource::EffectiveFileColumnIndexes() const
{
    return RestrictedColumns_
        ? FileColumnIndexes(*File_, *RestrictedColumns_)
        : std::vector<int>{};
}

void TParquetSource::RefreshSchema()
{
    std::vector<std::shared_ptr<arrow::Field>> fields;
    fields.reserve(SelectedColumns_.size());
    size_t nextScan = 0;
    for (size_t position = 0; position < SelectedColumns_.size(); ++position) {
        auto field = File_->FileSchema->field(SelectedColumns_[position]);
        if (nextScan < ColumnScans_.size() && ColumnScans_[nextScan].Position == position) {
            field = field->WithType(ColumnScans_[nextScan++].Scan->Type());
        } else {
            field = field->WithType(arrow::null());
        }
        fields.push_back(std::move(field));
    }
    BatchSchema_ = arrow::schema(std::move(fields));
}

TSchema TParquetSource::Schema(NQumir::NAst::TTypeFactory& types) const {
    TSchema schema;
    schema.Columns.reserve(SelectedColumns_.size() + (RowIdRequested() ? 1 : 0));
    for (const int field : SelectedColumns_) {
        schema.Columns.push_back(ColumnSchemaOf(types, File_->FileNames[static_cast<size_t>(field)],
            File_->FileSchema->field(field), File_->ColumnScanColumns[static_cast<size_t>(field)] >= 0));
    }
    if (RowIdRequested()) {
        schema.Columns.push_back({
            .Name = InternalRowIdColumnName,
            .Type = types.MakeInteger(TIntegerType::U64),
        });
    }
    return schema;
}

void TParquetFileData::LoadStandardColumnStats(TStats& stats)
{
    auto metadata = FileReader->parquet_reader()->metadata();
    const int numRowGroups = metadata->num_row_groups();
    const parquet::SchemaDescriptor* schema = metadata->schema();

    for (size_t field = 0; field < FileNames.size(); ++field) {
        const int c = ColumnScanColumns[field];
        if (c < 0) {
            continue;
        }
        const parquet::ColumnDescriptor* descr = schema->Column(c);
        const parquet::Type::type physType = descr->physical_type();
        const bool isFloat =
            physType == parquet::Type::FLOAT || physType == parquet::Type::DOUBLE;

        int64_t nullCount = 0;
        bool haveNull = false;
        bool haveMinMax = false;
        double minD = 0.0;
        double maxD = 0.0;
        int64_t minI = 0;
        int64_t maxI = 0;

        for (int rg = 0; rg < numRowGroups; ++rg) {
            auto colChunk = metadata->RowGroup(rg)->ColumnChunk(c);
            if (!colChunk->is_stats_set()) {
                continue;
            }
            auto st = colChunk->statistics();
            if (!st) {
                continue;
            }
            if (st->HasNullCount()) {
                nullCount += st->null_count();
                haveNull = true;
            }
            if (!st->HasMinMax()) {
                continue;
            }
            switch (physType) {
                case parquet::Type::INT32: {
                    auto t = std::static_pointer_cast<parquet::Int32Statistics>(st);
                    const int64_t lo = t->min();
                    const int64_t hi = t->max();
                    if (!haveMinMax || lo < minI) minI = lo;
                    if (!haveMinMax || hi > maxI) maxI = hi;
                    haveMinMax = true;
                    break;
                }
                case parquet::Type::INT64: {
                    auto t = std::static_pointer_cast<parquet::Int64Statistics>(st);
                    const int64_t lo = t->min();
                    const int64_t hi = t->max();
                    if (!haveMinMax || lo < minI) minI = lo;
                    if (!haveMinMax || hi > maxI) maxI = hi;
                    haveMinMax = true;
                    break;
                }
                case parquet::Type::FLOAT: {
                    auto t = std::static_pointer_cast<parquet::FloatStatistics>(st);
                    const double lo = t->min();
                    const double hi = t->max();
                    if (!haveMinMax || lo < minD) minD = lo;
                    if (!haveMinMax || hi > maxD) maxD = hi;
                    haveMinMax = true;
                    break;
                }
                case parquet::Type::DOUBLE: {
                    auto t = std::static_pointer_cast<parquet::DoubleStatistics>(st);
                    const double lo = t->min();
                    const double hi = t->max();
                    if (!haveMinMax || lo < minD) minD = lo;
                    if (!haveMinMax || hi > maxD) maxD = hi;
                    haveMinMax = true;
                    break;
                }
                default:
                    // BYTE_ARRAY and others: no numeric min/max we store.
                    break;
            }
        }

        // TIMESTAMP bounds in microseconds, as the row-group ranges have them.
        if (const auto unit = TimestampUnitOf(*descr); unit && haveMinMax) {
            const auto lo = TimestampStatMicros(minI, *unit, false);
            const auto hi = TimestampStatMicros(maxI, *unit, true);
            haveMinMax = lo && hi;
            minI = lo.value_or(0);
            maxI = hi.value_or(0);
        }
        if (!haveNull && !haveMinMax) {
            continue;
        }

        auto& columnStats = stats.ColumnStats[FileNames[field]];
        if (!columnStats) {
            columnStats = std::make_shared<TStats::TColumnStats>();
        }
        if (haveNull) {
            columnStats->NullCount = static_cast<uint64_t>(nullCount);
        }
        if (haveMinMax) {
            if (isFloat) {
                columnStats->MinValue = std::bit_cast<uint64_t>(minD);
                columnStats->MaxValue = std::bit_cast<uint64_t>(maxD);
            } else {
                columnStats->MinValue = std::bit_cast<uint64_t>(minI);
                columnStats->MaxValue = std::bit_cast<uint64_t>(maxI);
            }
        }
    }
}

void TParquetFileData::LoadColumnStats()
{
    auto metadata = FileReader->parquet_reader()->metadata();

    // Row count is always available from the parquet footer, even for a plain
    // parquet with none of our custom metadata; per-column stats below are
    // best-effort on top of it.
    auto stats = std::make_shared<TStats>();
    stats->RowCount = static_cast<uint64_t>(metadata->num_rows());
    Stats = stats;

    // Base layer: min/max/null_count from the standard parquet column
    // statistics (present in most files). Our custom blob below adds NDV and
    // histograms on top.
    LoadStandardColumnStats(*stats);

    auto kv = metadata->key_value_metadata();
    if (!kv) {
        return;
    }
    const int keyIdx = kv->FindKey("stats");
    if (keyIdx < 0) {
        return;
    }

    auto parsed = llvm::json::parse(kv->value(keyIdx));
    if (!parsed) {
        llvm::consumeError(parsed.takeError());
        return;
    }
    const llvm::json::Object* root = parsed->getAsObject();
    const llvm::json::Array* columns = root ? root->getArray("columns") : nullptr;
    if (!columns) {
        return;
    }

    // Physical types decide how min/max/histogram bit patterns are stored.
    std::unordered_map<std::string_view, size_t> indexByName;
    indexByName.reserve(FileNames.size());
    for (size_t i = 0; i < FileNames.size(); ++i) {
        indexByName.emplace(FileNames[i], i);
    }

    for (const auto& colValue : *columns) {
        const llvm::json::Object* col = colValue.getAsObject();
        auto name = col ? col->getString("name") : std::nullopt;
        if (!name) {
            continue;
        }
        auto found = indexByName.find(std::string_view(name->data(), name->size()));
        if (found == indexByName.end()) {
            continue;
        }
        const size_t idx = found->second;

        const auto& fieldType = FileSchema->field(static_cast<int>(idx))->type();
        const auto typeId = fieldType->id();
        const auto timestampUnit = typeId == arrow::Type::TIMESTAMP
            ? std::optional(static_cast<const arrow::TimestampType&>(*fieldType).unit()) : std::nullopt;
        const bool isFloat =
            typeId == arrow::Type::FLOAT || typeId == arrow::Type::DOUBLE;
        const bool isString =
            typeId == arrow::Type::STRING || typeId == arrow::Type::LARGE_STRING;

        // Store the raw 8-byte pattern matching the column's type: doubles keep
        // their bit representation, every other numeric is widened to int64, a TIMESTAMP
        // in microseconds, rounded `up` for an upper bound.
        auto encode = [&](const llvm::json::Value& v, bool up) -> std::optional<uint64_t> {
            if (isFloat) {
                if (auto d = v.getAsNumber()) {
                    return std::bit_cast<uint64_t>(*d);
                }
                return std::nullopt;
            }
            std::optional<int64_t> value = v.getAsInteger();
            if (!value) {
                if (auto d = v.getAsNumber()) {
                    value = static_cast<int64_t>(*d);
                }
            }
            if (value && timestampUnit) {
                value = TimestampStatMicros(*value, *timestampUnit, up);
            }
            return value ? std::optional(std::bit_cast<uint64_t>(*value)) : std::nullopt;
        };

        // Merge onto the standard stats already loaded for this column: the
        // blob owns NDV/histogram; min/max/null_count only fill gaps the
        // standard parquet statistics left empty.
        auto& columnStats = stats->ColumnStats[FileNames[idx]];
        if (!columnStats) {
            columnStats = std::make_shared<TStats::TColumnStats>();
        }
        if (auto ndv = col->getInteger("ndv")) {
            columnStats->Domain = static_cast<uint64_t>(*ndv);
        }
        columnStats->DomainIsExact = col->getBoolean("ndv_exact").value_or(false);
        if (!columnStats->NullCount) {
            if (auto nullCount = col->getInteger("null_count")) {
                columnStats->NullCount = static_cast<uint64_t>(*nullCount);
            }
        }

        if (!isString) {
            if (!columnStats->MinValue) {
                if (const auto* minValue = col->get("min")) {
                    columnStats->MinValue = encode(*minValue, false);
                }
            }
            if (!columnStats->MaxValue) {
                if (const auto* maxValue = col->get("max")) {
                    columnStats->MaxValue = encode(*maxValue, true);
                }
            }
            if (const llvm::json::Array* hist = col->getArray("histogram")) {
                columnStats->Histogram.clear();
                columnStats->Histogram.reserve(hist->size());
                for (const auto& bucket : *hist) {
                    if (auto encoded = encode(bucket, false)) {
                        columnStats->Histogram.push_back(*encoded);
                    }
                }
            }
        }
    }
}

TParquetSource::~TParquetSource() = default;

const TStatsPtr TParquetSource::Stats() const
{
    return File_->Stats;
}

TSchema TParquetFile::Schema(NQumir::NAst::TTypeFactory& types) const
{
    TSchema schema;
    schema.Columns.reserve(Data_->FileNames.size());
    for (size_t field = 0; field < Data_->FileNames.size(); ++field) {
        schema.Columns.push_back(ColumnSchemaOf(types, Data_->FileNames[field],
            Data_->FileSchema->field(static_cast<int>(field)), Data_->ColumnScanColumns[field] >= 0));
    }
    return schema;
}

const TStatsPtr TParquetFile::Stats() const
{
    return Data_->Stats;
}

const std::string& TParquetFile::Path() const
{
    return Data_->Path;
}

std::vector<NScheduler::TScanRowGroup> TParquetFile::ScanRowGroups() const
{
    return ScanRowGroupsForColumns(nullptr);
}

bool TParquetFile::HasOrderedIntegerRanges(std::string_view column, bool isSigned) const
{
    const auto field = std::ranges::find(Data_->FileNames, column);
    if (field == Data_->FileNames.end()) {
        return false;
    }
    const size_t index = field - Data_->FileNames.begin();
    auto normalize = [isSigned](unsigned __int128 value) {
        // Signed integer bounds are sign-extended to 64 bits by the reader.
        return static_cast<uint64_t>(value) ^ (isSigned ? (uint64_t{1} << 63) : 0);
    };

    uint64_t previousMax = 0;
    size_t nonemptyGroups = 0;
    for (const auto& ranges : Data_->RowGroupRanges) {
        const auto& range = ranges[index];
        if (!range.MayBeValue && !range.MayBeNull) {
            continue;
        }
        if (!range.HasBounds || range.MayBeNull || normalize(range.MinValue) < previousMax) {
            return false;
        }
        previousMax = normalize(range.MaxValue);
        ++nonemptyGroups;
    }
    return nonemptyGroups >= 2;
}

bool TParquetFile::MayContainIntegers(int rowGroup, std::string_view column, int64_t min, int64_t max) const
{
    const auto field = std::ranges::find(Data_->FileNames, column);
    if (field == Data_->FileNames.end() || rowGroup < 0
        || static_cast<size_t>(rowGroup) >= Data_->RowGroupRanges.size())
    {
        return true;
    }
    const auto& range = Data_->RowGroupRanges[static_cast<size_t>(rowGroup)][field - Data_->FileNames.begin()];
    if (!range.HasBounds || !range.I64Bounds) {
        return true;
    }
    const auto lo = static_cast<int64_t>(static_cast<uint64_t>(range.MinValue));
    const auto hi = static_cast<int64_t>(static_cast<uint64_t>(range.MaxValue));
    return lo <= max && min <= hi;
}

std::vector<NScheduler::TScanRowGroup> TParquetFile::ScanRowGroups(
    const std::unordered_set<std::string>& columnNames) const
{
    return ScanRowGroupsForColumns(&columnNames);
}

std::vector<NScheduler::TScanRowGroup> TParquetFile::ScanRowGroupsForColumns(
    const std::unordered_set<std::string>* columnNames) const
{
    if (!columnNames) {
        return Data_->RowGroups;
    }
    auto groups = Data_->RowGroups;
    const auto fields = FileColumnIndexes(*Data_, *columnNames);
    const auto metadata = Data_->FileReader->parquet_reader()->metadata();
    for (auto& group : groups) {
        group.ByteSize = 0;
        const auto rowGroup = metadata->RowGroup(static_cast<int>(group.RowGroup));
        for (int field : fields) {
            const int column = Data_->ColumnScanColumns[static_cast<size_t>(field)];
            if (column >= 0) {
                group.ByteSize += rowGroup->ColumnChunk(column)
                    ->total_uncompressed_size();
            }
        }
    }
    return groups;
}

std::vector<NScheduler::TScanRowGroup> TParquetFile::PruneRowGroups(
    NQumir::NAst::TTypeFactory& types,
    const NQumir::NAst::TExprPtr& predicate,
    std::string_view sourceAlias,
    const NKernel::TAnnotationContext& annotation,
    std::ostream* diagnostics,
    const std::unordered_set<std::string>* columnNames) const
{
    auto rowGroups = ScanRowGroupsForColumns(columnNames);
    if (!predicate) {
        return rowGroups;
    }
    auto evaluator = TRowGroupPredicateEvaluator::Compile(
        types, predicate, Schema(types), sourceAlias, annotation, diagnostics);
    if (!evaluator || Data_->RowGroupRanges.size() != Data_->RowGroups.size()) {
        return rowGroups;
    }

    std::vector<NScheduler::TScanRowGroup> kept;
    kept.reserve(rowGroups.size());
    for (const auto& group : rowGroups) {
        const size_t rg = group.RowGroup;
        const bool mayBeTrue = evaluator->MayBeTrue(Data_->RowGroupRanges[rg]);
        if (diagnostics) {
            *diagnostics << "row-group predicate: rg=" << rg
                         << " may_be_true=" << mayBeTrue;
            for (size_t column = 0;
                 column < Data_->RowGroupRanges[rg].size(); ++column)
            {
                const auto& range = Data_->RowGroupRanges[rg][column];
                *diagnostics << " col=" << Data_->FileNames[column]
                             << " bounds=" << range.HasBounds
                             << " min_bits=" << static_cast<uint64_t>(range.MinValue)
                             << " max_bits=" << static_cast<uint64_t>(range.MaxValue)
                             << " null=" << range.MayBeNull
                             << " value=" << range.MayBeValue;
            }
            *diagnostics << '\n';
        }
        if (mayBeTrue) {
            kept.push_back(group);
        }
    }
    return kept;
}

std::shared_ptr<const IPhysicalRowReader> TParquetRowLookup::CompileReader(
    std::span<const std::string> columnNames) const
{
    return std::make_shared<TParquetPhysicalRowReader>(
        Data_->Path, Data_->FileReader, columnNames, GetMemoryPool());
}

std::unique_ptr<IRowLookupSource> TParquetFile::MakeLookupSource() const
{
    return std::make_unique<TParquetRowLookup>(Data_);
}

// Parquet page sizes are not in the metadata. Writers cap a data page at 1 MiB
// uncompressed by default, so this yields a lower bound on the page count: a
// writer using smaller pages only makes the real lookup cheaper.
inline constexpr uint64_t ParquetPageSizeGuess = uint64_t{1} << 20;

std::optional<TLateMaterializationCost> TParquetRowLookup::EstimateLookup(
    std::span<const std::string> earlyColumns,
    std::span<const std::string> fetchColumns,
    uint64_t maxRows) const
{
    auto metadata = Data_->FileReader->parquet_reader()->metadata();
    std::unordered_map<std::string, int> columnIndexes;
    for (size_t field = 0; field < Data_->FileNames.size(); ++field) {
        columnIndexes.emplace(Data_->FileNames[field], Data_->ColumnScanColumns[field]);
    }

    auto normalize = [&](std::span<const std::string> columns)
        -> std::optional<std::vector<int>>
    {
        std::vector<int> result;
        std::unordered_set<int> seen;
        for (const auto& column : columns) {
            if (column == InternalRowIdColumnName) {
                continue;
            }
            auto it = columnIndexes.find(column);
            if (it == columnIndexes.end() || it->second < 0) {
                return std::nullopt;
            }
            if (seen.insert(it->second).second) {
                result.push_back(it->second);
            }
        }
        return result;
    };

    auto early = normalize(earlyColumns);
    auto fetch = normalize(fetchColumns);
    if (!early || !fetch || fetch->empty() || maxRows == 0) {
        return std::nullopt;
    }

    std::vector<int> eager = *early;
    std::unordered_set<int> eagerSet(eager.begin(), eager.end());
    for (int column : *fetch) {
        if (eagerSet.insert(column).second) {
            eager.push_back(column);
        }
    }

    auto bytesFor = [&](int rowGroup, const std::vector<int>& columns)
        -> std::optional<uint64_t>
    {
        uint64_t total = 0;
        for (int column : columns) {
            const int64_t bytes = metadata->RowGroup(rowGroup)
                ->ColumnChunk(column)->total_compressed_size();
            if (bytes < 0) {
                return std::nullopt;
            }
            total += static_cast<uint64_t>(bytes);
        }
        return total;
    };

    TLateMaterializationCost cost;
    std::vector<uint64_t> lookupByRowGroup;
    lookupByRowGroup.reserve(static_cast<size_t>(metadata->num_row_groups()));
    std::unordered_map<int, uint64_t> fetchBytes;
    std::unordered_map<int, uint64_t> fetchPages;
    for (int rg = 0; rg < metadata->num_row_groups(); ++rg) {
        auto eagerBytes = bytesFor(rg, eager);
        auto narrowBytes = bytesFor(rg, *early);
        auto lookupBytes = bytesFor(rg, *fetch);
        if (!eagerBytes || !narrowBytes || !lookupBytes) {
            return std::nullopt;
        }
        cost.EagerBytes += *eagerBytes;
        cost.NarrowBytes += *narrowBytes;
        lookupByRowGroup.push_back(*lookupBytes);
        for (int column : *fetch) {
            const auto chunk = metadata->RowGroup(rg)->ColumnChunk(column);
            const int64_t compressed = chunk->total_compressed_size();
            const int64_t uncompressed = chunk->total_uncompressed_size();
            if (compressed < 0 || uncompressed < 0) {
                return std::nullopt;
            }
            fetchBytes[column] += static_cast<uint64_t>(compressed);
            fetchPages[column] += std::max<uint64_t>(
                1,
                (static_cast<uint64_t>(uncompressed) + ParquetPageSizeGuess - 1)
                    / ParquetPageSizeGuess);
        }
    }
    std::ranges::sort(lookupByRowGroup, std::greater<>());
    const size_t touched = std::min<size_t>(
        static_cast<size_t>(maxRows), lookupByRowGroup.size());
    const uint64_t wholeChunkBytes = std::accumulate(
        lookupByRowGroup.begin(), lookupByRowGroup.begin() + touched,
        uint64_t{0});

    // A lookup reads pages, not whole column chunks: at most one page per
    // requested row per column. Charging a chunk per row, as the whole-chunk
    // bound does, overstates a wide fetch by an order of magnitude.
    uint64_t pageBytes = 0;
    for (const auto& [column, pages] : fetchPages) {
        const uint64_t bytes = fetchBytes[column];
        const uint64_t used = std::min<uint64_t>(maxRows, pages);
        // Split the division to keep the product inside 64 bits.
        pageBytes += bytes / pages * used + bytes % pages * used / pages;
    }
    cost.LookupBytes = std::min(pageBytes, wholeChunkBytes);
    return cost;
}

bool TParquetSource::Next(TRowSet& rowSet) {
    return Read(rowSet, nullptr);
}

// A batch of NextWindowed. It keeps the dictionaries of its codes: an output that takes a column
// of codes takes the batch, which may then outlive the source.
class TParquetBatchWindows final : public IBatchWindows {
public:
    TParquetBatchWindows(TParquetSource& source, std::vector<std::shared_ptr<const TScanDictionary>> dictionaries)
        : Source_(source)
        , Dictionaries_(std::move(dictionaries))
    {}

    size_t Window(size_t start, size_t rows, TRowSet& view) override
    {
        return Source_.Window(start, rows, view);
    }

private:
    TParquetSource& Source_;
    std::vector<std::shared_ptr<const TScanDictionary>> Dictionaries_;
};

bool TParquetSource::NextWindowed(TRowSet& rowSet, IScanFilter* filter) {
    try {
        const int64_t rows = NextBatchRows();
        if (!rows) {
            return false;
        }
        const size_t columns = SelectedColumns_.size() + (RowIdRequested() ? 1 : 0);
        if (!Windowed_) {
            Windowed_ = std::make_unique<TWindowed>(ColumnScans_.size(), columns);
        }
        auto& windowed = *Windowed_;
        if (windowed.Next != windowed.Rows) {
            throw std::logic_error("parquet source: a batch is read before the windows of the one before");
        }
        windowed.Filter = filter;
        windowed.KeyScans = filter ? KeyScans(filter->Columns()) : std::vector<size_t>{};
        windowed.Rows = rows;
        windowed.Next = 0;
        std::vector<std::shared_ptr<const TScanDictionary>> dictionaries(columns);
        for (size_t scan = 0; scan < ColumnScans_.size(); ++scan) {
            if (ColumnScans_[scan].Codes) {
                // Freed first, so the read takes the 1 MiB block of the batch before (2^18 codes of
                // 4 bytes) back from the pool rather than from the allocator.
                windowed.BatchReads[scan] = {};
                windowed.BatchReads[scan] = ColumnScans_[scan].Scan->Read(rows, nullptr, &windowed.Pool);
                dictionaries[ColumnScans_[scan].Position] = windowed.BatchReads[scan].Dictionary;
            }
        }
        windowed.Pool.Trim();
        rowSet = TRowSet{
            .ColumnCount = static_cast<int64_t>(columns),
            .RowCount = rows,
            .Columns = nullptr,
            .Selection = nullptr,
            .Hash = nullptr,
            .Destroy = DestroyBatchWindows,
            .Private = static_cast<IBatchWindows*>(new TParquetBatchWindows(*this, std::move(dictionaries))),
            .RefCount = 1,
        };
        return true;
    } catch (const parquet::ParquetException& error) {
        throw NQumir::TError(File_->Path + ": " + error.what());
    }
}

size_t TParquetSource::Window(size_t start, size_t rows, TRowSet& view) {
    try {
        return ReadWindow(start, static_cast<int64_t>(rows), view);
    } catch (const parquet::ParquetException& error) {
        throw NQumir::TError(File_->Path + ": " + error.what());
    }
}

size_t TParquetSource::ReadWindow(size_t start, int64_t rows, TRowSet& view) {
    auto& windowed = *Windowed_;
    if (static_cast<int64_t>(start) != windowed.Next || rows > windowed.Rows - windowed.Next) {
        throw std::logic_error("parquet source: the windows of a batch are read in order");
    }
    windowed.Next += rows;
    // The window before gives its buffers back for this one.
    for (auto& read : windowed.Reads) {
        read = {};
    }
    windowed.Decimals.clear();
    windowed.RowIds.reset();
    auto* filter = windowed.Filter;
    const uint8_t* selection = nullptr;
    size_t selected = static_cast<size_t>(rows);
    if (!windowed.KeyScans.empty() && filter->Begin(static_cast<size_t>(rows))) {
        selected = FilterKeys(rows, windowed.KeyScans, *filter, windowed.Reads, &windowed.Pool);
        if (!selected) {
            // The other columns of a window the filters drop are not decoded.
            for (size_t scan = 0; scan < ColumnScans_.size(); ++scan) {
                if (!windowed.Reads[scan].Values && !ColumnScans_[scan].Codes) {
                    ColumnScans_[scan].Scan->Skip(rows);
                }
            }
            Advance(rows, nullptr);
            windowed.Pool.Trim();
            return 0;
        }
        selection = filter->Selection();
    }
    auto& columns = windowed.Columns;
    std::ranges::fill(columns, TColumn{});
    for (size_t scan = 0; scan < ColumnScans_.size(); ++scan) {
        auto& column = columns[ColumnScans_[scan].Position];
        if (ColumnScans_[scan].Codes) {
            const auto& read = windowed.BatchReads[scan];
            column = ArrayColumn(read.Values, windowed.Decimals);
            column.Data += static_cast<int64_t>(start) * static_cast<int64_t>(sizeof(int32_t));
            column.MaskBitOffset += static_cast<int32_t>(start);
            column.Dictionary = &read.Dictionary->Handle;
            continue;
        }
        auto& read = windowed.Reads[scan];
        if (!read.Values) {
            read = ColumnScans_[scan].Scan->Read(rows, selection, &windowed.Pool);
        }
        column = ArrayColumn(read.Values, windowed.Decimals);
    }
    if (RowIdRequested()) {
        arrow::UInt64Builder rowIds(&windowed.Pool);
        if (auto status = rowIds.Reserve(rows); !status.ok()) {
            throw std::runtime_error(status.ToString());
        }
        Advance(rows, &rowIds);
        auto finished = rowIds.Finish();
        if (!finished.ok()) {
            throw std::runtime_error(finished.status().ToString());
        }
        windowed.RowIds = std::move(*finished);
        columns.back() = ArrayColumn(windowed.RowIds, windowed.Decimals);
    } else {
        Advance(rows, nullptr);
    }
    view = TRowSet{
        .ColumnCount = static_cast<int64_t>(columns.size()),
        .RowCount = rows,
        .Columns = columns.data(),
        .Selection = nullptr,
        .Hash = nullptr,
        .Destroy = nullptr,
        .Private = nullptr,
        .RefCount = 1,
    };
    if (filter && windowed.KeyScans.empty() && filter->Begin(static_cast<size_t>(rows))) {
        // The filter's keys are not all of fixed width: it runs over the decoded window.
        selected = filter->Filter(view);
        selection = selected ? filter->Selection() : nullptr;
    }
    if (selection) {
        view.Selection = const_cast<uint8_t*>(selection);
        view.Hash = const_cast<uint64_t*>(filter->Hashes());
    }
    windowed.Pool.Trim();
    return selected;
}

bool TParquetSource::NextFiltered(TRowSet& rowSet, IScanFilter& filter) {
    return Read(rowSet, &filter);
}

bool TParquetSource::Read(TRowSet& rowSet, IScanFilter* filter) {
    try {
        return ReadNext(rowSet, filter);
    } catch (const parquet::ParquetException& error) {
        // A corrupt page or row group is an error of the file, not the end of the data.
        throw NQumir::TError(File_->Path + ": " + error.what());
    }
}

std::vector<size_t> TParquetSource::KeyScans(std::span<const int64_t> columns) const
{
    std::vector<size_t> scans;
    for (const auto column : columns) {
        const auto found = std::ranges::find(ColumnScans_, static_cast<size_t>(column), &TColumnScan::Position);
        if (found == ColumnScans_.end() || !found->Scan->FixedWidth()) {
            return {};
        }
        scans.push_back(static_cast<size_t>(found - ColumnScans_.begin()));
    }
    return scans;
}

// The keys of the whole batch are decoded before the probe: interleaved, the pages of the
// decode and the Bloom words of the probe would evict each other from L2.
size_t TParquetSource::FilterKeys(
    int64_t rows, const std::vector<size_t>& scans, IScanFilter& filter, std::vector<TColumnRead>& reads,
    arrow::MemoryPool* pool)
{
    std::vector<TColumn> columns(SelectedColumns_.size() + (RowIdRequested() ? 1 : 0), TColumn{});
    for (const auto scan : scans) {
        reads[scan] = ColumnScans_[scan].Scan->Read(rows, nullptr, pool);
        const auto& values = reads[scan].Values;
        columns[ColumnScans_[scan].Position] = TColumn{
            .Data = NumericData(values),
            .Mask = values->null_count() > 0 ? values->null_bitmap_data() : nullptr,
            .MaskBitOffset = static_cast<int32_t>(values->offset()),
        };
    }
    TRowSet keys{
        .ColumnCount = static_cast<int64_t>(columns.size()),
        .RowCount = rows,
        .Columns = columns.data(),
        .Selection = nullptr,
        .Hash = nullptr,
        .Destroy = nullptr,
        .Private = nullptr,
        .RefCount = 1,
    };
    return filter.Filter(keys);
}

bool TParquetSource::NoRowsLeft() const {
    const auto rows = [&](size_t group) {
        return File_->RowGroups[static_cast<size_t>(ReaderRowGroups_[group])].RowCount;
    };
    // The windows that the last batch has still to read are handed out too.
    int64_t offset = ReaderRowOffset_ + (Windowed_ ? Windowed_->Rows - Windowed_->Next : 0);
    size_t group = ReaderRowGroupIndex_;
    while (group < ReaderRowGroups_.size() && offset >= rows(group)) {
        offset -= rows(group++);
    }
    return group == ReaderRowGroups_.size();
}

int64_t TParquetSource::NextBatchRows() {
    while (ReaderRowGroupIndex_ < ReaderRowGroups_.size() && ReaderRowOffset_ == RowGroupRows()) {
        ++ReaderRowGroupIndex_;
        ReaderRowOffset_ = 0;
    }
    if (ReaderRowGroupIndex_ == ReaderRowGroups_.size()) {
        for (auto& scan : ColumnScans_) {
            scan.Scan->Finish();
        }
        return 0;
    }
    // A batch reads on across row groups: small row groups do not make small batches.
    int64_t rows = RowGroupRows() - ReaderRowOffset_;
    for (size_t group = ReaderRowGroupIndex_ + 1; rows < BatchRows && group < ReaderRowGroups_.size(); ++group) {
        rows += File_->RowGroups[static_cast<size_t>(ReaderRowGroups_[group])].RowCount;
    }
    return std::min(rows, BatchRows);
}

bool TParquetSource::ReadNext(TRowSet& rowSet, IScanFilter* filter) {
    const int64_t rows = NextBatchRows();
    if (!rows) {
        return false;
    }
    std::vector<TColumnRead> reads(ColumnScans_.size());
    // The filter's keys are decoded first when they all can be.
    const auto keyScans = filter ? KeyScans(filter->Columns()) : std::vector<size_t>{};
    if (keyScans.empty()) {
        ReadBatch(rows, reads, rowSet);
        if (filter) {
            FilterBatch(rowSet, *filter);
        }
        return true;
    }
    if (!filter->Begin(static_cast<size_t>(rows))) {
        ReadBatch(rows, reads, rowSet);
        return true;
    }
    if (!FilterKeys(rows, keyScans, *filter, reads)) {
        // The other columns of a batch the filters drop are not decoded.
        for (size_t scan = 0; scan < ColumnScans_.size(); ++scan) {
            if (!reads[scan].Values) {
                ColumnScans_[scan].Scan->Skip(rows);
            }
        }
        Advance(rows, nullptr);
        rowSet = TRowSet{};
        return true;
    }
    ReadBatch(rows, reads, rowSet, filter->Selection());
    filter->Attach(rowSet);
    return true;
}

void TParquetSource::ReadBatch(
    int64_t rows, std::vector<TColumnRead>& reads, TRowSet& rowSet, const uint8_t* selection)
{
    std::vector<std::shared_ptr<const TScanDictionary>> dictionaries;
    std::vector<std::shared_ptr<arrow::Array>> columns;
    columns.reserve(SelectedColumns_.size());
    auto schema = BatchSchema_;
    size_t nextScan = 0;
    for (size_t position = 0; position < SelectedColumns_.size(); ++position) {
        if (nextScan == ColumnScans_.size() || ColumnScans_[nextScan].Position != position) {
            columns.push_back(std::make_shared<arrow::NullArray>(rows));
            continue;
        }
        auto& read = reads[nextScan];
        if (!read.Values) {
            read = ColumnScans_[nextScan].Scan->Read(rows, selection);
        }
        ++nextScan;
        auto& column = read.Values;
        const auto field = schema->field(static_cast<int>(position));
        if (column->type_id() != field->type()->id()) {
            // A STRING read past 2 GiB comes as LARGE_STRING.
            schema = schema->SetField(static_cast<int>(position), field->WithType(column->type())).ValueOrDie();
        }
        if (read.Dictionary) {
            dictionaries.resize(SelectedColumns_.size());
            dictionaries[position] = std::move(read.Dictionary);
        }
        columns.push_back(std::move(column));
    }
    auto batch = arrow::RecordBatch::Make(std::move(schema), rows, std::move(columns));
    std::optional<arrow::UInt64Builder> rowIds;
    if (RowIdRequested()) {
        rowIds.emplace(GetMemoryPool());
        if (auto status = rowIds->Reserve(rows); !status.ok()) {
            throw std::runtime_error(status.ToString());
        }
    }
    Advance(rows, rowIds ? &*rowIds : nullptr);
    if (rowIds) {
        auto rowIdArray = rowIds->Finish();
        if (!rowIdArray.ok()) {
            throw std::runtime_error(rowIdArray.status().ToString());
        }
        auto withRowIds = batch->AddColumn(
            batch->num_columns(),
            arrow::field(
                InternalRowIdColumnName,
                arrow::uint64(),
                false),
            *rowIdArray);
        if (!withRowIds.ok()) {
            throw std::runtime_error(withRowIds.status().ToString());
        }
        batch = std::move(*withRowIds);
    }
    RecordBatchToRowSet(std::move(batch), rowSet, std::move(dictionaries));
}

void TParquetSource::Advance(int64_t rows, arrow::UInt64Builder* rowIds) {
    for (int64_t left = rows; left > 0;) {
        if (ReaderRowOffset_ == RowGroupRows()) {
            ++ReaderRowGroupIndex_;
            ReaderRowOffset_ = 0;
            continue;
        }
        const int64_t count = std::min(left, RowGroupRows() - ReaderRowOffset_);
        if (rowIds) {
            const auto rowGroup = static_cast<uint32_t>(ReaderRowGroups_[ReaderRowGroupIndex_]);
            for (int64_t i = 0; i < count; ++i) {
                // The file metadata check in TParquetFileData proves that the
                // row-group id and row offset fit in the locator fields.
                rowIds->UnsafeAppend(MakeParquetRowIdUnchecked(
                    rowGroup, static_cast<uint32_t>(ReaderRowOffset_ + i)));
            }
        }
        ReaderRowOffset_ += count;
        left -= count;
    }
}

int64_t TParquetSource::RowGroupRows() const
{
    return File_->RowGroups[static_cast<size_t>(ReaderRowGroups_[ReaderRowGroupIndex_])].RowCount;
}

} // namespace NQdb
