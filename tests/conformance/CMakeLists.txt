# Conformance toolset (ADR-0009, roadmap M3-15): the differential harness
# against the pinned SQLite, SQLite's corpus of database files, and
# SQLite-style failure sweeps. Built with SQLITE_MT_CONFORMANCE=ON (the
# conformance presets); its tests carry the CTest label "conformance".

# The SQLite source tree of the pinned version, for its test files only
# (never compiled or linked). Its SHA3-256 was checked once by hand against
# the value sqlite.org publishes
# (1f452f4ec87773effe57e6cb21a437383b90837d4ad68873de3cecca3c193f0f).
if(POLICY CMP0135)  # extracted files get the extraction time (see Dependencies.cmake)
  cmake_policy(SET CMP0135 NEW)
endif()
FetchContent_Declare(sqlite3_source
  URL https://www.sqlite.org/2026/sqlite-src-3550000.zip
  URL_HASH SHA256=253298b330bb5c78035db3334610b7aad3f03f92f6079a667ab22d58e3c91a8f)
FetchContent_MakeAvailable(sqlite3_source)  # no CMakeLists: just unpacked

# The harness and SQLite's corpus.
add_executable(sqlite_mt_conformance_tests
  differential.cpp
  corpus.cpp
  fuzz_corpus_test.cpp
  sql_differential.cpp
  sql_generator.cpp
  sql_differential_test.cpp)
# The failure sweeps, in a binary of their own: they replace the global
# operator new, which would hide AddressSanitizer's new/delete checks from
# the corpus run.
add_executable(sqlite_mt_failure_sweep_tests
  failure_sweep_test.cpp)

# The SQL differential tool (M4-11a): a workload on both engines.
add_executable(sqlite_mt_sqldiff
  sqldiff_main.cpp
  sql_differential.cpp
  sql_generator.cpp)
target_link_libraries(sqlite_mt_sqldiff PRIVATE sqlite_mt::sqlite_mt sqlite3_oracle)
target_include_directories(sqlite_mt_sqldiff PRIVATE "${PROJECT_SOURCE_DIR}/src" "${PROJECT_SOURCE_DIR}/tests")
sqlite_mt_configure_target(sqlite_mt_sqldiff)
# The tool itself: a generated workload, and its exit status.
add_test(NAME SqlDiff.GeneratedWorkload COMMAND sqlite_mt_sqldiff --generate 1000 300)
set_tests_properties(SqlDiff.GeneratedWorkload PROPERTIES TIMEOUT 300 LABELS conformance)

foreach(target sqlite_mt_conformance_tests sqlite_mt_failure_sweep_tests)
  target_link_libraries(${target} PRIVATE
    sqlite_mt::sqlite_mt
    GTest::gtest_main
    sqlite3_oracle)
  target_include_directories(${target} PRIVATE
    "${PROJECT_SOURCE_DIR}/src"
    "${PROJECT_SOURCE_DIR}/tests")
  target_compile_definitions(${target} PRIVATE
    SQLITE_MT_SQLITE_TEST_DIR="${sqlite3_source_SOURCE_DIR}/test"
    SQLITE_MT_MANIFEST_DIR="${CMAKE_CURRENT_SOURCE_DIR}/manifests")
  sqlite_mt_configure_target(${target})
  # Shorter than a CI job, so that a hang names its test.
  gtest_discover_tests(${target}
    DISCOVERY_TIMEOUT 60
    PROPERTIES TIMEOUT 900 LABELS conformance)
endforeach()