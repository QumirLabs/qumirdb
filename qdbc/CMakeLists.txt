add_library(qdbc
    batch.cpp
    client.cpp
    csv.cpp
    events.cpp
)
target_compile_features(qdbc PUBLIC cxx_std_23)
target_include_directories(qdbc PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/..)
# The engine's data model and nothing of its runtime: no qumirdb, no LLVM. qumir_parser reads
# the JSON events.
target_link_libraries(qdbc
    PUBLIC coroio qumirdb_data
    PRIVATE coroio_dns qumir_parser
)
