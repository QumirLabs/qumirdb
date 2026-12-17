#pragma once

#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_set>
#include <vector>

#include <qumir/parser/ast.h>
#include <qdb/scheduler/lowering/scan_split.h>
#include <qdb/plan/ops/stats.h>
#include <qdb/plan/types/decimal_range.h>

#include "schema.h"
#include "io.h"

namespace NQdb {

namespace NKernel {
struct TAnnotationContext;
}

// A string column that a scan reads as dictionary codes (DictString).
struct TDictionaryColumn {
    std::string Name;
    // Whether the scan hashes the entries of each dictionary: a consumer of the column
    // hashes it (a group-by, join, shuffle or runtime filter key).
    bool NeedHashes = false;

    void Fields(this auto& self, auto& v)
    {
        v(self.Name);
        v(self.NeedHashes);
    }

    bool operator==(const TDictionaryColumn&) const = default;
};

struct ITable {
    virtual ~ITable() = default;

    // The scan reads `dictionaryColumns`, which DictionaryColumns chose, as codes.
    virtual std::unique_ptr<ISource> MakeSource(
        std::optional<std::vector<int>> rowGroups,
        std::optional<std::unordered_set<std::string>> restrictedColumns,
        std::vector<TDictionaryColumn> dictionaryColumns) const = 0;

    // The string columns among `columns` that a scan of `rowGroups` (nullopt: all) reads as
    // dictionary codes: every data page of each of their chunks is dictionary-encoded, with a
    // dictionary of less than half the chunk.
    virtual std::vector<std::string> DictionaryColumns(
        std::span<const std::string> /*columns*/,
        const std::optional<std::vector<int>>& /*rowGroups*/) const
    {
        return {};
    }

    virtual const TStatsPtr Stats() const = 0;
    virtual TSchema Schema(NQumir::NAst::TTypeFactory& types) const = 0;
    // Names the table wherever the graph runs; scan specs refer to it.
    virtual const std::string& Path() const = 0;
    // Random access by physical row locator; null if the table has none.
    virtual std::unique_ptr<IRowLookupSource> MakeLookupSource() const = 0;

    // A locality hint. It says nothing about order within each row group.
    virtual bool HasOrderedIntegerRanges(std::string_view, bool) const { return false; }

    // False only when the statistics of the row group bound the column's values,
    // as the scan reads them into i64 (DECIMAL unscaled), outside [min, max].
    virtual bool MayContainIntegers(int, std::string_view, int64_t, int64_t) const {
        return true;
    }

    // The unscaled values of a DECIMAL column lie in the hull of the min/max statistics
    // of its row groups; nullopt when a row group with values has none.
    virtual std::optional<TDecimalRange> DecimalRange(std::string_view /*column*/) const {
        return std::nullopt;
    }

    virtual std::vector<NScheduler::TScanRowGroup> PruneRowGroups(
        NQumir::NAst::TTypeFactory& types,
        const NQumir::NAst::TExprPtr& predicate,
        std::string_view sourceAlias,
        const NKernel::TAnnotationContext& annotation,
        std::ostream* diagnostics = nullptr,
        const std::unordered_set<std::string>* columnNames = nullptr) const = 0;
};

} // namespace NQdb
