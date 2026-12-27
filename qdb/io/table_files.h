#pragma once

#include <qdb/io/synthetic/table.h>
#include <qdb/io/table.h>

#include <array>
#include <memory>
#include <span>
#include <string>
#include <string_view>

namespace NQdb {

// The extensions of the table files that OpenTable opens. A table without a file is taken for the
// first, Parquet, so that opening it names the file that is missing.
inline constexpr std::array<std::string_view, 2> TableExtensions = {".parquet", SyntheticTableExtension};

// The file of `table` in `dataDir` (empty: the working directory): `table` itself when it ends with
// one of `extensions`, else <table> with the one extension whose regular file exists, or with the
// first when none does. Throws NQumir::TError when the files of two extensions exist.
std::string TableFilePath(
    const std::string& dataDir, std::string_view table, std::span<const std::string_view> extensions);

// The table of a file with one of TableExtensions; throws when it cannot open it.
std::shared_ptr<const ITable> OpenTable(const std::string& path);

} // namespace NQdb
