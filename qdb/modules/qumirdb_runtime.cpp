#include <qdb/modules/qumirdb_runtime.h>
#include <qdb/io/io.h>
#include <qdb/io/value_type.h>
#include <qdb/kernel/execution_context.h>
#include <qdb/plan/types/date.h>
#include <qdb/utils/regex.h>

#include <qumir/error.h>

#define XXH_INLINE_ALL
#include <arrow/vendored/xxhash.h>

#include <algorithm>
#include <bit>
#include <charconv>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <format>
#include <limits>
#include <stdexcept>
#include <string>
#include <string_view>
#include <type_traits>

static_assert(std::is_trivially_copyable_v<qdb_bin_int>);
static_assert(std::is_standard_layout_v<qdb_bin_int>);
static_assert(sizeof(qdb_bin_int) == 16);

namespace {

__int128 ToI128(qdb_bin_int value) {
    const unsigned __int128 raw = static_cast<unsigned __int128>(value.Lo) |
        (static_cast<unsigned __int128>(value.Hi) << 64);
    return static_cast<__int128>(raw);
}

qdb_bin_int FromI128(__int128 value) {
    const auto raw = static_cast<unsigned __int128>(value);
    return {
        .Lo = static_cast<uint64_t>(raw),
        .Hi = static_cast<uint64_t>(raw >> 64),
    };
}

bool IsI128Min(qdb_bin_int value) {
    return value.Lo == 0 && value.Hi == (uint64_t{1} << 63);
}

__int128 Pow10I128(int64_t scale) {
    if (scale < 0) {
        return 0;
    }
    __int128 value = 1;
    for (int64_t i = 0; i < scale; ++i) {
        value *= 10;
    }
    return value;
}

} // namespace

namespace {

constexpr size_t NoCapture = std::numeric_limits<size_t>::max();

struct TReplacementPart {
    std::string Literal;
    size_t Capture = NoCapture;
};

std::vector<TReplacementPart> ParseReplacement(std::string_view replacement) {
    std::vector<TReplacementPart> result;
    std::string literal;
    auto flushLiteral = [&] {
        if (!literal.empty()) {
            result.push_back({.Literal = std::move(literal)});
            literal.clear();
        }
    };
    for (size_t i = 0; i < replacement.size(); ++i) {
        const char ch = replacement[i];
        if (ch != '\\' || i + 1 == replacement.size()) {
            literal += ch;
            continue;
        }
        const char escaped = replacement[++i];
        if (escaped >= '0' && escaped <= '9') {
            flushLiteral();
            size_t capture = static_cast<size_t>(escaped - '0');
            while (i + 1 < replacement.size() &&
                   replacement[i + 1] >= '0' && replacement[i + 1] <= '9')
            {
                const size_t digit = static_cast<size_t>(replacement[++i] - '0');
                capture = capture > (NoCapture - 1 - digit) / 10
                    ? NoCapture - 1
                    : capture * 10 + digit;
            }
            result.push_back({.Capture = capture});
        } else if (escaped == '&') {
            flushLiteral();
            result.push_back({.Capture = 0});
        } else {
            literal += escaped;
        }
    }
    flushLiteral();
    return result;
}

} // namespace

struct TCompiledRegex::TImpl {
    TImpl(std::string_view pattern, std::string_view replacement)
        : Pattern(pattern)
        , Replacement(ParseReplacement(replacement))
    {}

    NQdb::NUtils::TRegex Pattern;
    std::vector<TReplacementPart> Replacement;
};

TCompiledRegex::TCompiledRegex(
    std::string_view pattern, std::string_view replacement)
    : Impl_(std::make_unique<TImpl>(pattern, replacement))
{}

TCompiledRegex::~TCompiledRegex() = default;

qdb_string_view TCompiledRegex::Replace(
    TStringArena& arena, qdb_string_view input) const
{
    const char empty = '\0';
    const char* begin = input.Data && input.Size > 0
        ? reinterpret_cast<const char*>(input.Data)
        : &empty;
    const auto inputSize = input.Data
        ? static_cast<size_t>(std::max<int64_t>(input.Size, 0))
        : size_t{0};
    const std::string_view subject(begin, inputSize);
    const auto match = Impl_->Pattern.Search(arena.RegexContext(), subject);
    if (!match) {
        return input;
    }
    const auto whole = match->Capture(0);
    if (!whole) {
        throw std::logic_error("PCRE2 match has no whole-match capture");
    }

    size_t outputSize = whole->Begin + inputSize - whole->End;
    auto addSize = [&](size_t size) {
        if (size > static_cast<size_t>(std::numeric_limits<int64_t>::max()) - outputSize) {
            throw std::length_error("REGEXP_REPLACE result is too large");
        }
        outputSize += size;
    };
    for (const auto& part : Impl_->Replacement) {
        if (part.Capture == NoCapture) {
            addSize(part.Literal.size());
        } else if (auto capture = match->Capture(part.Capture)) {
            addSize(capture->End - capture->Begin);
        }
    }
    if (outputSize == 0) {
        return {nullptr, 0};
    }

    char* data = arena.Alloc(static_cast<int64_t>(outputSize));
    char* cursor = data;
    auto append = [&](std::string_view value) {
        if (!value.empty()) {
            std::memcpy(cursor, value.data(), value.size());
            cursor += value.size();
        }
    };
    append(subject.substr(0, whole->Begin));
    for (const auto& part : Impl_->Replacement) {
        if (part.Capture == NoCapture) {
            append(part.Literal);
        } else if (auto capture = match->Capture(part.Capture)) {
            append(subject.substr(capture->Begin, capture->End - capture->Begin));
        }
    }
    append(subject.substr(whole->End));
    return {
        reinterpret_cast<const uint8_t*>(data),
        static_cast<int64_t>(outputSize),
    };
}

char* TStringArena::Alloc(int64_t size) {
    if (size <= 0) {
        return nullptr;
    }
    // 64 KiB blocks; a single request larger than that gets its own exact block.
    constexpr int64_t BlockSize = int64_t{1} << 16;
    if (Blocks_.empty() ||
        Used_ + size > static_cast<int64_t>(Blocks_.back().size()))
    {
        Blocks_.emplace_back(static_cast<size_t>(std::max(size, BlockSize)));
        Used_ = 0;
    }
    char* ptr = Blocks_.back().data() + Used_;
    Used_ += size;
    return ptr;
}

void TStringArena::Reset() {
    if (Blocks_.size() > 1) {
        Blocks_.erase(Blocks_.begin(), Blocks_.end() - 1);
    }
    Used_ = 0;
}

extern "C" {

void* qdb_alloc(int64_t size) {
    if (size < 0) {
        return nullptr;
    }
    auto* context = NQdb::TryExecutionContext();
    return context && context->Heap
        ? context->Heap->Allocate(static_cast<size_t>(size))
        : NQdb::TKernelHeap::AllocateUnowned(static_cast<size_t>(size));
}

// Note: qdb_realloc is intentionally NOT provided here. It is implemented in Oz
// (qumirdb.oz) on top of qdb_alloc/qdb_free, taking the old size so it copies
// only the live bytes.

void qdb_free(void* ptr) {
    NQdb::TKernelHeap::Free(ptr);
}

int64_t qdb_row_errors_begin() {
    return NQdb::BeginRowErrorDeferral();
}

int64_t qdb_row_errors_end(int64_t saved) {
    return NQdb::EndRowErrorDeferral(saved) ? 1 : 0;
}

void qdb_kernel_fail(const char* message) {
    throw std::logic_error(message);
}

void qdb_kernel_late_window_rows(int64_t rows, int64_t drop) {
    if (!drop) {
        throw NQumir::TError("windowed aggregate: a row of a closed window: a partition that was idle came back "
            "below the watermark; late = fail of its table fails the query on a late row");
    }
    auto* context = NQdb::TryExecutionContext();
    if (!context || !context->LateWindowRows) {
        throw std::logic_error("qdb_kernel_late_window_rows outside a kernel task");
    }
    context->LateWindowRows->fetch_add(static_cast<uint64_t>(rows), std::memory_order_relaxed);
}

void qdb_kernel_window_groups_exceeded(int64_t groups, int64_t limit, uint64_t bound, int64_t time) {
    // The bound as the dedup error prints W_p: a time as its column holds it, never negative.
    const auto kind = static_cast<NQdb::EValueKind>(time);
    const auto key = static_cast<int64_t>(bound);
    const auto at = bound == 0 ? std::string("before the first window bound")
        : "at window bound W'=" + (kind == NQdb::EValueKind::Timestamp ? NQdb::FormatTimestamp(key)
            : kind == NQdb::EValueKind::Date ? NQdb::FormatDate(key) : std::to_string(bound));
    throw NQumir::TError(std::format("windowed aggregate: {} open groups exceed stream:max_window_groups ({}) {}; "
        "event time stalls, the windows are too wide, or one batch spans too many windows", groups, limit, at));
}

void qdb_kernel_window_closed(uint64_t start) {
    auto* context = NQdb::TryExecutionContext();
    if (context && context->ClosedWindows) {
        context->ClosedWindows->Add(start);
    }
}

int64_t qdb_batch_windowed(const NQdb::TRowSet* batch) {
    return batch->Destroy == NQdb::DestroyBatchWindows ? 1 : 0;
}

int64_t qdb_batch_window(NQdb::TRowSet* batch, int64_t start, int64_t rows, NQdb::TRowSet* view) {
    auto& windows = *static_cast<NQdb::IBatchWindows*>(batch->Private);
    return static_cast<int64_t>(windows.Window(static_cast<size_t>(start), static_cast<size_t>(rows), *view));
}

int64_t qdb_filter_string_compare(
    const uint8_t* left, int64_t leftSize,
    const uint8_t* right, int64_t rightSize)
{
    if (leftSize < 0 || rightSize < 0) {
        return (leftSize > rightSize) - (leftSize < rightSize);
    }
    const auto commonSize = static_cast<size_t>(std::min(leftSize, rightSize));
    const int compared = commonSize == 0
        ? 0
        : std::memcmp(left, right, commonSize);
    if (compared < 0) {
        return -1;
    }
    if (compared > 0) {
        return 1;
    }
    return (leftSize > rightSize) - (leftSize < rightSize);
}

// Fixed random secret in place of XXH3_64bits_withSeed's (slow) seed-derived
// one, exactly as arrow::internal::ComputeStringHash does - bytes copied from
// its kXxh3Secrets so this gets the same tested distribution.
alignas(8) constexpr unsigned char Xxh3Secret[XXH3_SECRET_SIZE_MIN + 1] = {
    0xe7, 0x8b, 0x13, 0xf9, 0xfc, 0xb5, 0x8e, 0xef, 0x81, 0x48, 0x2c, 0xbf, 0xf9, 0x9f,
    0xc1, 0x1e, 0x43, 0x6d, 0xbf, 0xa6, 0x6d, 0xb5, 0x72, 0xbc, 0x97, 0xd8, 0x61, 0x24,
    0x0f, 0x12, 0xe3, 0x05, 0x21, 0xf7, 0x5c, 0x66, 0x67, 0xa5, 0x65, 0x03, 0x96, 0x26,
    0x69, 0xd8, 0x29, 0x20, 0xf8, 0xc7, 0xb0, 0x3d, 0xdd, 0x7d, 0x18, 0xa0, 0x60, 0x75,
    0x92, 0xa4, 0xce, 0xba, 0xc0, 0x77, 0xf4, 0xac, 0xb7, 0x03, 0x53, 0xf0, 0x98, 0xce,
    0xe6, 0x2b, 0x20, 0xc7, 0x82, 0x91, 0xab, 0xbf, 0x68, 0x5c, 0x62, 0x4d, 0x33, 0xa3,
    0xe1, 0xb3, 0xff, 0x97, 0x54, 0x4c, 0x44, 0x34, 0xb5, 0xb9, 0x32, 0x4c, 0x75, 0x42,
    0x89, 0x53, 0x94, 0xd4, 0x9f, 0x2b, 0x76, 0x4d, 0x4e, 0xe6, 0xfa, 0x15, 0x3e, 0xc1,
    0xdb, 0x71, 0x4b, 0x2c, 0x94, 0xf5, 0xfc, 0x8c, 0x89, 0x4b, 0xfb, 0xc1, 0x82, 0xa5,
    0x6a, 0x53, 0xf9, 0x4a, 0xba, 0xce, 0x1f, 0xc0, 0x97, 0x1a, 0x87,
};

uint64_t MixHash(uint64_t multiplier, uint64_t h) {
    return std::byteswap(multiplier * h);
}

int64_t qdb_string_hash_bytes(const uint8_t* data, int64_t size) {
    static constexpr uint64_t Mul0 = 11400714785074694791ULL;
    static constexpr uint64_t Mul1 = 14029467366897019727ULL;

    if (size <= 16) {
        const auto n = static_cast<uint32_t>(size);
        if (n <= 8) {
            if (n <= 3) {
                if (n == 0) {
                    return static_cast<int64_t>(uint64_t{1});
                }
                const uint32_t x = (n << 24) ^ (data[0] << 16) ^
                    (data[n / 2] << 8) ^ data[n - 1];
                return static_cast<int64_t>(MixHash(Mul0, x));
            }
            uint32_t x, y;
            std::memcpy(&x, data + n - 4, sizeof(x));
            std::memcpy(&y, data, sizeof(y));
            return static_cast<int64_t>(
                uint64_t{n} ^ MixHash(Mul0, x) ^ MixHash(Mul1, y));
        }
        uint64_t x, y;
        std::memcpy(&x, data + n - 8, sizeof(x));
        std::memcpy(&y, data, sizeof(y));
        return static_cast<int64_t>(
            uint64_t{n} ^ MixHash(Mul0, x) ^ MixHash(Mul1, y));
    }

    return static_cast<int64_t>(XXH3_64bits_withSecret(
        data, static_cast<size_t>(size), Xxh3Secret, XXH3_SECRET_SIZE_MIN));
}


// Size-aware LIKE: the pattern is a StringView (Size-delimited, not null-terminated).
int64_t qdb_string_view_sql_like(qdb_string_view str, qdb_string_view pattern)
{
    const uint8_t* p = pattern.Data;
    const uint8_t* pend = pattern.Data + pattern.Size;
    int64_t s = 0;

    const uint8_t* last_percent = nullptr;
    int64_t s_after_percent = 0;

    while (s < str.Size) {
        if (p < pend && *p == '%') {
            // collapse multiple %%
            while (p < pend && *p == '%') {
                ++p;
            }

            if (p == pend) {
                return 1; // trailing % matches everything
            }

            last_percent = p;
            s_after_percent = s;
        } else if (p < pend && (*p == '_' || *p == str.Data[s])) {
            ++p;
            ++s;
        } else if (last_percent) {
            // After %, a literal can only match at its next occurrence.
            ++s_after_percent;
            if (*last_percent != '_') {
                const auto* next = static_cast<const uint8_t*>(std::memchr(
                    str.Data + s_after_percent, *last_percent,
                    static_cast<size_t>(str.Size - s_after_percent)));
                if (!next) {
                    return 0;
                }
                s_after_percent = next - str.Data;
            }
            p = last_percent;
            s = s_after_percent;
        } else {
            return 0;
        }
    }

    // remaining pattern must be only %
    while (p < pend && *p == '%') {
        ++p;
    }

    return p == pend ? 1 : 0;
}

int64_t qdb_like_equals(qdb_string_view str, qdb_string_view lit) {
    if (str.Size != lit.Size) {
        return 0;
    }
    return str.Size == 0 ||
        std::memcmp(str.Data, lit.Data, static_cast<size_t>(str.Size)) == 0;
}

int64_t qdb_like_prefix(qdb_string_view str, qdb_string_view lit) {
    if (str.Size < lit.Size) {
        return 0;
    }
    return lit.Size == 0 ||
        std::memcmp(str.Data, lit.Data, static_cast<size_t>(lit.Size)) == 0;
}

int64_t qdb_like_suffix(qdb_string_view str, qdb_string_view lit) {
    if (str.Size < lit.Size) {
        return 0;
    }
    return lit.Size == 0 ||
        std::memcmp(str.Data + str.Size - lit.Size, lit.Data,
            static_cast<size_t>(lit.Size)) == 0;
}

// memchr is vectorised where memmem is not, so scan for the first byte and
// verify the rest.
int64_t qdb_like_contains(qdb_string_view str, qdb_string_view lit) {
    if (lit.Size == 0) {
        return 1;
    }
    if (str.Size < lit.Size) {
        return 0;
    }
    const uint8_t* p = str.Data;
    int64_t left = str.Size - lit.Size + 1;
    while (left > 0) {
        const auto* hit = static_cast<const uint8_t*>(
            std::memchr(p, lit.Data[0], static_cast<size_t>(left)));
        if (!hit) {
            return 0;
        }
        if (std::memcmp(hit + 1, lit.Data + 1,
                static_cast<size_t>(lit.Size) - 1) == 0)
        {
            return 1;
        }
        left -= hit - p + 1;
        p = hit + 1;
    }
    return 0;
}

// TODO: needs qumir changes. A string literal passed by value into a generic
// Nullable[StringView] operator otherwise materializes via str_from_lit (a qumir
// string-runtime symbol not linked into JIT kernels). This cast wraps the literal's
// char* as a StringView directly, so nullable string comparisons work without it.
qdb_string_view qdb_lit_to_sv(const char* lit) {
    // An empty string literal ('') is lowered with a null char*; strlen(null) would
    // crash, so treat null as the empty string.
    if (!lit) {
        return {nullptr, 0};
    }
    return {
        reinterpret_cast<const uint8_t*>(lit),
        static_cast<int64_t>(std::strlen(lit))
    };
}

// SQL SUBSTRING(str FROM start FOR length), 1-based start index.
qdb_string_view qdb_substring(qdb_string_view str, int32_t start, int32_t length)
{
    int64_t offset = static_cast<int64_t>(start) - 1;
    if (offset < 0) offset = 0;
    if (offset >= str.Size) return {str.Data + str.Size, 0};
    int64_t len = static_cast<int64_t>(length);
    if (len < 0) len = 0;
    if (offset + len > str.Size) len = str.Size - offset;
    return {str.Data + offset, len};
}

qdb_string_view qdb_string_concat(void* arena, qdb_string_view left, qdb_string_view right) {
    const int64_t size = left.Size + right.Size;
    if (size <= 0) {
        return {nullptr, 0};
    }
    char* dst = static_cast<TStringArena*>(arena)->Alloc(size);
    if (left.Size > 0) {
        std::memcpy(dst, left.Data, static_cast<size_t>(left.Size));
    }
    if (right.Size > 0) {
        std::memcpy(dst + left.Size, right.Data, static_cast<size_t>(right.Size));
    }
    return {reinterpret_cast<const uint8_t*>(dst), size};
}

void qdb_string_arena_reset(void* arena) {
    static_cast<TStringArena*>(arena)->Reset();
}

uint8_t* qdb_string_arena_alloc(void* arena, int64_t size) {
    return reinterpret_cast<uint8_t*>(static_cast<TStringArena*>(arena)->Alloc(size));
}

qdb_string_view qdb_regexp_replace(
    void* arena, const TCompiledRegex* regex, qdb_string_view input)
{
    if (!arena || !regex) {
        return input;
    }
    return regex->Replace(*static_cast<TStringArena*>(arena), input);
}

// Howard Hinnant's date algorithm: https://howardhinnant.github.io/date_algorithms.html
int32_t qdb_date_year(int32_t days) {
    // Shift epoch from 1970-01-01 to 0000-03-01 so leap-day falls at year end.
    int32_t z = days + 719468;
    int32_t era = (z >= 0 ? z : z - 146096) / 146097;
    int32_t doe = z - era * 146097;                        // day of era  [0, 146096]
    int32_t yoe = (doe - doe/1460 + doe/36524 - doe/146096) / 365; // year of era [0, 399]
    int32_t y   = yoe + era * 400;
    int32_t doy = doe - (365*yoe + yoe/4 - yoe/100);      // day of year [0, 365]
    int32_t mp  = (5*doy + 2) / 153;                      // month [0=Mar ... 11=Feb]
    y += (mp >= 10);                                       // Jan/Feb belong to next year
    return y;
}

static int32_t DaysFromCivil(int y, int m, int d) {
    y -= m <= 2;
    int era = (y >= 0 ? y : y - 399) / 400;
    int yoe = y - era * 400;
    int doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
    int doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return static_cast<int32_t>(era * 146097 + doe - 719468);
}

// PostgreSQL's DATE range: the last year whose day number fits int32.
constexpr int kMaxDateYear = 5874897;

// The days of `month` (1 to 12) of `year` in the proleptic Gregorian calendar.
static int64_t DaysInMonth(int64_t year, int64_t month) {
    constexpr int64_t days[12] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
    const bool leap = year % 4 == 0 && (year % 100 != 0 || year % 400 == 0);
    return days[month - 1] + (month == 2 && leap);
}

static int64_t DaysFromCivil64(int64_t y, int m, int d) {
    y -= m <= 2;
    const int64_t era = (y >= 0 ? y : y - 399) / 400;
    const int64_t yoe = y - era * 400;
    const int64_t doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
    const int64_t doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return era * 146097 + doe - 719468;
}

// Parses 'Y-M-D' (surrounding spaces allowed); false when the text is not a valid date.
// Size-aware: CAST(<string column> AS DATE) passes a non-null-terminated StringView.
// from_chars accepts no '+'; a '-' sign gives a negative part that the range checks reject.
bool qdb_try_parse_date(qdb_string_view date, int32_t* days) {
    std::string_view text(reinterpret_cast<const char*>(date.Data), static_cast<size_t>(date.Size));
    while (!text.empty() && text.front() == ' ') {
        text.remove_prefix(1);
    }
    while (!text.empty() && text.back() == ' ') {
        text.remove_suffix(1);
    }
    const char* end = text.data() + text.size();
    int32_t year = 0;
    int32_t month = 0;
    int32_t day = 0;
    auto res = std::from_chars(text.data(), end, year);
    if (res.ec != std::errc() || res.ptr == end || *res.ptr != '-') {
        return false;
    }
    res = std::from_chars(res.ptr + 1, end, month);
    if (res.ec != std::errc() || res.ptr == end || *res.ptr != '-') {
        return false;
    }
    res = std::from_chars(res.ptr + 1, end, day);
    if (res.ec != std::errc() || res.ptr != end || year < 1 || year > kMaxDateYear ||
        month < 1 || month > 12 || day < 1)
    {
        return false;
    }
    if (day > DaysInMonth(year, month)) {
        return false;
    }
    *days = DaysFromCivil(year, month, day);
    return true;
}

int32_t qdb_sql_date(qdb_string_view date) {
    int32_t days = 0;
    if (!qdb_try_parse_date(date, &days) && !NQdb::DeferRowError()) {
        throw NQumir::TError("invalid input syntax for type date: \"" +
            std::string(reinterpret_cast<const char*>(date.Data), static_cast<size_t>(date.Size)) + "\"");
    }
    return days;
}

namespace {

// The statuses of qdb_try_parse_timestamp.
enum ETimestampInput : int32_t {
    TimestampOk = 0,
    TimestampSyntax = 1,
    TimestampOffset = 2,
    TimestampRange = 3,
};

constexpr int64_t MicrosPerDay = 86'400'000'000;

bool TakeChar(std::string_view& text, char c) {
    if (text.empty() || text.front() != c) {
        return false;
    }
    text.remove_prefix(1);
    return true;
}

// A time field of exactly two digits at the front of `text`, at most `limit`.
bool TakeTwoDigits(std::string_view& text, int64_t limit, int64_t& value) {
    if (text.size() < 2) {
        return false;
    }
    const auto [end, ec] = std::from_chars(text.data(), text.data() + 2, value);
    if (ec != std::errc() || end != text.data() + 2 || value < 0 || value > limit) {
        return false;
    }
    text.remove_prefix(2);
    return true;
}

// The date at the front of a timestamp text as FormatTimestamp prints it, in days: yyyy-mm-dd,
// a year outside 0000..9999 with a sign and five to seven digits (ISO 8601 expanded years).
bool TakeTimestampDate(std::string_view& text, int64_t& days) {
    const bool sign = !text.empty() && (text.front() == '+' || text.front() == '-');
    const bool negative = sign && text.front() == '-';
    const size_t first = sign ? 1 : 0;
    const size_t end = std::min(text.find_first_not_of("0123456789", first), text.size());
    const size_t digits = end - first;
    if (sign ? digits < 5 || digits > 7 || (digits > 5 && text[first] == '0') : digits != 4) {
        return false;
    }
    int64_t year = 0;
    const auto [ptr, ec] = std::from_chars(text.data() + first, text.data() + end, year);
    if (ec != std::errc() || ptr != text.data() + end || (sign && (negative ? year == 0 : year <= 9999))) {
        return false;
    }
    year = negative ? -year : year;
    text.remove_prefix(end);
    int64_t month = 0;
    int64_t day = 0;
    if (!TakeChar(text, '-') || !TakeTwoDigits(text, 12, month) || !TakeChar(text, '-')
        || !TakeTwoDigits(text, 31, day) || month < 1 || day < 1 || day > DaysInMonth(year, month))
    {
        return false;
    }
    days = DaysFromCivil64(year, static_cast<int>(month), static_cast<int>(day));
    return true;
}

} // namespace

int32_t qdb_try_parse_timestamp(qdb_string_view input, int64_t* micros) {
    std::string_view text(reinterpret_cast<const char*>(input.Data), static_cast<size_t>(input.Size));
    while (!text.empty() && text.front() == ' ') {
        text.remove_prefix(1);
    }
    while (!text.empty() && text.back() == ' ') {
        text.remove_suffix(1);
    }
    int64_t days = 0;
    if (!TakeTimestampDate(text, days)) {
        return TimestampSyntax;
    }
    auto time = text;
    if (!TakeChar(time, 'T') && !TakeChar(time, ' ')) {
        return TimestampSyntax;
    }
    int64_t hour = 0;
    int64_t minute = 0;
    int64_t second = 0;
    if (!TakeTwoDigits(time, 23, hour) || !TakeChar(time, ':') || !TakeTwoDigits(time, 59, minute)
        || !TakeChar(time, ':') || !TakeTwoDigits(time, 59, second))
    {
        return TimestampSyntax;
    }
    int64_t fraction = 0;
    if (TakeChar(time, '.')) {
        static constexpr int64_t scale[] = {0, 100'000, 10'000, 1'000, 100, 10, 1};
        const size_t digits = std::min(time.find_first_not_of("0123456789"), time.size());
        const auto [end, ec] = std::from_chars(time.data(), time.data() + digits, fraction);
        if (digits == 0 || digits > 6 || ec != std::errc()) {
            return TimestampSyntax;
        }
        fraction *= scale[digits];
        time.remove_prefix(digits);
    }
    TakeChar(time, 'Z');
    if (!time.empty()) {
        return time.front() == '+' || time.front() == '-' ? TimestampOffset : TimestampSyntax;
    }
    const int64_t timeOfDay = ((hour * 60 + minute) * 60 + second) * 1'000'000 + fraction;
    // In 128 bits: the midnight of the first day in range is itself out of it.
    const __int128 result = static_cast<__int128>(days) * MicrosPerDay + timeOfDay;
    if (result < std::numeric_limits<int64_t>::min() || result > std::numeric_limits<int64_t>::max()) {
        return TimestampRange;
    }
    *micros = static_cast<int64_t>(result);
    return TimestampOk;
}

int64_t qdb_sql_timestamp(qdb_string_view text) {
    int64_t micros = 0;
    const int32_t status = qdb_try_parse_timestamp(text, &micros);
    if (status != TimestampOk && !NQdb::DeferRowError()) {
        throw NQumir::TError(NQdb::TimestampInputError(status,
            std::string_view(reinterpret_cast<const char*>(text.Data), static_cast<size_t>(text.Size))));
    }
    return micros;
}

int64_t qdb_temporal_overflow(int64_t kind) {
    if (!NQdb::DeferRowError()) {
        throw NQumir::TError(kind == 0 ? "timestamp out of range" : "interval out of range");
    }
    return 0;
}

// DATE literal + months at plan time, like qumirdb.oz's qdb_date_add_months: the day is
// kept and clamped to the last day of the target month.
int32_t qdb_sql_date_add_months(int32_t days, int64_t months) {
    const int32_t z = days + 719468;
    const int32_t era = (z >= 0 ? z : z - 146096) / 146097;
    const int32_t doe = z - era * 146097;
    const int32_t yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    const int32_t doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    const int32_t mp = (5 * doy + 2) / 153;
    const int32_t day = doy - (153 * mp + 2) / 5 + 1;
    const int32_t month = mp < 10 ? mp + 3 : mp - 9;
    const int64_t y = yoe + static_cast<int64_t>(era) * 400 + (month <= 2);
    const int64_t total = y * 12 + (month - 1) + months;
    int64_t ny = total / 12;
    int64_t nm = total % 12;
    if (nm < 0) {
        nm += 12;
        --ny;
    }
    ++nm;
    const int32_t last = static_cast<int32_t>(DaysInMonth(ny, nm));
    const int64_t r = DaysFromCivil64(ny, static_cast<int32_t>(nm), std::min(day, last));
    if (r < std::numeric_limits<int32_t>::min() || r > std::numeric_limits<int32_t>::max()) {
        throw NQumir::TError("date out of range");
    }
    return static_cast<int32_t>(r);
}

// Like PostgreSQL, the amount must be an integer in the i32 range.
static int32_t ParseIntervalAmount(qdb_string_view amount) {
    std::string_view text(reinterpret_cast<const char*>(amount.Data),
                          static_cast<size_t>(amount.Size));
    while (!text.empty() && text.front() == ' ') {
        text.remove_prefix(1);
    }
    while (!text.empty() && text.back() == ' ') {
        text.remove_suffix(1);
    }
    if (text.size() > 1 && text.front() == '+' && text[1] >= '0' && text[1] <= '9') {
        text.remove_prefix(1);
    }
    int32_t n = 0;
    const auto [end, ec] = std::from_chars(text.data(), text.data() + text.size(), n);
    if (ec == std::errc::result_out_of_range) {
        throw NQumir::TError("interval field value out of range");
    }
    if (ec != std::errc() || end != text.data() + text.size()) {
        throw NQumir::TError("invalid input syntax for interval amount");
    }
    return n;
}

// INTERVAL '<amount>' MICROSECOND to DAY -> microseconds, a day being exactly 86400 s. The
// amount may have a fraction, as long as the interval is a whole number of microseconds.
int64_t qdb_sql_interval_micros(qdb_string_view amount, qdb_string_view unit) {
    static constexpr std::pair<std::string_view, int64_t> units[] = {
        {"microsecond", 1},
        {"millisecond", 1'000},
        {"second", 1'000'000},
        {"minute", 60'000'000},
        {"hour", 3'600'000'000},
        {"day", MicrosPerDay},
    };
    std::string_view name(reinterpret_cast<const char*>(unit.Data), static_cast<size_t>(unit.Size));
    if (name.ends_with('s')) {
        name.remove_suffix(1);
    }
    const auto found = std::ranges::find(units, name, &std::pair<std::string_view, int64_t>::first);
    if (found == std::end(units)) {
        throw std::logic_error("qdb_sql_interval_micros: unit " + std::string(name));
    }
    std::string_view text(reinterpret_cast<const char*>(amount.Data), static_cast<size_t>(amount.Size));
    while (!text.empty() && text.front() == ' ') {
        text.remove_prefix(1);
    }
    while (!text.empty() && text.back() == ' ') {
        text.remove_suffix(1);
    }
    const std::string written(text);
    const bool plus = TakeChar(text, '+');
    const size_t point = std::min(text.find('.'), text.size());
    // The whole part is read with its sign, so that the most negative i64 is a valid amount.
    const auto whole = text.substr(0, point);
    const bool negative = whole.starts_with('-');
    const auto magnitude = whole.substr(negative ? 1 : 0);
    const auto digits = point < text.size() ? text.substr(point + 1) : std::string_view{};
    // Digits only, at least one, and at most 18 after the point, so that 10^digits fits an i64.
    if (magnitude.find_first_not_of("0123456789") != std::string_view::npos
        || digits.find_first_not_of("0123456789") != std::string_view::npos
        || (plus && negative) || (magnitude.empty() && digits.empty()) || digits.size() > 18)
    {
        throw NQumir::TError("invalid input syntax for interval amount");
    }
    int64_t wholeValue = 0;
    int64_t fractionValue = 0;
    if (!magnitude.empty()) {
        const auto [ptr, ec] = std::from_chars(whole.data(), whole.data() + whole.size(), wholeValue);
        if (ec == std::errc::result_out_of_range) {
            throw NQumir::TError("interval field value out of range");
        }
        if (ec != std::errc() || ptr != whole.data() + whole.size()) {
            throw std::logic_error("qdb_sql_interval_micros: unchecked amount " + written);
        }
    }
    if (!digits.empty()) {
        const auto [ptr, ec] = std::from_chars(digits.data(), digits.data() + digits.size(), fractionValue);
        if (ec != std::errc() || ptr != digits.data() + digits.size()) {
            throw std::logic_error("qdb_sql_interval_micros: unchecked fraction " + written);
        }
    }
    __int128 power = 1;
    for (size_t i = 0; i < digits.size(); ++i) {
        power *= 10;
    }
    const __int128 scaled = static_cast<__int128>(fractionValue) * found->second;
    if (scaled % power != 0) {
        throw NQumir::TError("an INTERVAL is a whole number of microseconds: '" + written + "' " + std::string(name));
    }
    const __int128 micros = static_cast<__int128>(wholeValue) * found->second + (negative ? -scaled : scaled) / power;
    if (micros < std::numeric_limits<int64_t>::min() || micros > std::numeric_limits<int64_t>::max()) {
        throw NQumir::TError("interval field value out of range");
    }
    return static_cast<int64_t>(micros);
}

// INTERVAL '<amount>' MONTH|YEAR -> months, applied calendar-wise by the date kernels.
int32_t qdb_sql_interval_months(qdb_string_view amount, qdb_string_view unit) {
    int32_t n = ParseIntervalAmount(amount);
    std::string_view u(reinterpret_cast<const char*>(unit.Data),
                       static_cast<size_t>(unit.Size));
    if ((u == "year" || u == "years") && __builtin_mul_overflow(n, 12, &n)) {
        throw NQumir::TError("interval is out of range");
    }
    return n;
}

// SQL ROUND: round half away from zero to `digits` decimals.
double qdb_round(double value, int32_t digits) {
    double factor = std::pow(10.0, digits);
    return std::round(value * factor) / factor;
}

// The narrow variants take and return i32: an extern i8/i16 parameter is declared
// without signext, so the callee may see a zero-extended value on arm64.
int32_t qdb_abs_i8(int32_t value) {
    if (value == std::numeric_limits<int8_t>::min()) {
        if (!NQdb::DeferRowError()) {
            throw NQumir::TError("abs overflow for i8");
        }
        return value;
    }
    return value < 0 ? -value : value;
}

int32_t qdb_abs_i16(int32_t value) {
    if (value == std::numeric_limits<int16_t>::min()) {
        if (!NQdb::DeferRowError()) {
            throw NQumir::TError("abs overflow for i16");
        }
        return value;
    }
    return value < 0 ? -value : value;
}

int32_t qdb_abs_i32(int32_t value) {
    if (value == std::numeric_limits<int32_t>::min()) {
        if (!NQdb::DeferRowError()) {
            throw NQumir::TError("abs overflow for i32");
        }
        return value;
    }
    return value < 0 ? -value : value;
}

int64_t qdb_abs_i64(int64_t value) {
    if (value == std::numeric_limits<int64_t>::min()) {
        if (!NQdb::DeferRowError()) {
            throw NQumir::TError("abs overflow for i64");
        }
        return value;
    }
    return value < 0 ? -value : value;
}

double qdb_fabs(double value) {
    return std::fabs(value);
}

int64_t qdb_decimal64_overflow(int64_t precision) {
    if (!NQdb::DeferRowError()) {
        throw NQumir::TError("value does not fit DECIMAL precision " + std::to_string(precision));
    }
    return 0;
}

qdb_bin_int qdb_decimal_from_i64(int64_t value, int64_t scale) {
    return FromI128(static_cast<__int128>(value) * Pow10I128(scale));
}

qdb_bin_int qdb_decimal_from_f64(double value, int64_t scale) {
    const long double factor = std::powl(10.0L, static_cast<long double>(scale));
    const long double rounded = std::roundl(static_cast<long double>(value) * factor);
    return FromI128(static_cast<__int128>(rounded));
}

qdb_bin_int qdb_decimal_scale_up(qdb_bin_int value, int64_t delta) {
    return FromI128(ToI128(value) * Pow10I128(delta));
}

qdb_bin_int qdb_decimal_add(qdb_bin_int left, qdb_bin_int right) {
    return FromI128(ToI128(left) + ToI128(right));
}

qdb_bin_int qdb_decimal_sub(qdb_bin_int left, qdb_bin_int right) {
    return FromI128(ToI128(left) - ToI128(right));
}

qdb_bin_int qdb_decimal_neg(qdb_bin_int value) {
    if (IsI128Min(value)) {
        throw NQumir::TError("decimal negation overflow");
    }
    return FromI128(-ToI128(value));
}

qdb_bin_int qdb_decimal_mul_i64(qdb_bin_int left, int64_t right) {
    return FromI128(ToI128(left) * static_cast<__int128>(right));
}

qdb_bin_int qdb_decimal_div_i64(qdb_bin_int left, int64_t right) {
    return FromI128(ToI128(left) / static_cast<__int128>(right));
}

qdb_bin_int qdb_decimal_div(qdb_bin_int left, qdb_bin_int right) {
    return FromI128(ToI128(left) / ToI128(right));
}

bool qdb_decimal_eq(qdb_bin_int left, qdb_bin_int right) {
    return ToI128(left) == ToI128(right);
}

bool qdb_decimal_ne(qdb_bin_int left, qdb_bin_int right) {
    return ToI128(left) != ToI128(right);
}

bool qdb_decimal_lt(qdb_bin_int left, qdb_bin_int right) {
    return ToI128(left) < ToI128(right);
}

bool qdb_decimal_le(qdb_bin_int left, qdb_bin_int right) {
    return ToI128(left) <= ToI128(right);
}

bool qdb_decimal_gt(qdb_bin_int left, qdb_bin_int right) {
    return ToI128(left) > ToI128(right);
}

bool qdb_decimal_ge(qdb_bin_int left, qdb_bin_int right) {
    return ToI128(left) >= ToI128(right);
}

} // extern "C"

namespace NQdb {

std::string TimestampInputError(int32_t status, std::string_view text) {
    switch (status) {
        case TimestampOffset:
            return "a TIMESTAMP is UTC: only 'Z' may follow the time, not an offset: \"" + std::string(text) + "\"";
        case TimestampRange:
            return "timestamp out of range: \"" + std::string(text) + "\"";
        default:
            return "invalid input syntax for type timestamp: \"" + std::string(text) + "\"";
    }
}

} // namespace NQdb
