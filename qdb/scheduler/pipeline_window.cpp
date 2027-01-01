#include "pipeline_window.h"

#include <algorithm>
#include <bit>
#include <charconv>
#include <fstream>
#include <string>
#include <string_view>

#if defined(__APPLE__)
#include <sys/sysctl.h>
#include <sys/types.h>
#endif

namespace NQdb::NScheduler {
namespace {

// A cache and the CPUs that share it.
struct TCache {
    size_t Bytes;
    size_t Cpus;
};

#if defined(__linux__)
std::optional<std::string> ReadLine(const std::string& path)
{
    std::ifstream in(path);
    std::string line;
    if (!in || !std::getline(in, line)) {
        return std::nullopt;
    }
    return line;
}

std::optional<size_t> ParseNumber(std::string_view text, std::string_view& rest)
{
    size_t value = 0;
    const auto [end, ec] = std::from_chars(text.data(), text.data() + text.size(), value);
    if (ec != std::errc{}) {
        return std::nullopt;
    }
    rest = text.substr(end - text.data());
    return value;
}

// "512K", "2M" or bytes.
std::optional<size_t> ParseSize(std::string_view text)
{
    std::string_view unit;
    auto value = ParseNumber(text, unit);
    if (!value) {
        return std::nullopt;
    }
    if (unit.starts_with('K')) {
        return *value << 10;
    }
    if (unit.starts_with('M')) {
        return *value << 20;
    }
    return value;
}

// The CPUs of a list such as "0-3,8".
std::optional<size_t> CountCpus(std::string_view list)
{
    size_t count = 0;
    while (!list.empty()) {
        std::string_view rest;
        auto first = ParseNumber(list, rest);
        if (!first) {
            return std::nullopt;
        }
        size_t last = *first;
        if (rest.starts_with('-')) {
            auto end = ParseNumber(rest.substr(1), rest);
            if (!end || *end < *first) {
                return std::nullopt;
            }
            last = *end;
        }
        count += last - *first + 1;
        list = rest.starts_with(',') ? rest.substr(1) : std::string_view{};
    }
    return count;
}

// sysfs rather than sysconf: glibc reports 0 for the L2 of some aarch64 cores.
std::optional<TCache> DetectCache(int level)
{
    for (int index = 0; index < 8; ++index) {
        const auto dir = "/sys/devices/system/cpu/cpu0/cache/index" + std::to_string(index) + "/";
        const auto found = ReadLine(dir + "level");
        if (!found) {
            break;
        }
        const auto type = ReadLine(dir + "type");
        if (*found != std::to_string(level) || type == "Instruction") {
            continue;
        }
        const auto size = ReadLine(dir + "size");
        const auto shared = ReadLine(dir + "shared_cpu_list");
        auto bytes = size ? ParseSize(*size) : std::nullopt;
        auto cpus = shared ? CountCpus(*shared) : std::nullopt;
        if (!bytes || *bytes == 0) {
            return std::nullopt;
        }
        return TCache{.Bytes = *bytes, .Cpus = std::max<size_t>(cpus.value_or(1), 1)};
    }
    return std::nullopt;
}
#elif defined(__APPLE__)
std::optional<int64_t> Sysctl(const char* name)
{
    int64_t value = 0;
    size_t size = sizeof(value);
    if (sysctlbyname(name, &value, &size, nullptr, 0) != 0 || value <= 0) {
        return std::nullopt;
    }
    return value;
}

// The performance cores: their L2 is shared by the cores of a cluster. They have no L3.
std::optional<TCache> DetectCache(int level)
{
    if (level != 2) {
        return std::nullopt;
    }
    auto bytes = Sysctl("hw.perflevel0.l2cachesize");
    auto cpus = Sysctl("hw.perflevel0.cpusperl2");
    if (!bytes) {
        bytes = Sysctl("hw.l2cachesize");
        cpus = std::nullopt;
    }
    if (!bytes) {
        return std::nullopt;
    }
    return TCache{
        .Bytes = static_cast<size_t>(*bytes),
        .Cpus = static_cast<size_t>(std::max<int64_t>(cpus.value_or(1), 1)),
    };
}
#else
std::optional<TCache> DetectCache(int)
{
    return std::nullopt;
}
#endif

} // namespace

std::optional<size_t> L2CacheBytesPerCore()
{
    static const auto l2 = DetectCache(2);
    return l2 ? std::optional(l2->Bytes / l2->Cpus) : std::nullopt;
}

size_t CacheBytesPerWorker(size_t workers)
{
    static const auto l3 = DetectCache(3);
    const size_t l2 = L2CacheBytesPerCore().value_or(FallbackL2CacheBytes);
    return l3 ? std::max(l2, l3->Bytes / std::clamp<size_t>(workers, 1, l3->Cpus) / 2) : l2;
}

int64_t PipelineWindowRows(double bytesPerRow)
{
    const auto l2 = L2CacheBytesPerCore();
    if (!l2) {
        return FallbackPipelineWindowRows;
    }
    const double rows = static_cast<double>(*l2) / 2 / std::max(bytesPerRow, 1.0);
    const auto clamped = static_cast<uint64_t>(std::clamp(rows, 1024.0, 8192.0));
    return static_cast<int64_t>(std::bit_floor(clamped));
}

} // namespace NQdb::NScheduler
