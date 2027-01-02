find_package(PkgConfig REQUIRED)
find_package(LLVM REQUIRED CONFIG)

pkg_check_modules(GTEST gtest REQUIRED)

macro(ut_executable name source library)
    add_executable(${name} ${source})
    target_link_libraries(${name} ${library} ${GTEST_LIBRARIES})
    target_include_directories(${name} PRIVATE ${GTEST_INCLUDE_DIRS})
    target_link_directories(${name} PRIVATE ${GTEST_LIBRARY_DIRS})
    target_compile_options(${name} PRIVATE -Wno-character-conversion)
endmacro()

macro(ut name source)
    ut_executable(${name} ${source} qumirdb)
    add_test(NAME ${name} COMMAND ${name} ${ARGN} --gtest_output=xml:${CMAKE_CURRENT_BINARY_DIR}/${name}.xml)
endmacro()

find_program(QDB_PYTHON_EXECUTABLE python3)
if(QDB_PYTHON_EXECUTABLE)
    add_test(
        NAME test_benchmark_runner
        COMMAND ${QDB_PYTHON_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/test_benchmark_runner.py -v
    )
endif()

ut(test_io test_io.cpp)
if(QDB_BUILD_DAEMON)
    ut(test_distributed test_distributed.cpp)
    target_sources(test_distributed PRIVATE test_partitioner.cpp)
    if(QDB_ENABLE_KAFKA)
        target_sources(test_distributed PRIVATE test_kafka_table.cpp)
    endif()
    target_link_libraries(test_distributed qumirdb_remote)
    # llvm/Support/JSON.h reads the progress events of the answer.
    target_include_directories(test_distributed PRIVATE ${LLVM_INCLUDE_DIRS})
    target_compile_definitions(test_distributed PRIVATE QDB_TEST_DATA_DIR="${CMAKE_CURRENT_SOURCE_DIR}")
    # The query tests on a pool of one thread besides the default size.
    add_test(NAME test_distributed_actors_threads_1
        COMMAND test_distributed --actors:threads=1 --gtest_filter=DistributedScheduler.QueryActor*
            --gtest_output=xml:${CMAKE_CURRENT_BINARY_DIR}/test_distributed_actors_threads_1.xml)
    # Pull requests skip it (ctest -LE nightly); pushes to master and the nightly run it.
    set_tests_properties(test_distributed_actors_threads_1 PROPERTIES LABELS nightly)
    if(QDB_PYTHON_EXECUTABLE)
        # qdb too: its local runs, and with the client library its --connect mode against the nodes.
        add_test(NAME test_qdbd_cli
            COMMAND ${QDB_PYTHON_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/test_qdbd_cli.py
                $<TARGET_FILE:qdbd> $<TARGET_FILE:qdb> -v)
        # Timing-dependent process tests: off the pull-request run, like the variant above.
        set_tests_properties(test_qdbd_cli PROPERTIES LABELS nightly)
    endif()
endif()
if(QDB_BUILD_CLIENT)
    # Without qumirdb: the client and the sinks that write what it reads need qumirdb_data only.
    ut_executable(test_qdbc test_qdbc.cpp qdbc)
    add_test(NAME test_qdbc COMMAND test_qdbc --gtest_output=xml:${CMAKE_CURRENT_BINARY_DIR}/test_qdbc.xml)
    if(QDB_BUILD_DAEMON)
        add_dependencies(test_qdbc qdbd)
        target_compile_definitions(test_qdbc PRIVATE
            QDB_TEST_QDBD="$<TARGET_FILE:qdbd>" QDB_TEST_DATA_DIR="${CMAKE_CURRENT_SOURCE_DIR}")
    endif()
endif()
ut(test_execution_context test_execution_context.cpp)
ut(test_parquet_row_reader test_parquet_row_reader.cpp)
ut(test_stats test_stats.cpp)
ut(test_row_group_predicate test_row_group_predicate.cpp)
ut(test_row_group_pushdown_e2e test_row_group_pushdown_e2e.cpp)
ut(test_cbo test_cbo.cpp)
ut(test_sexp test_sexp.cpp)
ut(test_query_compiler test_query_compiler.cpp)
ut(test_aggregate test_aggregate.cpp)
ut(test_aggregate_table test_aggregate_table.cpp)
ut(test_filter test_filter.cpp)
ut(test_string_types test_string_types.cpp)
ut(test_string_ops test_string_ops.cpp)
ut(test_swiss_group test_swiss_group.cpp)
ut(test_hash_upsert test_hash_upsert.cpp)
ut(test_string_key_descriptor test_string_key_descriptor.cpp)
ut(test_owned_blocks test_owned_blocks.cpp)
ut(test_join_node test_join_node.cpp)
ut(test_join_key test_join_key.cpp)
ut(test_finalize_fused test_finalize_fused.cpp)
ut(test_project_type test_project_type.cpp)
ut(test_type_text test_type_text.cpp)
ut(test_project_kernel test_project_kernel.cpp)
ut(test_kernel_vm test_kernel_vm.cpp)
ut(test_kernel_image test_kernel_image.cpp)
ut(test_kernel_spec test_kernel_spec.cpp)
ut(test_project_e2e test_project_e2e.cpp)
ut(test_external_module test_external_module.cpp)
ut(test_join_pipeline test_join_pipeline.cpp)
ut(test_join_kernel test_join_kernel.cpp)
ut(test_join_planner test_join_planner.cpp)
ut(test_join_asymmetric test_join_asymmetric.cpp)
ut(test_runtime_filter test_runtime_filter.cpp)
ut(test_lexer test_lexer.cpp)
add_library(regtest_lib STATIC regtest_lib.cpp)
target_link_libraries(regtest_lib PUBLIC qumirdb)
# mock_source.h pulls test_batch.h, which uses gtest; Homebrew keeps it off the default path.
target_include_directories(regtest_lib PRIVATE ${LLVM_INCLUDE_DIRS} ${GTEST_INCLUDE_DIRS})
target_compile_options(regtest_lib PRIVATE -Wno-character-conversion)
ut(test_parquet_decode test_parquet_decode.cpp)
ut_executable(test_reg test_reg.cpp qumirdb)
target_sources(test_reg PRIVATE test_regtest_lib.cpp)
target_link_libraries(test_reg regtest_lib)
# The JIT cache of the regression runs; empty runs test_reg with its own default.
set(QDB_JIT_CACHE_DIR "" CACHE PATH "Persistent JIT cache directory passed to test_reg by ctest")
set(QDB_REG_ARGS ${CMAKE_SOURCE_DIR}/test/regtest)
if(QDB_JIT_CACHE_DIR)
    list(APPEND QDB_REG_ARGS --jit:cache_dir=${QDB_JIT_CACHE_DIR})
endif()
# Seconds after which ctest fails an entry with a hanging query. The slowest took 778 in one nightly run, and another CI machine needs half as much again.
set(QDB_REG_TIMEOUT 2000)
# The longest test by far: gtest shards that ctest -j runs in parallel.
foreach(shard RANGE 3)
    add_test(NAME test_reg_${shard} COMMAND test_reg ${QDB_REG_ARGS}
        --gtest_output=xml:${CMAKE_CURRENT_BINARY_DIR}/test_reg_${shard}.xml)
    # COST starts the long tests first when ctest has no timing history, as in CI.
    set_tests_properties(test_reg_${shard} PROPERTIES COST 100 TIMEOUT ${QDB_REG_TIMEOUT}
        ENVIRONMENT "GTEST_TOTAL_SHARDS=4;GTEST_SHARD_INDEX=${shard}")
endforeach()
# The window cases over key ranges (wiki Window-parallelism) with seven ranges:
# the fixtures are too small for auto to choose them. Four scan tasks give the
# single scheduler several lanes too. One rowset per queue lane makes a task
# that holds rows back for a later output block at once. Morsels of one row group
# let a lane take the row groups of a blocked one. The HOP and synthetic cases have
# no window operator; the filter leaves them out.
add_test(NAME test_reg_window_range COMMAND test_reg ${QDB_REG_ARGS}
    --window:range_partition=true --shuffle:partitions=7 --scan:max_tasks=4 --queue:depth=1
    --scan:morsel_rows=1
    "--gtest_filter=*window*:*rank*-*hop_*:*synthetic*"
    --gtest_output=xml:${CMAKE_CURRENT_BINARY_DIR}/test_reg_window_range.xml)
set_tests_properties(test_reg_window_range PROPERTIES COST 50 TIMEOUT ${QDB_REG_TIMEOUT})
# The whole suite on the Qumir VM kernel backend against the LLVM goldens (#109),
# except the cases with external modules, which run on LLVM only.
# Disabled: VM coverage will be enabled per suite.
# set(QDB_REG_VM_EXCLUDED external_modules shared_operand_evaluated_once)
# list(TRANSFORM QDB_REG_VM_EXCLUDED PREPEND "RegQuery.")
# list(TRANSFORM QDB_REG_VM_EXCLUDED APPEND "_*")
# list(JOIN QDB_REG_VM_EXCLUDED ":" QDB_REG_VM_EXCLUDED_FILTER)
# add_test(NAME test_reg_vm COMMAND test_reg ${QDB_REG_ARGS} --kernel:backend=vm
#     "--gtest_filter=RegQuery.*-${QDB_REG_VM_EXCLUDED_FILTER}"
#     --gtest_output=xml:${CMAKE_CURRENT_BINARY_DIR}/test_reg_vm.xml)
# set_tests_properties(test_reg_vm PROPERTIES COST 100)
# The whole suite over another table: the symmetric join table
# (test_reg_symmetric_join), the row layout of the aggregate table from the start
# (test_reg_row_aggregate) and the global aggregate cascade (test_reg_cascade_global;
# the fixtures are too small for auto to choose it). A full pass costs as much as
# test_reg_0..3 together, so they are registered only on request.
option(QDB_TEST_REG_VARIANTS
    "Register the regression suite variants (test_reg_symmetric_join, test_reg_row_aggregate, test_reg_cascade_global, test_reg_plain_fixtures, test_reg_system_allocator)" OFF)
if(QDB_TEST_REG_VARIANTS)
    add_test(NAME test_reg_symmetric_join COMMAND test_reg ${QDB_REG_ARGS} --join:table=symmetric
        --gtest_output=xml:${CMAKE_CURRENT_BINARY_DIR}/test_reg_symmetric_join.xml)
    set_tests_properties(test_reg_symmetric_join PROPERTIES COST 400 TIMEOUT ${QDB_REG_TIMEOUT} LABELS variant)
    add_test(NAME test_reg_row_aggregate COMMAND test_reg ${QDB_REG_ARGS} --aggregate:table=row
        --gtest_output=xml:${CMAKE_CURRENT_BINARY_DIR}/test_reg_row_aggregate.xml)
    set_tests_properties(test_reg_row_aggregate PROPERTIES COST 400 TIMEOUT ${QDB_REG_TIMEOUT} LABELS variant)
    add_test(NAME test_reg_cascade_global COMMAND test_reg ${QDB_REG_ARGS} --aggregate:cascade_global=true
        --gtest_output=xml:${CMAKE_CURRENT_BINARY_DIR}/test_reg_cascade_global.xml)
    set_tests_properties(test_reg_cascade_global PROPERTIES COST 400 TIMEOUT ${QDB_REG_TIMEOUT} LABELS variant)
    # Fixtures without dictionary encoding keep the plain string read path covered; the default fixtures are dictionary-encoded.
    add_test(NAME test_reg_plain_fixtures COMMAND test_reg ${QDB_REG_ARGS}
        --plain-fixtures
        --gtest_output=xml:${CMAKE_CURRENT_BINARY_DIR}/test_reg_plain_fixtures.xml)
    set_tests_properties(test_reg_plain_fixtures PROPERTIES COST 400 TIMEOUT ${QDB_REG_TIMEOUT} LABELS variant)
    # The default allocator is extent; this keeps the system path covered.
    add_test(NAME test_reg_system_allocator COMMAND test_reg ${QDB_REG_ARGS} --memory:allocator=system
        --gtest_output=xml:${CMAKE_CURRENT_BINARY_DIR}/test_reg_system_allocator.xml)
    set_tests_properties(test_reg_system_allocator PROPERTIES COST 400 TIMEOUT ${QDB_REG_TIMEOUT} LABELS variant)
endif()
ut(test_equijoin test_equijoin.cpp)
ut(test_outer_join_to_anti test_outer_join_to_anti.cpp)
ut(test_simplify_outer_joins test_simplify_outer_joins.cpp)
ut(test_subquery_scope test_subquery_scope.cpp)
ut(test_const_eval test_const_eval.cpp)
ut(test_cte_reuse test_cte_reuse.cpp)
ut(test_cte_materialize test_cte_materialize.cpp)
ut(test_config test_config.cpp)
ut(test_engine_settings test_engine_settings.cpp)
ut(test_sort_row_id test_sort_row_id.cpp)
ut(test_sort test_sort.cpp)
ut(test_sort_plan test_sort_plan.cpp)
ut(test_sql_binding test_sql_binding.cpp)
ut(test_late_materialization test_late_materialization.cpp)
ut(test_scheduler_connection test_scheduler_connection.cpp)
ut(test_operator_instrumentation test_operator_instrumentation.cpp)
ut(test_scheduler_graph test_scheduler_graph.cpp)
ut(test_graph_spec test_graph_spec.cpp)
target_compile_definitions(test_graph_spec PRIVATE QDB_TEST_DATA_DIR="${CMAKE_CURRENT_SOURCE_DIR}")
ut(test_scheduler_queues test_scheduler_queues.cpp)
ut(test_scheduler_runtime_adapter test_scheduler_runtime_adapter.cpp)
ut(test_scheduler_scan_split test_scheduler_scan_split.cpp)
ut(test_exec_plan_builder test_exec_plan_builder.cpp)
target_compile_definitions(test_exec_plan_builder PRIVATE QDB_TEST_DATA_DIR="${CMAKE_CURRENT_SOURCE_DIR}")
ut(test_scheduler_threaded test_scheduler_threaded.cpp)
ut(test_window_plan test_window_plan.cpp)
ut(test_hop_plan test_hop_plan.cpp)
ut(test_hop_exec test_hop_exec.cpp)
ut(test_window_exec test_window_exec.cpp)

# JavaScript execution tests (Node.js required), matching externals/qumir.
find_program(QDB_NODE_EXECUTABLE node)
if(QDB_NODE_EXECUTABLE)
    add_test(
        NAME test_plan_export_integration
        COMMAND ${QDB_NODE_EXECUTABLE} ${CMAKE_SOURCE_DIR}/test/plan_export/run.mjs
            $<TARGET_FILE:qdb>
            ${CMAKE_SOURCE_DIR}/service/static/browser_runtime.js
            ${CMAKE_SOURCE_DIR}/test/regtest
            ${CMAKE_SOURCE_DIR}/test/plan_export/goldens
            --xml ${CMAKE_CURRENT_BINARY_DIR}/test_plan_export_integration.xml
        WORKING_DIRECTORY ${CMAKE_BINARY_DIR}
    )
    # The browser's Parquet reader module: its imports, memory range and decoding.
    if(QDB_BUILD_PARQUET_READER_WASM)
        add_test(
            NAME test_parquet_reader_js
            COMMAND ${QDB_NODE_EXECUTABLE} ${CMAKE_SOURCE_DIR}/test/parquet_reader.mjs
                ${QDB_PARQUET_READER_DIR}
                ${CMAKE_SOURCE_DIR}/service/static
                --xml ${CMAKE_CURRENT_BINARY_DIR}/test_parquet_reader_js.xml
            WORKING_DIRECTORY ${CMAKE_BINARY_DIR}
        )
    endif()
    # The browser runner's own handling of expected errors.
    add_test(
        NAME test_reg_lib_js
        COMMAND ${QDB_NODE_EXECUTABLE} ${CMAKE_SOURCE_DIR}/test/regtest_lib_self_test.mjs
            --xml ${CMAKE_CURRENT_BINARY_DIR}/test_reg_lib_js.xml
        WORKING_DIRECTORY ${CMAKE_BINARY_DIR}
    )
    # The shared regression suites whose variants list "js", on wasm64 and on
    # wasm32 (4-byte pointers).
    foreach(bits IN ITEMS 64 32)
        if(bits EQUAL 64)
            set(js_name test_reg_js)
            set(js_bits_args)
        else()
            set(js_name test_reg_js_wasm32)
            set(js_bits_args --wasm-bits ${bits})
        endif()
        add_test(
            NAME ${js_name}
            COMMAND ${QDB_NODE_EXECUTABLE} ${CMAKE_SOURCE_DIR}/test/test_reg.mjs
                $<TARGET_FILE:qdb>
                ${CMAKE_SOURCE_DIR}/service/static/browser_runtime.js
                ${CMAKE_SOURCE_DIR}/test/regtest
                ${js_bits_args}
                --xml ${CMAKE_CURRENT_BINARY_DIR}/${js_name}.xml
            WORKING_DIRECTORY ${CMAKE_BINARY_DIR}
        )
        if(bits EQUAL 64)
            # The longest test: start it first so it does not end the run.
            set_tests_properties(${js_name} PROPERTIES COST 200 TIMEOUT ${QDB_REG_TIMEOUT})
        else()
            # Pull requests skip it (ctest -LE nightly); pushes to master and the nightly run it.
            set_tests_properties(${js_name} PROPERTIES COST 100 TIMEOUT ${QDB_REG_TIMEOUT} LABELS nightly)
        endif()
    endforeach()
endif()
