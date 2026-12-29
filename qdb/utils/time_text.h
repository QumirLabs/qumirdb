#pragma once

#include <charconv>
#include <cstdint>
#include <cstdio>
#include <optional>
#include <string>
#include <string_view>

// The text of DATE, TIMESTAMP and INTERVAL values in results, and its inverse. The engine prints
// it and qdbc reads it back, so this header depends on nothing of the engine.

namespace NQdb {

inline constexpr int64_t MicrosPerDay = 86'400'000'000;

// The ISO 8601 date of a day count since 1970-01-01 in the proleptic Gregorian calendar,
// as qdb_string_from_date prints it: at least four year digits and a minus sign when
// negative. Howard Hinnant's civil_from_days ("chrono-Compatible Low-Level Date
// Algorithms").
inline std::string FormatDate(int64_t days) {
    const int64_t z = days + 719468;
    const int64_t era = (z >= 0 ? z : z - 146096) / 146097;
    const int64_t doe = z - era * 146097;
    const int64_t yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    const int64_t doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    const int64_t mp = (5 * doy + 2) / 153;
    const int day = static_cast<int>(doy - (153 * mp + 2) / 5 + 1);
    const int month = static_cast<int>(mp < 10 ? mp + 3 : mp - 9);
    const int64_t year = yoe + era * 400 + (month <= 2);
    char buf[40];
    const int size = std::snprintf(buf, sizeof(buf), year < 0 ? "-%04lld-%02d-%02d" : "%04lld-%02d-%02d",
        static_cast<long long>(year < 0 ? -year : year), month, day);
    return std::string(buf, static_cast<size_t>(size));
}

// The ISO 8601 UTC text of a TIMESTAMP, as qdb_string_from_timestamp prints it. A year
// outside 0000..9999 has a sign and at least five digits (ISO 8601 expanded years).
inline std::string FormatTimestamp(int64_t micros) {
    // Floor division: an instant before 1970 belongs to the day that starts before it.
    // The remainder is adjusted, not multiplied back: days * MicrosPerDay overflows near INT64_MIN.
    int64_t days = micros / MicrosPerDay;
    int64_t time = micros % MicrosPerDay;
    if (time < 0) {
        time += MicrosPerDay;
        --days;
    }
    char buf[32];
    const int size = std::snprintf(buf, sizeof(buf), "T%02d:%02d:%02d.%06dZ",
        static_cast<int>(time / 3'600'000'000), static_cast<int>(time / 60'000'000 % 60),
        static_cast<int>(time / 1'000'000 % 60), static_cast<int>(time % 1'000'000));
    std::string date = FormatDate(days);
    if (date[0] != '-' && date.size() > 10) {
        date.insert(0, "+");
    } else if (date[0] == '-' && date.size() == 11) {
        date.insert(1, "0");
    }
    return date + std::string(buf, static_cast<size_t>(size));
}

// The text of an INTERVAL in results: an XML Schema xs:dayTimeDuration with every field
// and six fraction digits, [-]PnDTnHnMn.nnnnnnS.
// Hours stay below 24 and minutes and seconds below 60; a day is exactly 86400 s.
inline std::string FormatInterval(int64_t micros) {
    const uint64_t magnitude = micros < 0 ? 0 - static_cast<uint64_t>(micros) : static_cast<uint64_t>(micros);
    const uint64_t time = magnitude % MicrosPerDay;
    char buf[64];
    const int size = std::snprintf(buf, sizeof(buf), "%sP%lluDT%lluH%lluM%llu.%06lluS", micros < 0 ? "-" : "",
        static_cast<unsigned long long>(magnitude / MicrosPerDay),
        static_cast<unsigned long long>(time / 3'600'000'000),
        static_cast<unsigned long long>(time / 60'000'000 % 60),
        static_cast<unsigned long long>(time / 1'000'000 % 60),
        static_cast<unsigned long long>(time % 1'000'000));
    return std::string(buf, static_cast<size_t>(size));
}

namespace NTimeText {

// Takes `count` digits from the front of `rest`; no sign, no space.
inline bool TakeDigits(std::string_view& rest, size_t count, uint64_t& value) {
    if (count == 0 || count > rest.size()) {
        return false;
    }
    const char* end = rest.data() + count;
    const auto [ptr, ec] = std::from_chars(rest.data(), end, value);
    if (ec != std::errc() || ptr != end) {
        return false;
    }
    rest.remove_prefix(count);
    return true;
}

// Takes at least `minDigits` digits up to `separator`, and the separator.
inline bool TakeDigitsUntil(std::string_view& rest, char separator, size_t minDigits, uint64_t& value) {
    const size_t count = rest.find(separator);
    if (count == std::string_view::npos || count < minDigits || !TakeDigits(rest, count, value)) {
        return false;
    }
    rest.remove_prefix(1);
    return true;
}

inline bool TakeChar(std::string_view& rest, char c) {
    if (!rest.starts_with(c)) {
        return false;
    }
    rest.remove_prefix(1);
    return true;
}

inline bool FitsInt64(__int128 value) {
    return value >= INT64_MIN && value <= INT64_MAX;
}

} // namespace NTimeText

// The day count of a FormatDate text, else nullopt. Howard Hinnant's days_from_civil, the
// inverse of the civil_from_days above.
inline std::optional<int64_t> ParseDateText(std::string_view text) {
    using namespace NTimeText;
    const bool negative = TakeChar(text, '-');
    uint64_t year = 0;
    uint64_t month = 0;
    uint64_t day = 0;
    if (!TakeDigitsUntil(text, '-', 4, year) || !TakeDigits(text, 2, month) || !TakeChar(text, '-')
        || !TakeDigits(text, 2, day) || !text.empty() || month < 1 || month > 12 || day < 1)
    {
        return std::nullopt;
    }
    const __int128 y = negative ? -static_cast<__int128>(year) : static_cast<__int128>(year);
    constexpr uint64_t monthDays[12] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
    const bool leap = y % 4 == 0 && (y % 100 != 0 || y % 400 == 0);
    if (day > monthDays[month - 1] + (month == 2 && leap)) {
        return std::nullopt;
    }
    const __int128 marchYear = y - (month <= 2);
    const __int128 era = (marchYear >= 0 ? marchYear : marchYear - 399) / 400;
    const __int128 yoe = marchYear - era * 400;
    const __int128 doy = (153 * (month > 2 ? month - 3 : month + 9) + 2) / 5 + day - 1;
    const __int128 doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    const __int128 days = era * 146097 + doe - 719468;
    if (!FitsInt64(days)) {
        return std::nullopt;
    }
    return static_cast<int64_t>(days);
}

// The microseconds of a FormatTimestamp text, else nullopt.
inline std::optional<int64_t> ParseTimestampText(std::string_view text) {
    using namespace NTimeText;
    const size_t time = text.find('T');
    if (time == std::string_view::npos) {
        return std::nullopt;
    }
    std::string_view date = text.substr(0, time);
    // Years after 9999 have a plus sign; before 0000, a minus sign and five digits.
    TakeChar(date, '+');
    const auto days = ParseDateText(date);
    std::string_view rest = text.substr(time + 1);
    uint64_t hours = 0;
    uint64_t minutes = 0;
    uint64_t seconds = 0;
    uint64_t micros = 0;
    if (!days || !TakeDigits(rest, 2, hours) || !TakeChar(rest, ':') || !TakeDigits(rest, 2, minutes)
        || !TakeChar(rest, ':') || !TakeDigits(rest, 2, seconds) || !TakeChar(rest, '.')
        || !TakeDigits(rest, 6, micros) || !TakeChar(rest, 'Z') || !rest.empty()
        || hours > 23 || minutes > 59 || seconds > 59)
    {
        return std::nullopt;
    }
    const __int128 value = static_cast<__int128>(*days) * MicrosPerDay
        + static_cast<__int128>((hours * 60 + minutes) * 60 + seconds) * 1'000'000 + micros;
    if (!FitsInt64(value)) {
        return std::nullopt;
    }
    return static_cast<int64_t>(value);
}

// The microseconds of a FormatInterval text, else nullopt.
inline std::optional<int64_t> ParseIntervalText(std::string_view text) {
    using namespace NTimeText;
    const bool negative = TakeChar(text, '-');
    uint64_t days = 0;
    uint64_t hours = 0;
    uint64_t minutes = 0;
    uint64_t seconds = 0;
    uint64_t micros = 0;
    if (!TakeChar(text, 'P') || !TakeDigitsUntil(text, 'D', 1, days) || !TakeChar(text, 'T')
        || !TakeDigitsUntil(text, 'H', 1, hours) || !TakeDigitsUntil(text, 'M', 1, minutes)
        || !TakeDigitsUntil(text, '.', 1, seconds) || !TakeDigits(text, 6, micros) || !TakeChar(text, 'S')
        || !text.empty() || hours > 23 || minutes > 59 || seconds > 59)
    {
        return std::nullopt;
    }
    const __int128 magnitude = static_cast<__int128>(days) * MicrosPerDay
        + static_cast<__int128>((hours * 60 + minutes) * 60 + seconds) * 1'000'000 + micros;
    const __int128 value = negative ? -magnitude : magnitude;
    if (!FitsInt64(value)) {
        return std::nullopt;
    }
    return static_cast<int64_t>(value);
}

} // namespace NQdb
