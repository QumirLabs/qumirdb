#pragma once

#include <chrono>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>

#include <sys/types.h>

#include <qdb/io/table.h>

namespace NQdb {

// Tables opened by path (OpenTable), shared by planning and by the graphs a node
// materializes. An entry is reused while the file's identity is unchanged.
// Thread-safe: the map is under a mutex, which is not held while a file is opened.
class TTableCache {
public:
    // Throws on a file that cannot be opened.
    std::shared_ptr<const ITable> Open(const std::string& path);

private:
    // A replaced file can keep its mtime (cp -p, rsync -t), so the identity is wider.
    struct TFileIdentity {
        dev_t Device;
        ino_t Inode;
        std::uintmax_t Size;
        std::chrono::file_clock::time_point MTime;

        bool operator==(const TFileIdentity&) const = default;
    };

    struct TEntry {
        std::shared_ptr<const ITable> Table;
        TFileIdentity Identity;
    };

    static TFileIdentity GetFileIdentity(const std::string& path);

    std::mutex Mutex_;
    std::unordered_map<std::string, TEntry> Tables_;
};

} // namespace NQdb
