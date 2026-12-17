#include "string_codes.h"

namespace NQdb {

std::vector<int32_t> TStringCodes::Intern(const int64_t* offsets, const uint8_t* data, int64_t size)
{
    std::vector<int32_t> codes(static_cast<size_t>(size));
    std::lock_guard lock(Mutex_);
    for (int64_t i = 0; i < size; ++i) {
        const std::string_view entry(
            reinterpret_cast<const char*>(data) + offsets[i], static_cast<size_t>(offsets[i + 1] - offsets[i]));
        auto found = Codes_.find(entry);
        if (found == Codes_.end()) {
            found = Codes_.emplace(std::string(entry), static_cast<int32_t>(Codes_.size())).first;
        }
        codes[static_cast<size_t>(i)] = found->second;
    }
    return codes;
}

} // namespace NQdb
