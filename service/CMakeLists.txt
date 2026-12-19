find_package(LLVM REQUIRED CONFIG)
llvm_map_components_to_libnames(LLVM_LIBS Support)

add_executable(qdb_web server.cpp)
target_compile_features(qdb_web PUBLIC cxx_std_23)
target_link_libraries(qdb_web PUBLIC coroio qumirdb)
target_include_directories(qdb_web PRIVATE ${LLVM_INCLUDE_DIRS}) # json
target_compile_definitions(qdb_web PRIVATE
    QDB_SERVICE_STATIC_DIR="${CMAKE_CURRENT_SOURCE_DIR}/static"
    QDB_SERVICE_DOCS_DIR="${CMAKE_SOURCE_DIR}/docs"
    QDB_BUILD_BIN_DIR="$<TARGET_FILE_DIR:qdb>"
    QDB_VERSION_STRING="${QDB_VERSION_STRING}"
)

install(PROGRAMS $<TARGET_FILE:qdb_web>
    DESTINATION bin
    RENAME qumirdb-service
    COMPONENT service)

# github-stats.json in the source tree is a snapshot for a working copy. The
# installed copy is written by the hourly updater and by the postinst, so the
# package must not ship (and on every upgrade restore) the stale snapshot.
install(DIRECTORY static/
    DESTINATION share/qumirdb-service/static
    COMPONENT service
    PATTERN "github-stats.json" EXCLUDE)

install(DIRECTORY ${CMAKE_SOURCE_DIR}/docs/
    DESTINATION share/qumirdb-service/docs
    COMPONENT service
    FILES_MATCHING PATTERN "*.md")

install(PROGRAMS github_stats.py
    DESTINATION ${QDB_PRIVATE_DIR}/tools
    COMPONENT service)

configure_file(qumirdb-service.service.in qumirdb-service.service @ONLY)
install(FILES ${CMAKE_CURRENT_BINARY_DIR}/qumirdb-service.service
    DESTINATION lib/systemd/system
    COMPONENT service)

configure_file(github_stats.cron.in qumirdb-service-github-stats @ONLY)
install(PROGRAMS ${CMAKE_CURRENT_BINARY_DIR}/qumirdb-service-github-stats
    DESTINATION /etc/cron.hourly
    COMPONENT service)
