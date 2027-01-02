#pragma once

#include <qdb/io/io.h>
#include <qdb/io/table.h>
#include <qdb/kernel/allocator.h>
#include <qdb/plan/ops/stats.h>
#include <qdb/scheduler/lowering/scan_split.h>

#include <qumir/parser/ast.h>

#include <arrow/type_fwd.h>

#include <memory>
#include <iosfwd>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_set>
#include <vector>

namespace NQdb {

class TParquetColumnScan;
struct TColumnRead;
struct TParquetFileData;

// Arrow memory pools are process singletons, so the choice is process-wide.
// Call it once at startup, before the first parquet file is opened.
void SetArrowMemoryPool(EMemoryAllocator allocator);

// A parquet table: the opened file shared by all of its scan sources. The file
// schema and statistics are loaded once; each source creates its own
// record-batch reader.
class TParquetFile : public ITable {
public:
    explicit TParquetFile(const std::string& path);
    ~TParquetFile();

    // nullopt row groups read the whole file and an empty list nothing;
    // nullopt columns read every file column.
    std::unique_ptr<ISource> MakeSource(
        std::optional<std::vector<int>> rowGroups = std::nullopt,
        std::optional<std::unordered_set<std::string>> restrictedColumns = std::nullopt,
        std::vector<TDictionaryColumn> dictionaryColumns = {},
        std::shared_ptr<TStringCodes> stringCodes = nullptr) const override;
    std::vector<std::string> DictionaryColumns(
        std::span<const std::string> columns,
        const std::optional<std::vector<int>>& rowGroups) const override;
    double StringBytes(std::string_view column) const override;

    TSchema Schema(NQumir::NAst::TTypeFactory& types) const override;
    const TStatsPtr Stats() const override;
    const std::string& Path() const override;
    std::unique_ptr<IRowLookupSource> MakeLookupSource() const override;
    std::vector<NScheduler::TScanRowGroup> ScanRowGroups() const;
    bool HasOrderedIntegerRanges(std::string_view column, bool isSigned) const override;
    bool MayContainIntegers(int rowGroup, std::string_view column, int64_t min, int64_t max) const override;
    // Estimate a planned projection without opening a reader.
    std::vector<NScheduler::TScanRowGroup> ScanRowGroups(
        const std::unordered_set<std::string>& columnNames) const;
    std::vector<NScheduler::TScanRowGroup> PruneRowGroups(
        NQumir::NAst::TTypeFactory& types,
        const NQumir::NAst::TExprPtr& predicate,
        std::string_view sourceAlias,
        const NKernel::TAnnotationContext& annotation,
        std::ostream* diagnostics = nullptr,
        const std::unordered_set<std::string>* columnNames = nullptr) const override;

private:
    std::vector<NScheduler::TScanRowGroup> ScanRowGroupsForColumns(
        const std::unordered_set<std::string>* columnNames) const;

    std::shared_ptr<TParquetFileData> Data_;
};

// A reader of one scan: the chosen row groups and columns of a parquet file.
class TParquetSource : public ISource {
public:
    ~TParquetSource();

    TSchema Schema(NQumir::NAst::TTypeFactory& types) const override;
    const TStatsPtr Stats() const override;
    bool Next(TRowSet& rowSet) override;
    bool NextFiltered(TRowSet& rowSet, IScanFilter& filter) override;
    bool NextWindowed(TRowSet& rowSet, IScanFilter* filter) override;
    bool NoRowsLeft() const override;

private:
    friend class TParquetFile;
    friend class TParquetBatchWindows;
    struct TWindowed;
    TParquetSource(
        std::shared_ptr<TParquetFileData> file,
        std::optional<std::vector<int>> rowGroups,
        std::optional<std::unordered_set<std::string>> restrictedColumns,
        std::vector<TDictionaryColumn> dictionaryColumns,
        std::shared_ptr<TStringCodes> stringCodes);

    std::vector<int> EffectiveRowGroups() const;
    std::vector<int> EffectiveFileColumnIndexes() const;

    void SelectColumns();
    void RefreshSchema();
    bool Read(TRowSet& rowSet, IScanFilter* filter);
    // The rows of the next batch, 0 after the last.
    int64_t NextBatchRows();
    // Read, with the errors of the Parquet reader not yet tied to the file.
    bool ReadNext(TRowSet& rowSet, IScanFilter* filter);
    // IBatchWindows::Window of the batch NextWindowed handed out last.
    size_t Window(size_t start, size_t rows, TRowSet& view);
    // Window, with the errors of the Parquet reader not yet tied to the file.
    size_t ReadWindow(size_t start, int64_t rows, TRowSet& view);
    // The ColumnScans_ of the row `columns` when they all are FixedWidth, else none.
    std::vector<size_t> KeyScans(std::span<const int64_t> columns) const;
    // Decodes the `scans` of a batch of `rows` into `reads`, from `pool` when given, and runs
    // `filter` over them: the rows it keeps.
    size_t FilterKeys(
        int64_t rows, const std::vector<size_t>& scans, IScanFilter& filter, std::vector<TColumnRead>& reads,
        arrow::MemoryPool* pool = nullptr);
    // The batch of the next `rows` rows: `reads` holds the columns already read. With
    // `selection`, the other columns are stored for the rows it keeps (TParquetColumnScan::Read).
    void ReadBatch(
        int64_t rows, std::vector<TColumnRead>& reads, TRowSet& rowSet, const uint8_t* selection = nullptr);
    // Moves the reader past the next `rows` rows, across row groups; appends their ids to
    // `rowIds` when given.
    void Advance(int64_t rows, arrow::UInt64Builder* rowIds);
    bool RowIdRequested() const;
    // The rows of the row group being read.
    int64_t RowGroupRows() const;

    std::shared_ptr<TParquetFileData> File_;
    // nullopt means the full file; an engaged empty vector is an empty scan.
    std::optional<std::vector<int>> RowGroups_;
    std::optional<std::unordered_set<std::string>> RestrictedColumns_;
    // String columns read as codes; each must be a column that ColumnScans_ read.
    std::vector<TDictionaryColumn> DictionaryColumns_;
    std::shared_ptr<TStringCodes> StringCodes_;
    // File fields in output order; ColumnScans_ read those of a type qdb has.
    std::vector<int> SelectedColumns_;
    struct TColumnScan {
        size_t Position = 0;
        // Whether the scan reads dictionary codes.
        bool Codes = false;
        std::unique_ptr<TParquetColumnScan> Scan;
    };
    std::vector<TColumnScan> ColumnScans_;
    std::shared_ptr<arrow::Schema> BatchSchema_;
    std::vector<int> ReaderRowGroups_;
    size_t ReaderRowGroupIndex_ = 0;
    int64_t ReaderRowOffset_ = 0;
    std::unique_ptr<TWindowed> Windowed_;
};

} // namespace NQdb
