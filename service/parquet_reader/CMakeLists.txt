# The browser's Parquet reader: decode.oz, nulls.oz, snappy.oz and the ZSTD
# decompressor (decompress.c), a static module for wasm32 and wasm64 that each query
# instantiates on its own memory. Kernel modules leave [256 KiB, 1 MiB) of that
# memory unused (their stack is below 256 KiB, their data starts at 1 MiB, see
# RunWasmLd in bin/plan_export.cpp); the reader's data and stack are linked
# there, and --initial-memory fails the link if they pass 1 MiB.
find_package(LLVM REQUIRED CONFIG)
find_program(QDB_WASM_CLANG NAMES clang clang-22 HINTS ${LLVM_TOOLS_BINARY_DIR} REQUIRED)
find_program(QDB_WASM_LD NAMES wasm-ld wasm-ld-22 HINTS ${LLVM_TOOLS_BINARY_DIR} REQUIRED)

set(QDB_ZSTD_LIB ${CMAKE_SOURCE_DIR}/externals/zstd/lib)
if(NOT EXISTS ${QDB_ZSTD_LIB}/zstd.h)
    message(FATAL_ERROR "externals/zstd is not checked out, run: git submodule update --init externals/zstd")
endif()

# Decompression only: no legacy formats, no assembly, no libc (libc/ declares
# the few functions zstd calls). No -msimd128: zstd has no wasm SIMD code for
# decompression, and the vectorization clang adds on its own slows it down.
set(QDB_PARQUET_READER_C_SOURCES
    ${CMAKE_CURRENT_SOURCE_DIR}/decompress.c
    ${QDB_ZSTD_LIB}/common/entropy_common.c
    ${QDB_ZSTD_LIB}/common/error_private.c
    ${QDB_ZSTD_LIB}/common/fse_decompress.c
    ${QDB_ZSTD_LIB}/common/xxhash.c
    ${QDB_ZSTD_LIB}/common/zstd_common.c
    ${QDB_ZSTD_LIB}/decompress/huf_decompress.c
    ${QDB_ZSTD_LIB}/decompress/zstd_ddict.c
    ${QDB_ZSTD_LIB}/decompress/zstd_decompress.c
    ${QDB_ZSTD_LIB}/decompress/zstd_decompress_block.c
)

# The decoder's entry points, defined once for qumirc and wasm-ld.
set(QDB_PQ_EXPORTS pq_begin_chunk pq_decode pq_release)
set(QDB_PQ_QUMIRC_EXPORTS ${QDB_PQ_EXPORTS})
list(TRANSFORM QDB_PQ_QUMIRC_EXPORTS PREPEND "--export;")
set(QDB_PQ_LD_EXPORTS ${QDB_PQ_EXPORTS})
list(TRANSFORM QDB_PQ_LD_EXPORTS PREPEND "--export=")

# Next to qdb, where qdb_web of a working copy finds them; packages install
# them with the static files.
set(QDB_PARQUET_READER_DIR ${CMAKE_BINARY_DIR}/bin)
set(QDB_PARQUET_READER_MODULES)
foreach(bits 32 64)
    set(objects)
    foreach(source IN LISTS QDB_PARQUET_READER_C_SOURCES)
        get_filename_component(name ${source} NAME_WE)
        set(object ${CMAKE_CURRENT_BINARY_DIR}/wasm${bits}/${name}.o)
        add_custom_command(
            OUTPUT ${object}
            COMMAND ${QDB_WASM_CLANG} --target=wasm${bits}-unknown-unknown -O3 -mbulk-memory
                -nostdlibinc -isystem ${CMAKE_CURRENT_SOURCE_DIR}/libc -I${QDB_ZSTD_LIB}
                -DZSTD_DISABLE_ASM -DZSTD_LEGACY_SUPPORT=0 -DXXH_NO_STDLIB
                -MD -MF ${object}.d -c ${source} -o ${object}
            DEPENDS ${source}
            DEPFILE ${object}.d
            COMMENT "Compiling ${name}.c for wasm${bits}"
            VERBATIM)
        list(APPEND objects ${object})
    endforeach()

    # decode.oz uses nulls.oz and snappy.oz, found next to it, and qumirdb.oz. Chrome has wasm
    # SIMD since version 91: 16-byte copies become v128 loads and stores.
    set(decoder ${CMAKE_CURRENT_BINARY_DIR}/wasm${bits}/decode.o)
    add_custom_command(
        OUTPUT ${decoder}
        COMMAND qumirc --core -c -O3 --wasm${bits} --target-features +simd128
            --module-path ${CMAKE_SOURCE_DIR}/qdb/modules
            ${QDB_PQ_QUMIRC_EXPORTS}
            ${CMAKE_SOURCE_DIR}/qdb/kernel/parquet/decode.oz -o ${decoder}
        DEPENDS qumirc ${CMAKE_SOURCE_DIR}/qdb/kernel/parquet/decode.oz ${CMAKE_SOURCE_DIR}/qdb/kernel/parquet/nulls.oz
            ${CMAKE_SOURCE_DIR}/qdb/kernel/parquet/snappy.oz ${CMAKE_SOURCE_DIR}/qdb/modules/qumirdb.oz
        COMMENT "Compiling qdb/kernel/parquet for wasm${bits}"
        VERBATIM)

    set(memory64)
    if(bits EQUAL 64)
        set(memory64 -mwasm64)
    endif()
    set(module ${QDB_PARQUET_READER_DIR}/parquet_decode${bits}.wasm)
    add_custom_command(
        OUTPUT ${module}
        COMMAND ${QDB_WASM_LD} ${memory64} --no-entry --import-memory --fatal-warnings
            --no-stack-first --global-base=262144 -z stack-size=65536 --initial-memory=1048576
            ${QDB_PQ_LD_EXPORTS} --export=__heap_base
            -o ${module} ${decoder} ${objects}
        DEPENDS ${decoder} ${objects}
        COMMENT "Linking parquet_decode${bits}.wasm"
        VERBATIM)
    list(APPEND QDB_PARQUET_READER_MODULES ${module})
endforeach()
add_custom_target(parquet_reader ALL DEPENDS ${QDB_PARQUET_READER_MODULES})
set(QDB_PARQUET_READER_DIR ${QDB_PARQUET_READER_DIR} PARENT_SCOPE)

if(QDB_BUILD_SERVICE)
    install(FILES ${QDB_PARQUET_READER_MODULES}
        DESTINATION share/qumirdb-service/static
        COMPONENT service)
    install(FILES ${CMAKE_SOURCE_DIR}/externals/zstd/LICENSE
        DESTINATION share/doc/qumirdb-service
        RENAME zstd-LICENSE
        COMPONENT service)
endif()
