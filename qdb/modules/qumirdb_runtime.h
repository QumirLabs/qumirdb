#pragma once

#include <qdb/io/io_fwd.h>
#include <qdb/utils/regex.h>

#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

struct qdb_string_view;

// Chunked bump arena for strings produced during kernel evaluation (e.g. `||`
// concatenation via qdb_string_concat). It never moves bytes it has already handed
// out - new blocks are appended, existing blocks stay put - so every StringView it
// returns stays valid for the whole batch, until the executor copies the bytes into
// the owned output column, or until a row-at-a-time kernel calls Reset. One instance
// lives per kernel invocation (owned by the executor) and frees all blocks on
// destruction.
class TStringArena {
public:
    char* Alloc(int64_t size);
    // Invalidates every view handed out so far and keeps one block for reuse.
    void Reset();
    NQdb::NUtils::TRegexContext& RegexContext() { return RegexContext_; }

private:
    NQdb::NUtils::TRegexContext RegexContext_;
    std::vector<std::vector<char>> Blocks_;
    int64_t Used_ = 0; // bytes used in the last block
};

class TCompiledRegex {
public:
    TCompiledRegex(std::string_view pattern, std::string_view replacement);
    ~TCompiledRegex();

    TCompiledRegex(const TCompiledRegex&) = delete;
    TCompiledRegex& operator=(const TCompiledRegex&) = delete;

    qdb_string_view Replace(TStringArena& arena, qdb_string_view input) const;

private:
    struct TImpl;
    std::unique_ptr<TImpl> Impl_;
};

extern "C" {

// Native allocation externs for generated kernels. Allocations use the pinned
// task heap when present; free follows the owner stored in the block header.
// The LLVM JIT resolves these symbols through the process symbol table.
void* qdb_alloc(int64_t size);
void qdb_free(void* ptr);
// A generated kernel found its own invariant broken: throws std::logic_error.
[[noreturn]] void qdb_kernel_fail(const char* message);

// The running kernel task's kept inputs (TKeptInputs, kernel/kept_inputs.h).
NQdb::TRowSet* qdb_kernel_keep(NQdb::TRowSet* input);
void qdb_kernel_release(NQdb::TRowSet* kept);
void qdb_kernel_forget(NQdb::TRowSet* kept);
// A windowed aggregate got a row of a closed window, and `late` of its stream is fail: throws the
// query error. With drop the kernel counts the row (TKernelCounters).
[[noreturn]] void qdb_kernel_late_window_row();
// A windowed aggregate holds more groups in its open windows than stream:max_window_groups: throws
// the query error, with the bound as a time of EValueKind `time`.
[[noreturn]] void qdb_kernel_window_groups_exceeded(int64_t groups, int64_t limit, uint64_t bound, int64_t time);
// A windowed aggregate closed the window that starts at `start` on a watermark: the running kernel
// task keeps it with the time when it records closed windows (TKernelTask::RecordClosedWindows).
void qdb_kernel_window_closed(uint64_t start);

// The running task's operator instrumentation (exec/instrumentation/operator.h);
// no-ops when the query is not instrumented.
void qdb_observe_hash(void* table, int64_t side, int64_t join, const int64_t* stringBuffers, int64_t stringCount);
void qdb_observe_hash_released(int64_t side);
void qdb_observe_build_table(int64_t side, int64_t keys, int64_t capacity, int64_t bytes);
void qdb_observe_retained(const NQdb::TRowSet* batch, int64_t input);
void qdb_observe_released(const NQdb::TRowSet* batch, int64_t input);
void qdb_observe_step(const NQdb::TRowSet* view, int64_t step);

// The windows of a batch of a scan the running task reads itself (NQdb::IBatchWindows).
int64_t qdb_batch_windowed(const NQdb::TRowSet* batch);
int64_t qdb_batch_window(NQdb::TRowSet* batch, int64_t start, int64_t rows, NQdb::TRowSet* view);

// BeginRowErrorDeferral and EndRowErrorDeferral of execution_context.h for
// oz-lang stages; end returns 1 when a row failed in between.
int64_t qdb_row_errors_begin();
int64_t qdb_row_errors_end(int64_t saved);

int64_t qdb_filter_string_compare(
    const uint8_t* left, int64_t leftSize,
    const uint8_t* right, int64_t rightSize);

// Same algorithm as arrow::internal::ComputeStringHash<0> (arrow/util/hashing.h):
// inline multiply-mix for <=16 bytes, XXH3 with a fixed secret above that.
int64_t qdb_string_hash_bytes(const uint8_t* data, int64_t size);

struct qdb_string_view {
    const uint8_t* Data;
    int64_t Size;
};

struct qdb_bin_int {
    uint64_t Lo;
    uint64_t Hi;
};

int64_t qdb_string_view_sql_like(qdb_string_view str, qdb_string_view pattern);

int64_t qdb_like_equals(qdb_string_view str, qdb_string_view lit);
int64_t qdb_like_prefix(qdb_string_view str, qdb_string_view lit);
int64_t qdb_like_suffix(qdb_string_view str, qdb_string_view lit);
int64_t qdb_like_contains(qdb_string_view str, qdb_string_view lit);

// TODO: needs qumir changes - temporary cast so string literals reach nullable
// StringView operators without str_from_lit (not linked in JIT kernels).
qdb_string_view qdb_lit_to_sv(const char* lit);

qdb_string_view qdb_substring(qdb_string_view str, int32_t start, int32_t length);

// SQL `left || right` string concatenation. `arena` is a TStringArena* (opaque here);
// the concatenated bytes are bump-allocated from it so the returned view outlives the
// kernel row loop. Null propagation is handled by the caller (ExpandNullable), so this
// is unconditional: it always concatenates both operands.
qdb_string_view qdb_string_concat(void* arena, qdb_string_view left, qdb_string_view right);

// TStringArena::Reset for a kernel that evaluates one row at a time, such as a
// join residual, once the strings of the current row are dead.
void qdb_string_arena_reset(void* arena);

// Bytes for a string an oz-lang kernel function produces (upper/lower), taken
// from the TStringArena `arena` like the bytes of qdb_string_concat.
uint8_t* qdb_string_arena_alloc(void* arena, int64_t size);

// regex is compiled once while the query is lowered. arena owns bytes produced
// by replacements until the current kernel invocation has consumed them.
qdb_string_view qdb_regexp_replace(
    void* arena, const TCompiledRegex* regex, qdb_string_view input);

// Returns the Gregorian year for a date given as days since 1970-01-01.
int32_t qdb_date_year(int32_t days);

// Parses 'YYYY-MM-DD' to days since 1970-01-01; false if invalid or out of range.
bool qdb_try_parse_date(qdb_string_view date, int32_t* days);

// SQL DATE '<yyyy-mm-dd>' literal -> days since 1970-01-01; an invalid one is a row error.
int32_t qdb_sql_date(qdb_string_view date);

// Reads 'Y-M-D HH:MI:SS[.f]' with a 'T' or a space between the date and the time, up to six
// fraction digits and an optional 'Z' (surrounding spaces allowed), as microseconds since
// 1970-01-01T00:00:00Z. Returns 0 on success, else the status that TimestampInputError names.
int32_t qdb_try_parse_timestamp(qdb_string_view text, int64_t* micros);

// SQL CAST(<text> AS TIMESTAMP); an invalid text is a row error.
int64_t qdb_sql_timestamp(qdb_string_view text);

// Raises "timestamp out of range" (kind 0) or "interval out of range" (kind 1); returns 0
// while row errors are deferred.
int64_t qdb_temporal_overflow(int64_t kind);

// SQL INTERVAL '<amount>' <unit>: MICROSECOND to DAY -> microseconds, the amount may have
// a fraction; MONTH/YEAR -> months (year = 12 months), the amount is an integer.
int64_t qdb_sql_interval_micros(qdb_string_view amount, qdb_string_view unit);
int32_t qdb_sql_interval_months(qdb_string_view amount, qdb_string_view unit);
// DATE literal (days) + months, the day clamped to the target month; throws past i32.
int32_t qdb_sql_date_add_months(int32_t days, int64_t months);

// SQL ROUND(x, digits) -> round half away from zero.
double qdb_round(double value, int32_t digits);

int32_t qdb_abs_i8(int32_t value);
int32_t qdb_abs_i16(int32_t value);
int32_t qdb_abs_i32(int32_t value);
int64_t qdb_abs_i64(int64_t value);
double qdb_fabs(double value);

// Raises the error of a value that has more than `precision` digits; the i64 decimal
// kernels call it after an inline range check.
int64_t qdb_decimal64_overflow(int64_t precision);

qdb_bin_int qdb_decimal_from_i64(int64_t value, int64_t scale);
qdb_bin_int qdb_decimal_from_f64(double value, int64_t scale);
qdb_bin_int qdb_decimal_scale_up(qdb_bin_int value, int64_t delta);
qdb_bin_int qdb_decimal_add(qdb_bin_int left, qdb_bin_int right);
qdb_bin_int qdb_decimal_sub(qdb_bin_int left, qdb_bin_int right);
qdb_bin_int qdb_decimal_neg(qdb_bin_int value);
qdb_bin_int qdb_decimal_mul_i64(qdb_bin_int left, int64_t right);
qdb_bin_int qdb_decimal_div_i64(qdb_bin_int left, int64_t right);
qdb_bin_int qdb_decimal_div(qdb_bin_int left, qdb_bin_int right);
bool qdb_decimal_eq(qdb_bin_int left, qdb_bin_int right);
bool qdb_decimal_ne(qdb_bin_int left, qdb_bin_int right);
bool qdb_decimal_lt(qdb_bin_int left, qdb_bin_int right);
bool qdb_decimal_le(qdb_bin_int left, qdb_bin_int right);
bool qdb_decimal_gt(qdb_bin_int left, qdb_bin_int right);
bool qdb_decimal_ge(qdb_bin_int left, qdb_bin_int right);

} // extern "C"

namespace NQdb {

// The message of a qdb_try_parse_timestamp status for `text`.
std::string TimestampInputError(int32_t status, std::string_view text);

} // namespace NQdb
