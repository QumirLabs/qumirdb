#include "qumirdb.h"

#include <qdb/modules/qumirdb_runtime.h>

#include <cstdio>
#include <cstdlib>
#include <stdexcept>
#include <string>

// One function of each kernel/state object, which qumirc compiles into libqumirdb;
// qdb/CMakeLists.txt lists them. Only their addresses are taken.
extern "C" {
#define QDB_STATE_ANCHOR(name) void name();
#include "kernel_state_anchors.inc"
#undef QDB_STATE_ANCHOR
}

#if defined(__x86_64__)
namespace {

// The kernel/state objects are x86-64-v3 (qdb/CMakeLists.txt); fail at load
// with a message instead of SIGILL inside a query.
__attribute__((constructor)) void RequireAvx2() {
    __builtin_cpu_init();
    if (!__builtin_cpu_supports("avx2") || !__builtin_cpu_supports("bmi")
        || !__builtin_cpu_supports("bmi2") || !__builtin_cpu_supports("fma"))
    {
        std::fputs("qdb: this build requires an x86-64 CPU with AVX2 (x86-64-v3)\n", stderr);
        std::_Exit(1);
    }
}

} // namespace
#endif

namespace NQumir {
namespace NRegistry {

const void* const QumirDbRuntimeSymbolAnchors[] __attribute__((used)) = {
#define QDB_STATE_ANCHOR(name) reinterpret_cast<const void*>(&name),
#include "kernel_state_anchors.inc"
#undef QDB_STATE_ANCHOR
    reinterpret_cast<const void*>(&qdb_alloc),
    reinterpret_cast<const void*>(&qdb_free),
    reinterpret_cast<const void*>(&qdb_kernel_fail),
    reinterpret_cast<const void*>(&qdb_kernel_keep),
    reinterpret_cast<const void*>(&qdb_kernel_release),
    reinterpret_cast<const void*>(&qdb_kernel_forget),
    reinterpret_cast<const void*>(&qdb_observe_hash),
    reinterpret_cast<const void*>(&qdb_observe_hash_released),
    reinterpret_cast<const void*>(&qdb_observe_build_table),
    reinterpret_cast<const void*>(&qdb_observe_retained),
    reinterpret_cast<const void*>(&qdb_observe_released),
    reinterpret_cast<const void*>(&qdb_observe_step),
    reinterpret_cast<const void*>(&qdb_batch_windowed),
    reinterpret_cast<const void*>(&qdb_batch_window),
    reinterpret_cast<const void*>(&qdb_row_errors_begin),
    reinterpret_cast<const void*>(&qdb_row_errors_end),
    reinterpret_cast<const void*>(&qdb_filter_string_compare),
    reinterpret_cast<const void*>(&qdb_string_hash_bytes),
    reinterpret_cast<const void*>(&qdb_string_view_sql_like),
    reinterpret_cast<const void*>(&qdb_like_equals),
    reinterpret_cast<const void*>(&qdb_like_prefix),
    reinterpret_cast<const void*>(&qdb_like_suffix),
    reinterpret_cast<const void*>(&qdb_substring),
    reinterpret_cast<const void*>(&qdb_string_concat),
    reinterpret_cast<const void*>(&qdb_string_arena_reset),
    reinterpret_cast<const void*>(&qdb_string_arena_alloc),
    reinterpret_cast<const void*>(&qdb_regexp_replace),
    reinterpret_cast<const void*>(&qdb_date_year),
    reinterpret_cast<const void*>(&qdb_sql_date),
    reinterpret_cast<const void*>(&qdb_sql_timestamp),
    reinterpret_cast<const void*>(&qdb_temporal_overflow),
    reinterpret_cast<const void*>(&qdb_round),
    reinterpret_cast<const void*>(&qdb_abs_i8),
    reinterpret_cast<const void*>(&qdb_abs_i16),
    reinterpret_cast<const void*>(&qdb_abs_i32),
    reinterpret_cast<const void*>(&qdb_abs_i64),
    reinterpret_cast<const void*>(&qdb_fabs),
    reinterpret_cast<const void*>(&qdb_decimal64_overflow),
    reinterpret_cast<const void*>(&qdb_decimal_lt),
    reinterpret_cast<const void*>(&qdb_decimal_gt),
};

NAst::TTypePtr QumirDbNamedType(NAst::TTypeFactory& types, std::string_view name) {
    auto type = types.MakeNamed(std::string(name));
    if (!type->UnderlyingType()) {
        throw std::logic_error("qumirdb.oz declares no type " + std::string(name));
    }
    return type;
}

void EnsureQumirDbRuntimeSymbolsLinked() {
    (void)QumirDbRuntimeSymbolAnchors;
}

} // namespace NRegistry
} // namespace NQumir
