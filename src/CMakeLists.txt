add_library(sqlio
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
  api/memory_registry.cpp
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
  sql/complete.cpp
  sql/functions.cpp
  sql/user_functions.cpp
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
add_library(sqlio::sqlio ALIAS sqlio)

# Public headers live in include/; internal headers under src/ are included
# as "core/status.h" and are not part of the installed API.
target_include_directories(sqlio
  PUBLIC "$<BUILD_INTERFACE:${PROJECT_SOURCE_DIR}/include>"
  PRIVATE "${PROJECT_SOURCE_DIR}/src")

target_compile_definitions(sqlio PRIVATE
  SQLIO_VERSION_MAJOR=${PROJECT_VERSION_MAJOR}
  SQLIO_VERSION_MINOR=${PROJECT_VERSION_MINOR}
  SQLIO_VERSION_PATCH=${PROJECT_VERSION_PATCH}
  SQLIO_VERSION_STRING="${PROJECT_VERSION}")

# std::thread, std::mutex and std::condition_variable need the platform
# threads library on some systems.
find_package(Threads REQUIRED)
target_link_libraries(sqlio PUBLIC Threads::Threads)

# Test sync points (core/test_points.h) are compiled in only for builds with
# tests, so release builds of the engine carry no hooks.
if(SQLIO_TEST_POINTS)
  target_compile_definitions(sqlio PUBLIC SQLIO_TEST_POINTS=1)
endif()

# Linked into the shared library below, so position-independent.
set_target_properties(sqlio PROPERTIES POSITION_INDEPENDENT_CODE ON)

sqlio_configure_target(sqlio)

# sqlio_sourceid (ADR-0010): the commit the build was configured from
# (fixed at configure time: a later commit shows after CMake runs again).
find_package(Git QUIET)
set(sqlio_source_id "sqlio ${PROJECT_VERSION}")
if(GIT_FOUND)
  execute_process(COMMAND "${GIT_EXECUTABLE}" rev-parse HEAD
    WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}"
    OUTPUT_VARIABLE sqlio_commit OUTPUT_STRIP_TRAILING_WHITESPACE
    RESULT_VARIABLE sqlio_git_result ERROR_QUIET)
  if(sqlio_git_result EQUAL 0)
    string(APPEND sqlio_source_id " ${sqlio_commit}")
  endif()
endif()
set_source_files_properties(capi/capi.cpp PROPERTIES
  COMPILE_DEFINITIONS "SQLIO_SOURCE_ID=\"${sqlio_source_id}\"")

# The C ABI as a shared library (FR-API-01, ADR-0010). It exports the
# sqlio_* functions and nothing else: a version script on ELF, an
# exported-symbols list on Mach-O, __declspec(dllexport) on Windows.
add_library(sqlio_shared SHARED capi/capi.cpp)
add_library(sqlio::shared ALIAS sqlio_shared)
target_link_libraries(sqlio_shared PRIVATE sqlio)
target_include_directories(sqlio_shared
  PUBLIC "$<BUILD_INTERFACE:${PROJECT_SOURCE_DIR}/include>"
  PRIVATE "${PROJECT_SOURCE_DIR}/src")
target_compile_definitions(sqlio_shared PRIVATE SQLIO_C_EXPORTS)
set_target_properties(sqlio_shared PROPERTIES
  CXX_VISIBILITY_PRESET hidden
  VISIBILITY_INLINES_HIDDEN ON
  # Beside the executables, so Windows finds the DLL when tests run.
  RUNTIME_OUTPUT_DIRECTORY "${PROJECT_BINARY_DIR}/bin")
if(APPLE)
  target_link_options(sqlio_shared PRIVATE
    "LINKER:-exported_symbols_list,${CMAKE_CURRENT_SOURCE_DIR}/capi/exports.txt")
elseif(NOT WIN32)
  target_link_options(sqlio_shared PRIVATE
    "LINKER:--version-script=${CMAKE_CURRENT_SOURCE_DIR}/capi/exports.map")
endif()
sqlio_configure_target(sqlio_shared)
