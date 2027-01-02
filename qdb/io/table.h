#pragma once

#include <cstdint>
#include <expected>
#include <functional>
#include <iosfwd>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_set>
#include <vector>

#include <qumir/error.h>
#include <qumir/parser/ast.h>
#include <qdb/scheduler/lowering/scan_split.h>
#include <qdb/scheduler/pipeline_window.h>
#include <qdb/plan/ops/stats.h>

#include "schema.h"
#include "io_fwd.h"
#include "lateness.h"

namespace NQdb {

namespace NKernel {
struct TAnnotationContext;
}

// A string column that a scan reads as dictionary codes (DictString).
struct TDictionaryColumn {
    std::string Name;
    // Whether the scan hashes the entries of each dictionary and interns them in the
    // graph's TStringCodes: a group-by key.
    bool Interned = false;

    void Fields(this auto& self, auto& v)
    {
        v(self.Name);
        v(self.Interned);
    }

    bool operator==(const TDictionaryColumn&) const = default;
};

struct ITable {
    virtual ~ITable() = default;

    // The scan reads `dictionaryColumns`, which DictionaryColumns chose, as codes, and
    // interns those that ask for it in `stringCodes`.
    virtual std::unique_ptr<ISource> MakeSource(
        std::optional<std::vector<int>> rowGroups,
        std::optional<std::unordered_set<std::string>> restrictedColumns,
        std::vector<TDictionaryColumn> dictionaryColumns,
        std::shared_ptr<TStringCodes> stringCodes) const = 0;

    // The string columns among `columns` that a scan of `rowGroups` (nullopt: all) reads as
    // dictionary codes: every data page of each of their chunks is dictionary-encoded, with a
    // dictionary of less than half the chunk.
    virtual std::vector<std::string> DictionaryColumns(
        std::span<const std::string> /*columns*/,
        const std::optional<std::vector<int>>& /*rowGroups*/) const
    {
        return {};
    }

    // The bytes that a value of string `column` takes in a decoded row, on average.
    virtual double StringBytes(std::string_view /*column*/) const
    {
        return NScheduler::UnknownStringBytes;
    }

    virtual const TStatsPtr Stats() const = 0;
    virtual TSchema Schema(NQumir::NAst::TTypeFactory& types) const = 0;
    // Names the table wherever the graph runs; scan specs refer to it.
    virtual const std::string& Path() const = 0;
    // Random access by physical row locator; null if the table has none.
    virtual std::unique_ptr<IRowLookupSource> MakeLookupSource() const = 0;

    // A stream may never end, so a plan over it must not wait for its end.
    virtual bool IsStream() const {
        return false;
    }

    // The column of a stream whose event time its lateness and dedup TTL are in: the only one
    // that HOP of a windowed aggregate may read the time of.
    virtual std::optional<std::string> TimeColumn() const {
        return std::nullopt;
    }

    // The lateness of a stream's time column. Its `late` rules every late row of the table: at
    // the scan and at a windowed aggregate over it (wiki Stream-correctness-plan, stage 3).
    virtual TLateness Lateness() const {
        return {};
    }

    // The dedup of a stream, which its event-time scans apply (wiki Stream-correctness-plan, stage 5).
    virtual std::optional<TDedup> Dedup() const {
        return std::nullopt;
    }

    // Gets what PruneRowGroups needs from outside the process without blocking. Only qdbd calls
    // it, once per table of a query before lowering; `done` runs once, on any thread.
    virtual void Prepare(std::function<void(std::expected<void, NQumir::TError>)> done) const {
        done({});
    }

    // A locality hint. It says nothing about order within each row group.
    virtual bool HasOrderedIntegerRanges(std::string_view, bool) const { return false; }

    // False only when the statistics of the row group bound the column's values,
    // as the scan reads them into i64 (DECIMAL unscaled), outside [min, max].
    virtual bool MayContainIntegers(int, std::string_view, int64_t, int64_t) const {
        return true;
    }

    virtual std::vector<NScheduler::TScanRowGroup> PruneRowGroups(
        NQumir::NAst::TTypeFactory& types,
        const NQumir::NAst::TExprPtr& predicate,
        std::string_view sourceAlias,
        const NKernel::TAnnotationContext& annotation,
        std::ostream* diagnostics = nullptr,
        const std::unordered_set<std::string>* columnNames = nullptr) const = 0;
};

// The table that a scan's path names, on whichever node the graph runs; throws when it cannot
// open one.
using TTableResolver = std::function<std::shared_ptr<const ITable>(const std::string& path)>;

} // namespace NQdb
