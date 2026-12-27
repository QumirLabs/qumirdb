#pragma once

#include "source.h"

#include <qdb/io/table.h>

#include <qumir/error.h>

#include <expected>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_set>
#include <vector>

namespace NQdb {

// The extension of a synthetic table file in a data directory.
inline constexpr std::string_view SyntheticTableExtension = ".synthetic";

// A stream generated on a virtual clock from its ini file (wiki Stream-correctness-plan, stage 0):
// the same file gives the same rows on every platform. Its row groups are its partitions, each of
// which ends after its rows.
class TSyntheticTable final : public ITable {
public:
    // Reads the table file at `path`; an error names the file and the key at fault.
    static std::expected<std::shared_ptr<const TSyntheticTable>, NQumir::TError> Load(const std::string& path);

    std::unique_ptr<ISource> MakeSource(
        std::optional<std::vector<int>> rowGroups,
        std::optional<std::unordered_set<std::string>> restrictedColumns,
        std::vector<TDictionaryColumn> dictionaryColumns,
        std::shared_ptr<TStringCodes> stringCodes) const override;
    TSchema Schema(NQumir::NAst::TTypeFactory& types) const override;
    const TStatsPtr Stats() const override;
    const std::string& Path() const override;
    std::unique_ptr<IRowLookupSource> MakeLookupSource() const override;
    bool IsStream() const override;
    std::vector<NScheduler::TScanRowGroup> PruneRowGroups(
        NQumir::NAst::TTypeFactory& types,
        const NQumir::NAst::TExprPtr& predicate,
        std::string_view sourceAlias,
        const NKernel::TAnnotationContext& annotation,
        std::ostream* diagnostics = nullptr,
        const std::unordered_set<std::string>* columnNames = nullptr) const override;

private:
    TSyntheticTable(std::string path, std::shared_ptr<const TSyntheticSpec> spec);

    const std::string Path_;
    const std::shared_ptr<const TSyntheticSpec> Spec_;
};

} // namespace NQdb
