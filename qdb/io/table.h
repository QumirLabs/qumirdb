#pragma once

#include <cstdint>
#include <vector>
#include <unordered_set>
#include <optional>
#include <string>
#include <string_view>

#include <qumir/parser/ast.h>
#include <qdb/scheduler/lowering/scan_split.h>
#include <qdb/plan/ops/stats.h>

#include "schema.h"
#include "io.h"

namespace NQdb {

namespace NKernel {
struct TAnnotationContext;
}

struct ITable {
    virtual ~ITable() = default;

    virtual std::unique_ptr<ISource> MakeSource(
        std::optional<std::vector<int>> rowGroups,
        std::optional<std::unordered_set<std::string>> restrictedColumns) const = 0;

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

    virtual std::vector<NScheduler::TScanRowGroup> PruneRowGroups(
        NQumir::NAst::TTypeFactory& types,
        const NQumir::NAst::TExprPtr& predicate,
        std::string_view sourceAlias,
        const NKernel::TAnnotationContext& annotation,
        std::ostream* diagnostics = nullptr,
        const std::unordered_set<std::string>* columnNames = nullptr) const = 0;
};

} // namespace NQdb
