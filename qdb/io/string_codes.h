#pragma once

#include <cstdint>
#include <functional>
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
    // The codes of the `size` entries at `offsets` into `data` (as in TStringDictionary).
    std::vector<int32_t> Intern(const int64_t* offsets, const uint8_t* data, int64_t size);

private:
    struct THash {
        using is_transparent = void;

        size_t operator()(std::string_view value) const
        {
            return std::hash<std::string_view>{}(value);
        }
    };

    std::mutex Mutex_;
    std::unordered_map<std::string, int32_t, THash, std::equal_to<>> Codes_;
};

} // namespace NQdb
