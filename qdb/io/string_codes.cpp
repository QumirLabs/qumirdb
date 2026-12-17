#include "string_codes.h"

namespace NQdb {

std::vector<int32_t> TStringCodes::Intern(
    const int64_t* offsets, const uint8_t* data, const uint64_t* hashes, int64_t size)
{
    const auto entry = [&](int64_t i) {
        return TEntry{hashes[i], {reinterpret_cast<const char*>(data) + offsets[i],
            static_cast<size_t>(offsets[i + 1] - offsets[i])}};
    };
    std::vector<int32_t> codes(static_cast<size_t>(size));
    std::vector<int64_t> missing;
    {
        std::lock_guard lock(Mutex_);
        for (int64_t i = 0; i < size; ++i) {
            if (auto found = Codes_.find(entry(i)); found != Codes_.end()) {
                codes[static_cast<size_t>(i)] = found->second;
            } else {
                missing.push_back(i);
            }
        }
    }
    if (missing.empty()) {
        return codes;
    }
    // New strings are copied outside the lock; another scan may intern them meanwhile.
    std::vector<TKey> keys;
    keys.reserve(missing.size());
    for (const auto i : missing) {
        const auto e = entry(i);
        keys.push_back({e.Hash, std::string(e.Bytes)});
    }
    std::lock_guard lock(Mutex_);
    for (size_t j = 0; j < missing.size(); ++j) {
        const auto code = static_cast<int32_t>(Codes_.size());
        codes[static_cast<size_t>(missing[j])] = Codes_.try_emplace(std::move(keys[j]), code).first->second;
    }
    return codes;
}

} // namespace NQdb
