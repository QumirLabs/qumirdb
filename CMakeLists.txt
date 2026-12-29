cmake_minimum_required(VERSION 3.30)
project(qumirdb VERSION 0.6.0)
enable_testing()
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)
# No C++20 modules here: without this, CMake 3.28+ with Ninja and GCC 14+ scans every
# file for them and adds -fmodules-ts, which also makes ccache skip the compile.
set(CMAKE_CXX_SCAN_FOR_MODULES OFF)

option(QDB_BUILD_SERVICE "Build QumirDB web service" OFF)
option(QDB_BUILD_DAEMON "Build QumirDB daemon" OFF)
option(QDB_BUILD_CLIENT "Build the QumirDB client library" OFF)
option(QDB_BUILD_TESTS "Build QumirDB tests" OFF)
option(QDB_BUILD_PARQUET_READER_WASM "Build the browser Parquet reader module (needs wasm clang, wasm-ld, externals/zstd)" OFF)
option(QDB_USE_CCACHE "Compile through ccache when it is installed" ON)
option(QDB_FUZZ "Build the libFuzzer targets in fuzz/ (clang only)" OFF)
# ClusterFuzzLite passes one sanitizer per build in CFLAGS and sets this empty.
set(QDB_FUZZ_SANITIZERS "address,undefined" CACHE STRING "Sanitizers of a QDB_FUZZ build")
# Static LLVM archives add ~50 MB to every binary linking the codegen; the shared
# libLLVM trades that for a runtime dependency on the LLVM package.
option(QDB_LLVM_LINK_SHARED "Link the shared libLLVM instead of static LLVM archives" OFF)
set(QUMIR_LLVM_LINK_SHARED ${QDB_LLVM_LINK_SHARED})
# Kafka streaming lives only in qdbd; needs librdkafka (rdkafka) and QDB_BUILD_DAEMON.
option(QDB_ENABLE_KAFKA "Link librdkafka into the daemon" OFF)
# The experimental tpde kernel backend; Qumir builds TPDE from externals/tpde.
option(QDB_ENABLE_TPDE "Build the tpde kernel backend (Linux AArch64 and x86-64, LLVM 22.1 or 23.1)" OFF)
set(QUMIR_ENABLE_TPDE ${QDB_ENABLE_TPDE})
if(QDB_ENABLE_TPDE)
    if(NOT EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/externals/tpde/CMakeLists.txt
       OR NOT EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/externals/tpde/deps/fadec)
        message(FATAL_ERROR "externals/tpde is not checked out, run: "
            "git submodule update --init --checkout externals/tpde && "
            "git -C externals/tpde submodule update --init deps/fadec deps/disarm")
    endif()
    set(QUMIR_TPDE_SOURCE_DIR ${CMAKE_CURRENT_SOURCE_DIR}/externals/tpde)
endif()
set(QDB_BUILD_NUMBER "0" CACHE STRING "Build number, becomes the Debian revision after the hyphen")

# The upstream version is bumped by hand above; the build number rides along as the
# Debian revision, so the package version reads 0.1.0-42.
set(QDB_DEB_VERSION "${PROJECT_VERSION}-${QDB_BUILD_NUMBER}")

# Only major.minor names the install tree, so patch releases replace files in place.
set(QDB_RELEASE "${PROJECT_VERSION_MAJOR}.${PROJECT_VERSION_MINOR}")
set(QDB_DATA_DIR "/var/lib/qumirdb-data" CACHE STRING "Writable data directory, created by the administrator")

# Build number 0 means a working copy; anything else comes from CI and names a package.
string(TIMESTAMP QDB_BUILD_DATE "%Y-%m-%d" UTC)
if(QDB_BUILD_NUMBER STREQUAL "0")
    set(QDB_VERSION_STRING "dev,${QDB_BUILD_DATE}")
else()
    execute_process(
        COMMAND git rev-parse --short=7 HEAD
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}
        OUTPUT_VARIABLE QDB_GIT_SHA
        OUTPUT_STRIP_TRAILING_WHITESPACE
        ERROR_QUIET)
    if(QDB_GIT_SHA)
        set(QDB_VERSION_STRING "${PROJECT_VERSION}-${QDB_BUILD_NUMBER},${QDB_GIT_SHA},${QDB_BUILD_DATE}")
    else()
        set(QDB_VERSION_STRING "${PROJECT_VERSION}-${QDB_BUILD_NUMBER},${QDB_BUILD_DATE}")
    endif()
endif()
message(STATUS "QumirDB version string: ${QDB_VERSION_STRING}")
set(QDB_PRIVATE_DIR "lib/qumirdb-${QDB_RELEASE}")
set(QDB_PRIVATE_BINDIR "${QDB_PRIVATE_DIR}/bin")
set(QDB_MODULES_DIR "${QDB_PRIVATE_DIR}/modules")

# Set before any target exists; the submodules under externals/ inherit it.
# A launcher passed on the command line (CI does) takes precedence.
if(QDB_USE_CCACHE AND NOT CMAKE_C_COMPILER_LAUNCHER AND NOT CMAKE_CXX_COMPILER_LAUNCHER)
    find_program(CCACHE_PROGRAM ccache)
    if(CCACHE_PROGRAM)
        set(CMAKE_C_COMPILER_LAUNCHER ${CCACHE_PROGRAM})
        set(CMAKE_CXX_COMPILER_LAUNCHER ${CCACHE_PROGRAM})
        message(STATUS "ccache: using ${CCACHE_PROGRAM}")
    else()
        message(STATUS "ccache: not found, compiling directly")
    endif()
elseif(CMAKE_CXX_COMPILER_LAUNCHER)
    message(STATUS "ccache: compiler launcher already set (${CMAKE_CXX_COMPILER_LAUNCHER})")
else()
    message(STATUS "ccache: disabled")
endif()

# Coverage feedback and sanitizers instrument the engine and Qumir, not only the targets.
if(QDB_FUZZ AND QDB_FUZZ_SANITIZERS)
    add_compile_options(-fsanitize=fuzzer-no-link,${QDB_FUZZ_SANITIZERS}
        -fno-sanitize-recover=all -fno-omit-frame-pointer)
    add_link_options(-fsanitize=${QDB_FUZZ_SANITIZERS})
endif()

add_subdirectory(externals)
add_subdirectory(qdb)
if(QDB_BUILD_DAEMON)
    add_subdirectory(qdbd)
endif()
if(QDB_BUILD_CLIENT)
    add_subdirectory(qdbc)
endif()
add_subdirectory(bin)
# The browser's Parquet reader module: needs wasm clang/wasm-ld and externals/zstd;
# CI and the packages turn it on.
if(QDB_BUILD_PARQUET_READER_WASM)
    add_subdirectory(service/parquet_reader)
endif()
if(QDB_BUILD_TESTS)
    add_subdirectory(test)
endif()
if(QDB_FUZZ)
    add_subdirectory(fuzz)
endif()
if(QDB_BUILD_SERVICE)
    add_subdirectory(service)
endif()

if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    include(cmake/QdbPackaging.cmake)
endif()
