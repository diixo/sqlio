add_library(sqlite_mt
  core/bytes.cpp
  core/check.cpp
  core/crc32c.cpp
  core/latch.cpp
  core/limits.cpp
  core/metrics.cpp
  core/status.cpp
  core/test_points.cpp
  core/version.cpp
  storage/btree.cpp
  storage/btree_write.cpp
  storage/ordered_table.cpp
  storage/pager.cpp
  storage/wal.cpp
  storage/journal.cpp
  storage/storage.cpp
  storage/durable_table.cpp
  storage/rowid.cpp
  storage/schema.cpp
  format/compare.cpp
  format/wal_format.cpp
  format/database_header.cpp
  format/sqlite_codec.cpp
  api/database_registry.cpp
  api/session.cpp
  capi/capi.cpp
  capi/open_target.cpp
  capi/result_codes.cpp
  catalog/catalog.cpp
  schema/index_schema.cpp
  schema/table_schema.cpp
  exec/evaluator.cpp
  exec/executor.cpp
  exec/planner.cpp
  scheduler/thread_pool.cpp
  sql/binder.cpp
  sql/functions.cpp
  sql/lexer.cpp
  sql/number.cpp
  sql/parser.cpp
  sql/value.cpp
  storage/versioned_table.cpp
  transaction/bind_table.cpp
  transaction/catalog_lookup.cpp
  transaction/connection.cpp
  transaction/database.cpp
  transaction/snapshot_registry.cpp
  transaction/transaction_manager.cpp
  vfs/memory_vfs.cpp
  vfs/os_vfs_posix.cpp
  vfs/os_vfs_windows.cpp)
add_library(sqlite_mt::sqlite_mt ALIAS sqlite_mt)

# Public headers live in include/; internal headers under src/ are included
# as "core/status.h" and are not part of the installed API.
target_include_directories(sqlite_mt
  PUBLIC "$<BUILD_INTERFACE:${PROJECT_SOURCE_DIR}/include>"
  PRIVATE "${PROJECT_SOURCE_DIR}/src")

target_compile_definitions(sqlite_mt PRIVATE
  SQLITE_MT_VERSION_MAJOR=${PROJECT_VERSION_MAJOR}
  SQLITE_MT_VERSION_MINOR=${PROJECT_VERSION_MINOR}
  SQLITE_MT_VERSION_PATCH=${PROJECT_VERSION_PATCH}
  SQLITE_MT_VERSION_STRING="${PROJECT_VERSION}")

# std::thread, std::mutex and std::condition_variable need the platform
# threads library on some systems.
find_package(Threads REQUIRED)
target_link_libraries(sqlite_mt PUBLIC Threads::Threads)

# Test sync points (core/test_points.h) are compiled in only for builds with
# tests, so release builds of the engine carry no hooks.
if(SQLITE_MT_TEST_POINTS)
  target_compile_definitions(sqlite_mt PUBLIC SQLITE_MT_TEST_POINTS=1)
endif()

# Linked into the shared library below, so position-independent.
set_target_properties(sqlite_mt PROPERTIES POSITION_INDEPENDENT_CODE ON)

sqlite_mt_configure_target(sqlite_mt)

# sqlite_mt_sourceid (ADR-0010): the commit the build was configured from
# (fixed at configure time: a later commit shows after CMake runs again).
find_package(Git QUIET)
set(sqlite_mt_source_id "sqlite-mt ${PROJECT_VERSION}")
if(GIT_FOUND)
  execute_process(COMMAND "${GIT_EXECUTABLE}" rev-parse HEAD
    WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}"
    OUTPUT_VARIABLE sqlite_mt_commit OUTPUT_STRIP_TRAILING_WHITESPACE
    RESULT_VARIABLE sqlite_mt_git_result ERROR_QUIET)
  if(sqlite_mt_git_result EQUAL 0)
    string(APPEND sqlite_mt_source_id " ${sqlite_mt_commit}")
  endif()
endif()
set_source_files_properties(capi/capi.cpp PROPERTIES
  COMPILE_DEFINITIONS "SQLITE_MT_SOURCE_ID=\"${sqlite_mt_source_id}\"")

# The C ABI as a shared library (FR-API-01, ADR-0010). It exports the
# sqlite_mt_* functions and nothing else: a version script on ELF, an
# exported-symbols list on Mach-O, __declspec(dllexport) on Windows.
add_library(sqlite_mt_shared SHARED capi/capi.cpp)
add_library(sqlite_mt::shared ALIAS sqlite_mt_shared)
target_link_libraries(sqlite_mt_shared PRIVATE sqlite_mt)
target_include_directories(sqlite_mt_shared
  PUBLIC "$<BUILD_INTERFACE:${PROJECT_SOURCE_DIR}/include>"
  PRIVATE "${PROJECT_SOURCE_DIR}/src")
target_compile_definitions(sqlite_mt_shared PRIVATE SQLITE_MT_C_EXPORTS)
set_target_properties(sqlite_mt_shared PROPERTIES
  CXX_VISIBILITY_PRESET hidden
  VISIBILITY_INLINES_HIDDEN ON
  # Beside the executables, so Windows finds the DLL when tests run.
  RUNTIME_OUTPUT_DIRECTORY "${PROJECT_BINARY_DIR}/bin")
if(APPLE)
  target_link_options(sqlite_mt_shared PRIVATE
    "LINKER:-exported_symbols_list,${CMAKE_CURRENT_SOURCE_DIR}/capi/exports.txt")
elseif(NOT WIN32)
  target_link_options(sqlite_mt_shared PRIVATE
    "LINKER:--version-script=${CMAKE_CURRENT_SOURCE_DIR}/capi/exports.map")
endif()
sqlite_mt_configure_target(sqlite_mt_shared)
