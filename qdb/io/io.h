#pragma once

#include <qdb/io/physical_row_id.h>

#include <algorithm>
#include <cstdint>
#include <expected>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>

#include <qdb/io/schema.h>
#include <qdb/plan/internal_names.h>
#include <qdb/plan/ops/stats.h>

#include <qumir/error.h>

namespace NQdb {

// The entries of a dictionary-encoded string column of one batch. A scan copies
// the dictionary of a Parquet column chunk once and shares it with its batches.
struct TStringDictionary {
    int64_t Size; // entries, at least 1: a code of any row is in bounds
    const int64_t* Offsets; // Size + 1 offsets into Data, from 0
    const uint8_t* Data;
    // qdb_string_hash_bytes of each entry; null when the column is not interned.
    const uint64_t* Hashes;
    // The code of each entry in the query's TStringCodes, which equal strings share; null
    // when the column is not interned.
    const int32_t* Codes;
};

struct TColumn {
    // Fixed-width values and bits cover every row: a null's value is unspecified but readable.
    char* Data;
    int32_t DataBitOffset = 0; // bit offset for bitmap-backed columns (bool)
    const uint8_t* Mask; // Arrow null bitmap; nullptr if all valid
    int32_t MaskBitOffset = 0;
    // Raw offsets for variable-length types; null for fixed-width. Row r of a string is at
    // Data + Offsets[r] - Offsets[0]. A batch that crosses a task boundary has Offsets[0] == 0,
    // so host code reads Data + Offsets[r]; only a kernel's window inside a batch starts past 0.
    void* Offsets;
    uint8_t OffsetWidth; // 4 for STRING, 8 for LARGE_STRING, 0 otherwise
    // The dictionary of a DictString column, whose Data holds an int32 code per row (0 for
    // a NULL row); null in any other column, as a pipeline's output keeps the batch of a
    // column that has one.
    const TStringDictionary* Dictionary = nullptr;
};

// Mirrored by TColumn in qumirdb.oz, ColumnType in qumirdb.cpp and the exported browser layout.
static_assert(sizeof(TColumn) == 56);
static_assert(sizeof(TStringDictionary) == 40);

struct TRowSet {
    TColumn* Columns;
    int64_t ColumnCount;
    int64_t RowCount;
    // nullptr = all rows selected; Selection[i]==0 skips row i. A skipped row's
    // fixed-width slot and mask bit hold undefined bits, its string is empty, and
    // no hash or key comparison reads it.
    uint8_t* Selection;
    // nullptr = not precomputed; otherwise Hash[i] is a shuffle-consistent
    // rh_hash of row i's key for every selected row. The slot of an unselected
    // row holds no hash and must not be read.
    uint64_t* Hash;

    void (*Destroy)(TRowSet*);
    void* Private;
    int64_t RefCount;
};

inline void Retain(TRowSet* rs) {
    ++rs->RefCount;
}

// The rows of `rows` that `selection` selects: all without one.
inline size_t SelectedRows(size_t rows, const uint8_t* selection) {
    return selection
        ? static_cast<size_t>(std::count_if(selection, selection + rows, [](uint8_t value) { return value != 0; }))
        : rows;
}

inline void Release(TRowSet* rs) {
    if (--rs->RefCount == 0 && rs->Destroy) {
        rs->Destroy(rs);
    }
}

// A filter that a scan runs on each batch as it reads it: over the filter's columns, decoded
// first, before the other columns.
class IScanFilter {
public:
    virtual ~IScanFilter() = default;
    // The columns of the scan's rows that it reads.
    virtual std::span<const int64_t> Columns() const = 0;
    // Before a batch of `rows`, of which `selection`, when given, selects some; false passes
    // the batch on unfiltered.
    virtual bool Begin(size_t rows, const uint8_t* selection = nullptr) = 0;
    // The rows of `batch`, which holds Columns(), that it keeps; none drops the batch.
    virtual size_t Filter(TRowSet& batch) = 0;
    // After Filter: a nonzero byte for each row of the batch it keeps.
    virtual const uint8_t* Selection() const = 0;
    // After Filter: the hashes of the rows it keeps, which go on with them, or null.
    virtual const uint64_t* Hashes() const = 0;
    // Gives `batch`, which Filter kept, the selection of its rows and their hashes.
    virtual void Attach(TRowSet& batch) = 0;
};

// Runs `filter` over the whole of `batch`; a batch it keeps no row of is released and
// left empty.
inline void FilterBatch(TRowSet& batch, IScanFilter& filter) {
    if (!filter.Begin(static_cast<size_t>(batch.RowCount), batch.Selection)) {
        return;
    }
    if (filter.Filter(batch) == 0) {
        Release(&batch);
        batch = TRowSet{};
        return;
    }
    filter.Attach(batch);
}

// Wakes the task of a source that waits for its rows; any thread may call it.
using TSourceWake = std::function<void()>;

// A batch whose columns its source decodes a window at a time, as a pipeline asks for them
// (kernel/state/pipeline.oz): a window stays in cache from its decode to the pipeline's sink.
// Such a batch has no columns of its own; its Private is the IBatchWindows and its Destroy is
// DestroyBatchWindows. Only the task that reads its source reads its windows; an output that
// takes the batch for its columns of codes keeps it for their dictionaries.
class IBatchWindows {
public:
    virtual ~IBatchWindows() = default;
    // Points `view` at the rows [start, start + rows) of the batch, the next window, which
    // stay valid until the next call; the scan's filter selects them. Returns the rows
    // selected, 0 for none.
    virtual size_t Window(size_t start, size_t rows, TRowSet& view) = 0;
};

void DestroyBatchWindows(TRowSet* batch);

struct ISource;

// The next batch of `source` for a scan that probes `filter`, if any: windowed when a pipeline
// reads the batches in the scan's task (ISource::NextWindowed).
inline bool ReadSource(ISource& source, TRowSet& rowSet, IScanFilter* filter, bool windowed);

struct ISource {
    virtual ~ISource() = default;
    virtual TSchema Schema(NQumir::NAst::TTypeFactory& types) const = 0;
    virtual const TStatsPtr Stats() const = 0;
    virtual bool Next(TRowSet& rowSet) = 0;
    // Next, keeping the rows of each batch that `filter` selects; a batch it drops whole
    // comes back empty, and the caller reads on. A source that decodes
    // its columns itself runs it before it decodes the others.
    virtual bool NextFiltered(TRowSet& rowSet, IScanFilter& filter) = 0;
    // For a source fed from outside: after a false Next, whether its rows have not come yet
    // rather than ended. It then calls the wake it was bound once they or their end come. An
    // empty wake, bound once its graph stops, makes it let go of its feed.
    virtual bool Waiting() const {
        return false;
    }
    virtual void BindWake(TSourceWake) {}
    // For a pipeline that reads the batches in its own task: a source that decodes its columns
    // itself hands out IBatchWindows batches and runs `filter` per window; others, as test
    // sources, read on as Next or NextFiltered.
    virtual bool NextWindowed(TRowSet& rowSet, IScanFilter* filter)
    {
        return ReadSource(*this, rowSet, filter, false);
    }
};

inline bool ReadSource(ISource& source, TRowSet& rowSet, IScanFilter* filter, bool windowed)
{
    if (windowed) {
        return source.NextWindowed(rowSet, filter);
    }
    return filter ? source.NextFiltered(rowSet, *filter) : source.Next(rowSet);
}

class IPhysicalRowReader {
public:
    virtual ~IPhysicalRowReader() = default;

    virtual std::expected<void, NQumir::TError> ReadRows(
        std::span<const TPhysicalRowId> rowIds,
        TRowSet& output) const = 0;
};

inline const std::string InternalRowIdColumnName = InternalName("row_id");

// Conservative byte estimates used by the logical late-materialization rule.
// Sources that cannot provide stable physical row locators simply do not
// implement IRowLookupSource.
struct TLateMaterializationCost {
    uint64_t EagerBytes = 0;
    uint64_t NarrowBytes = 0;
    uint64_t LookupBytes = 0;
};

class IRowLookupSource {
public:
    virtual ~IRowLookupSource() = default;

    virtual std::optional<TLateMaterializationCost> EstimateLookup(
        std::span<const std::string> earlyColumns,
        std::span<const std::string> fetchColumns,
        uint64_t maxRows) const = 0;
    // Random-access reader of the given columns; null if it cannot be built.
    virtual std::shared_ptr<const IPhysicalRowReader> CompileReader(
        std::span<const std::string> columnNames) const = 0;
};

struct ISink {
    virtual ~ISink() = default;
    virtual void Write(const TRowSet& rowSet) = 0;
    virtual void Flush() {}
};

} // namespace NQdb
