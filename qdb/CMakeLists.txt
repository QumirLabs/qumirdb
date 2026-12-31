find_package(PkgConfig REQUIRED)
pkg_check_modules(ARROW REQUIRED IMPORTED_TARGET arrow>=25)
pkg_check_modules(PARQUET REQUIRED IMPORTED_TARGET parquet>=25)
pkg_check_modules(PCRE2 REQUIRED IMPORTED_TARGET libpcre2-8)
find_package(LLVM REQUIRED CONFIG)

# The data model without the runtime: row sets, schemas, the qdb types with their text,
# and the text sinks. The client library links it, so it needs nothing but qumir_parser.
add_library(qumirdb_data STATIC
    io/row_layouts.cpp
    io/rowset_ops.cpp
    io/text/sink.cpp
    plan/types/date.cpp
    plan/types/type_text.cpp
)
target_include_directories(qumirdb_data PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/..)
target_compile_features(qumirdb_data PUBLIC cxx_std_23)
target_link_libraries(qumirdb_data PUBLIC qumir_parser)

add_library(qumirdb
    compiler/query.cpp
    utils/sha1.cpp
    utils/regex.cpp
    utils/config.cpp
    utils/module_path.cpp
    utils/rust_std_loader.cpp
    catalog/external_module.cpp
    modules/qumirdb.cpp
    modules/qumirdb_runtime.cpp
    kernel/execution_context.cpp
    kernel/kept_inputs.cpp
    kernel/extent_cache.cpp
    io/parquet/column_scan.cpp
    io/parquet/decimal_storage.cpp
    io/parquet/source.cpp
    io/parquet/row_reader.cpp
    io/parquet/row_group_predicate.cpp
    io/synthetic/source.cpp
    io/synthetic/table.cpp
    io/lateness.cpp
    io/string_codes.cpp
    io/table_cache.cpp
    io/table_files.cpp
    plan/ops/source.cpp
    plan/ops/filter.cpp
    plan/ops/project.cpp
    plan/ops/aggregate.cpp
    plan/ops/join.cpp
    plan/ops/union.cpp
    plan/ops/sort.cpp
    plan/ops/limit.cpp
    plan/ops/one_row.cpp
    plan/ops/late_materialize.cpp
    plan/ops/window.cpp
    plan/ops/cte_ref.cpp
    plan/ops/cte_consumer.cpp
    plan/ops/hop.cpp
    lang/sexp/printer.cpp
    lang/sexp/parser.cpp
    lang/sql/ast.cpp
    lang/sql/lexer.cpp
    lang/sql/parser.cpp
    lang/sql/printer.cpp
    plan/passes/const_eval.cpp
    plan/passes/unbound_vars.cpp
    plan/passes/typing.cpp
    plan/passes/column_pruning.cpp
    plan/passes/estimate_stats.cpp
    plan/passes/qualify_columns.cpp
    plan/passes/equijoin.cpp
    plan/passes/join_order.cpp
    plan/passes/cbo/dpccp.cpp
    plan/passes/top_sort.cpp
    plan/passes/push_limit.cpp
    plan/passes/eager_aggregation.cpp
    plan/passes/window_top_k.cpp
    plan/passes/predicate_requirements.cpp
    plan/passes/row_group_predicate.cpp
    plan/passes/runtime_filters.cpp
    plan/passes/self_equality.cpp
    plan/passes/simplify_outer_joins.cpp
    plan/passes/late_materialization.cpp
    plan/passes/flatten_conjuncts.cpp
    plan/passes/flatten_disjuncts.cpp
    plan/passes/factor_conjuncts.cpp
    plan/passes/flatten_joins.cpp
    plan/passes/hop_windows.cpp
    plan/clone_expr.cpp
    plan/clone_operator.cpp
    plan/passes/cte_reuse.cpp
    plan/pipeline.cpp
    plan/plan_print.cpp
    plan/types/literals.cpp
    plan/build.cpp
    plan/sql_lowering.cpp
    kernel/query_modules.cpp
    kernel/vm_function.cpp
    kernel/vm_program.cpp
    kernel/column_value.cpp
    kernel/gen.cpp
    kernel/aggregate_key.cpp
    kernel/join_key.cpp
    kernel/join_gen.cpp
    kernel/builder.cpp
    kernel/annotate_type.cpp
    kernel/cast_rules.cpp
    kernel/regex.cpp
    kernel/spec.cpp
    kernel/lib.cpp
    kernel/compiler.cpp
    kernel/finalize.cpp
    kernel/finalize_fused.cpp
    kernel/image.cpp
    exec/instrumentation/operator.cpp
    scheduler/instrumentation/task.cpp
    exec/runtime_filter.cpp
    exec/late_materialize_exec.cpp
    exec/sort_exec.cpp
    exec/sort_key_ops.cpp
    exec/window_exec.cpp
    exec/planner_helpers.cpp
    exec/plan_builder.cpp
    scheduler/connection.cpp
    scheduler/connections/local.cpp
    scheduler/pipeline_window.cpp
    scheduler/port.cpp
    scheduler/tasks/cte_spool.cpp
    scheduler/tasks/hop.cpp
    scheduler/tasks/scan_morsels.cpp
    scheduler/settings/engine_settings.cpp
    scheduler/impl/executor.cpp
    scheduler/graph.cpp
    scheduler/spec/graph_spec.cpp
    scheduler/lowering/plan_lowerer.cpp
    scheduler/tasks/runtime_adapter.cpp
    scheduler/lowering/scan_split.cpp
    scheduler/lowering/task_factory.cpp
    scheduler/impl/single_threaded_scheduler.cpp
    scheduler/impl/threaded_scheduler.cpp
    scheduler/impl/worker_pool.cpp
    scheduler/utils/work_permits.cpp
)
target_include_directories(qumirdb PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/..)
target_include_directories(qumirdb PRIVATE ${LLVM_INCLUDE_DIRS})
target_compile_definitions(qumirdb PUBLIC QDB_SOURCE_DIR="${CMAKE_CURRENT_SOURCE_DIR}")
target_compile_features(qumirdb PUBLIC cxx_std_23)
if(QDB_ENABLE_TPDE)
    # Ahead of the qumir link group, which resolves its qumir symbols.
    target_link_libraries(qumirdb PUBLIC qumir_codegen_tpde)
endif()
if(UNIX AND NOT APPLE)
    target_link_libraries(qumirdb PUBLIC
        "$<LINK_GROUP:RESCAN,qumir,qumir_runtime,qumir_codegen_llvm>"
    )
else()
    target_link_libraries(qumirdb PUBLIC
        qumir
        qumir_runtime
        qumir_codegen_llvm
    )
endif()
target_link_libraries(qumirdb PUBLIC
    qumirdb_data
    PkgConfig::ARROW
    PkgConfig::PARQUET
    PkgConfig::PCRE2
    ${CMAKE_DL_LIBS}
)

# Modules and kernel libraries written in oz. The binaries read them when they compile
# kernels, so they ship next to them, and the kernel fingerprint covers them.
set(QDB_MODULES
    modules/qumirdb.oz
    modules/row_group_interval.oz
)
set(QDB_KERNEL_LIBRARIES
    hop.oz
    instrumentation.oz
    row_table.oz
    aggregation/aggregation_finalize_states.oz
    aggregation/aggregation_hashtable_generic.oz
    aggregation/aggregation_rows.oz
    aggregation/aggregation_string_reducer.oz
    aggregation/key_ops_i64.oz
    aggregation/owned_arena_lifecycle.oz
    aggregation/owned_blocks.oz
    aggregation/robin_hood_dual_key.oz
    aggregation/robin_hood_rehash_generic.oz
    aggregation/string_ops.oz
    aggregation/sum_runs.oz
    aggregation/swiss_group.oz
    join/join_cross.oz
    join/join_residual_default.oz
    join/join_rows.oz
    join/join_semi_anti.oz
    join/join_table.oz
    join/join_update.oz
    join/key_range.oz
    join/materialize.oz
    join/runtime_filter.oz
    sort/heap.oz
    sort/materialize.oz
    sort/radix.oz
    sort/sort_rowids.oz
    sort/window.oz
    sort/window_carry.oz
    sort/window_range.oz
    state/aggregate.oz
    state/cross_join.oz
    state/join.oz
    state/pipeline.oz
    state/row_join.oz
    state/sort.oz
    state/sum_runs.oz
    state/window.oz
)
# The rows of KernelLibraryFiles in kernel/query_modules.cpp: a library missing here does not
# load at all, so it cannot escape the fingerprint or the package.
set(QDB_KERNEL_LIBRARY_ROWS)
foreach(library IN LISTS QDB_KERNEL_LIBRARIES)
    cmake_path(GET library PARENT_PATH kind)
    cmake_path(GET library FILENAME name)
    install(FILES kernel/${library} DESTINATION ${QDB_MODULES_DIR}/${kind} COMPONENT engine)
    if(NOT kind)
        set(kind ".")
    endif()
    string(APPEND QDB_KERNEL_LIBRARY_ROWS "{\"${kind}\", \"${name}\"},\n")
endforeach()
file(CONFIGURE OUTPUT ${CMAKE_CURRENT_BINARY_DIR}/kernel_libraries.inc CONTENT "${QDB_KERNEL_LIBRARY_ROWS}" @ONLY)
install(FILES ${QDB_MODULES} DESTINATION ${QDB_MODULES_DIR} COMPONENT engine)

# The kernel/state libraries are host code on the native path: qumirc compiles them
# with LLVM -O3 whatever backend the query JIT uses, and native kernels call them as
# extern functions. Wasm kernels still compile them in. The Parquet scan calls
# kernel/parquet/nulls.oz and snappy.oz the same way.
set(QDB_STATE_LIBRARIES ${QDB_KERNEL_LIBRARIES})
list(FILTER QDB_STATE_LIBRARIES INCLUDE REGEX "^state/")
list(APPEND QDB_STATE_LIBRARIES parquet/nulls.oz parquet/snappy.oz)
list(TRANSFORM QDB_STATE_LIBRARIES PREPEND ${CMAKE_CURRENT_SOURCE_DIR}/kernel/)
set(QDB_STATE_OBJECTS)
set(QDB_STATE_ANCHORS)
# qumirc targets the generic CPU; on x86-64 raise it to x86-64-v3. Keep the check
# in modules/qumirdb.cpp in step.
set(QDB_STATE_TARGET_FLAGS)
if(CMAKE_SYSTEM_PROCESSOR MATCHES "^(x86_64|AMD64)$")
    set(QDB_STATE_TARGET_FLAGS --target-features
        +cx16,+sahf,+popcnt,+sse3,+ssse3,+sse4.1,+sse4.2,+avx,+avx2,+bmi,+bmi2,+f16c,+fma,+lzcnt,+movbe,+xsave)
endif()
foreach(library IN LISTS QDB_STATE_LIBRARIES)
    get_filename_component(name ${library} NAME_WE)
    set(object ${CMAKE_CURRENT_BINARY_DIR}/kernel_state_${name}.o)
    # Only the library's own top-level functions stay global: qumirdb.oz brings the
    # `used` wasm helper __multi3, with a non-standard ABI, and generic instances.
    # A generic function, `(fun <name> [...] ...)`, has no symbol to export.
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS ${library})
    file(STRINGS ${library} functions REGEX "^[ \t]*\\(fun[ \t]+[A-Za-z0-9_]+[ \t]*(\\(|$)")
    if(NOT functions)
        # qumirc without --export would export everything, __multi3 included.
        message(FATAL_ERROR "kernel/state/${name}.oz: no (fun <name> ...) to export")
    endif()
    list(TRANSFORM functions REPLACE "^[ \t]*\\(fun[ \t]+([A-Za-z0-9_]+).*" "--export;\\1")
    # One function of the object pulls the whole object into the binary.
    list(GET functions 1 anchor)
    string(APPEND QDB_STATE_ANCHORS "QDB_STATE_ANCHOR(${anchor})\n")
    add_custom_command(
        OUTPUT ${object}
        COMMAND qumirc --core -c -O3 ${QDB_STATE_TARGET_FLAGS}
            --module-path ${CMAKE_CURRENT_SOURCE_DIR}/modules ${functions}
            ${library} -o ${object}
        DEPENDS qumirc ${library} ${CMAKE_CURRENT_SOURCE_DIR}/modules/qumirdb.oz
        COMMENT "Compiling kernel/state/${name}.oz"
        VERBATIM)
    list(APPEND QDB_STATE_OBJECTS ${object})
endforeach()
# Members of libqumirdb, so they and the runtime they call (qdb_alloc) resolve within
# one archive; QumirDbRuntimeSymbolAnchors in qumirdb.cpp pulls them into the binary
# through the anchors listed here.
set_source_files_properties(${QDB_STATE_OBJECTS} PROPERTIES EXTERNAL_OBJECT TRUE GENERATED TRUE)
target_sources(qumirdb PRIVATE ${QDB_STATE_OBJECTS})
file(CONFIGURE OUTPUT ${CMAKE_CURRENT_BINARY_DIR}/kernel_state_anchors.inc CONTENT "${QDB_STATE_ANCHORS}" @ONLY)
target_include_directories(qumirdb PRIVATE ${CMAKE_CURRENT_BINARY_DIR})

# The cache of kernel objects finds a function by its name, so its key needs a fingerprint of
# everything that decides the body behind a name: the oz libraries, the C++ that generates
# kernels and their types, and the Qumir compiler. The build computes it into a constant.
get_target_property(sources qumirdb SOURCES)
get_target_property(dataSources qumirdb_data SOURCES)
list(APPEND sources ${dataSources})
string(REPLACE "${CMAKE_CURRENT_SOURCE_DIR}/" "" sources "${sources}")
# A path in a generator expression follows : or , and stops the build as an unreadable file.
list(FILTER sources INCLUDE REGEX "(^|[:,])(kernel|modules|plan/types)/")
set(libraries ${QDB_KERNEL_LIBRARIES})
list(TRANSFORM libraries PREPEND kernel/)
list(APPEND sources ${QDB_MODULES} ${libraries})
list(TRANSFORM sources PREPEND qdb/)
foreach(target qumir qumir_codegen_llvm)
    get_target_property(directory ${target} SOURCE_DIR)
    cmake_path(RELATIVE_PATH directory BASE_DIRECTORY ${PROJECT_SOURCE_DIR})
    get_target_property(compiler ${target} SOURCES)
    list(TRANSFORM compiler PREPEND ${directory}/)
    list(APPEND sources ${compiler})
endforeach()
list(JOIN sources "\n" sources)
set(fingerprint ${CMAKE_CURRENT_BINARY_DIR}/kernel_fingerprint)
file(CONFIGURE OUTPUT ${fingerprint}.txt CONTENT "${sources}\n" @ONLY)
add_custom_command(
    OUTPUT ${fingerprint}.cpp
    COMMAND ${CMAKE_COMMAND} -DROOT=${PROJECT_SOURCE_DIR} -DSOURCES=${fingerprint}.txt
        -DOUTPUT=${fingerprint}.cpp -P ${PROJECT_SOURCE_DIR}/cmake/KernelFingerprint.cmake
    DEPENDS ${fingerprint}.txt ${PROJECT_SOURCE_DIR}/cmake/KernelFingerprint.cmake
    DEPFILE ${fingerprint}.cpp.d
    COMMENT "Fingerprinting the kernel sources"
    VERBATIM)
target_sources(qumirdb PRIVATE ${fingerprint}.cpp)
