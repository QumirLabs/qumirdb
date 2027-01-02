#pragma once

#include <qdb/io/io_fwd.h>
#include <qdb/io/lateness.h>
#include <qdb/io/physical_row_id.h>
#include <qdb/io/rowset.h>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <expected>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>

#include <qdb/io/schema.h>
#include <qdb/plan/internal_names.h>
#include <qdb/plan/ops/stats.h>

#include <qumir/error.h>

namespace NQdb {

// The rows of `rows` that `selection` selects: all without one.
inline size_t SelectedRows(size_t rows, const uint8_t* selection) {
    return selection
        ? static_cast<size_t>(std::count_if(selection, selection + rows, [](uint8_t value) { return value != 0; }))
        : rows;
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

// Wakes the task of a source that waits for its rows, at `time`: at once for a time that has
// come, as the default one has. The wake comes no earlier than `time`; a source asks once per
// due time. Any thread may call it.
using TSourceWake = std::function<void(std::chrono::steady_clock::time_point time)>;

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
    // rather than ended. It then calls the wake it was bound once they or their end come, or
    // with the time they are due. An empty wake, bound once its graph stops, lets it go.
    virtual bool Waiting() const {
        return false;
    }
    // Whether every row is handed out, so that the next Next gives false. Also false when the
    // source cannot tell, as a stream.
    virtual bool NoRowsLeft() const {
        return false;
    }
    virtual void BindWake(TSourceWake) {}
    // Event time (Watermarks-plan), before the first read: the source reports Watermark() of
    // `column` and checks its rows by the lateness of its table (TLateness): a late row fails the
    // query or is dropped and counted; with the dedup of its table (TDedup) a repeated key is dropped
    // and counted too, and more than `maxDedupKeys` keys kept fail the query. Only stream scans are
    // asked, so a source that cannot is a bug.
    virtual void TrackEventTime(const std::string& column, uint64_t maxDedupKeys)
    {
        throw std::logic_error("the source cannot track the event time of column " + column);
    }
    // W on HOP's time order: max(0, the max time read - the lateness), 0 before any. A row with a
    // NULL time leaves it as it is (HOP drops such rows).
    virtual uint64_t Watermark() const
    {
        return 0;
    }
    // Whether the source is idle: it has read all its input has for now and had no row for the
    // idle timeout of its table. Its lane then sends an idle mark, and the merges leave it out of
    // their minimum watermark until it reads a row (wiki Stream-correctness-plan, stage 4).
    virtual bool Idle() const
    {
        return false;
    }
    // The late and the duplicate rows it dropped; any thread may read them while the scan runs.
    virtual TDroppedRows DroppedRows() const
    {
        return {};
    }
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
