#include "table_files.h"

#include <qdb/io/parquet/source.h>

#include <qumir/error.h>

#include <cerrno>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <system_error>
#include <utility>

namespace NQdb {

std::string TableFilePath(
    const std::string& dataDir, std::string_view table, std::span<const std::string_view> extensions)
{
    for (const auto extension : extensions) {
        if (table.ends_with(extension)) {
            return std::string(table);
        }
    }
    const auto base = dataDir.empty()
        ? std::string(table)
        : dataDir + "/" + std::string(table);
    std::string found;
    for (const auto extension : extensions) {
        auto path = base + std::string(extension);
        if (std::error_code error; !std::filesystem::is_regular_file(path, error)) {
            continue;
        }
        if (!found.empty()) {
            throw NQumir::TError("ambiguous table: both " + found + " and " + path + " exist");
        }
        found = std::move(path);
    }
    return found.empty()
        ? base + std::string(extensions.front())
        : found;
}

std::shared_ptr<const ITable> OpenTable(const std::string& path)
{
    if (path.ends_with(SyntheticTableExtension)) {
        std::ifstream in(path, std::ios::binary);
        if (!in) {
            throw NQumir::TError("cannot read table file " + path + ": " + std::strerror(errno));
        }
        // A directory opens as a stream with no text.
        if (std::error_code error; !std::filesystem::is_regular_file(path, error)) {
            throw NQumir::TError("cannot read table file " + path + ": not a regular file");
        }
        std::ostringstream text;
        text << in.rdbuf();
        auto table = TSyntheticTable::Load(text.str(), path);
        if (!table) {
            throw table.error();
        }
        return *table;
    }
    return std::make_shared<TParquetFile>(path);
}

} // namespace NQdb
