#pragma once

#include <qdb/io/io_fwd.h>

#include <cstdint>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace NQdb {

// The codes of the strings of a graph's interned dictionary columns: the scans give each
// dictionary entry the code of its string here, so equal strings of any two dictionaries
// share a code and a group key compares codes instead of bytes. It keeps each distinct
// string once, at most the sum of the chunk dictionaries the scans read.
class TStringCodes {
public:
    // The codes of the `size` entries at `offsets` into `data` (as in TStringDictionary),
    // whose qdb_string_hash_bytes are `hashes`.
    std::vector<int32_t> Intern(const int64_t* offsets, const uint8_t* data, const uint64_t* hashes, int64_t size);

private:
    struct TEntry {
        uint64_t Hash;
        std::string_view Bytes;
    };

    struct TKey {
        uint64_t Hash;
        std::string Bytes;
    };

    struct THash {
        using is_transparent = void;

        size_t operator()(const TEntry& entry) const
        {
            return entry.Hash;
        }

        size_t operator()(const TKey& key) const
        {
            return key.Hash;
        }
    };

    struct TEqual {
        using is_transparent = void;

        bool operator()(const auto& left, const auto& right) const
        {
            return left.Hash == right.Hash && std::string_view(left.Bytes) == std::string_view(right.Bytes);
        }
    };

    std::mutex Mutex_;
    std::unordered_map<TKey, int32_t, THash, TEqual> Codes_;
};

} // namespace NQdb
