add_library(qumirdb_remote
    serialization.cpp
    actors/collector.cpp
    actors/compile_thread.cpp
    actors/compute.cpp
    actors/gateway.cpp
    actors/handler_times.cpp
    actors/local_scheduler.cpp
    actors/pinger.cpp
    actors/query.cpp
    actors/scheduler.cpp
    partitioner/partitioner.cpp
    scheduler/graph_cleaner.cpp
    scheduler/remote_task.cpp
    http/router.cpp
)
if(QDB_ENABLE_KAFKA)
    find_package(PkgConfig REQUIRED)
    pkg_check_modules(RDKAFKA REQUIRED IMPORTED_TARGET rdkafka)
    target_sources(qumirdb_remote PRIVATE
        actors/kafka/inbox.cpp
        actors/kafka/reader.cpp
        sources/kafka/raw_codec.cpp
        sources/kafka/source.cpp
        sources/kafka/table.cpp
    )
    target_link_libraries(qumirdb_remote PUBLIC PkgConfig::RDKAFKA)
endif()
target_compile_features(qumirdb_remote PUBLIC cxx_std_23)
target_link_libraries(qumirdb_remote PUBLIC
    coroio_actors
    qumirdb
)
