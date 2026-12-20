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

add_executable(sqlite_mt_conformance_tests
  differential.cpp
  corpus.cpp
  fuzz_corpus_test.cpp
  failure_sweep_test.cpp)

target_link_libraries(sqlite_mt_conformance_tests PRIVATE
  sqlite_mt::sqlite_mt
  GTest::gtest_main
  sqlite3_oracle)

target_include_directories(sqlite_mt_conformance_tests PRIVATE
  "${PROJECT_SOURCE_DIR}/src"
  "${PROJECT_SOURCE_DIR}/tests")

target_compile_definitions(sqlite_mt_conformance_tests PRIVATE
  SQLITE_MT_SQLITE_TEST_DIR="${sqlite3_source_SOURCE_DIR}/test"
  SQLITE_MT_MANIFEST_DIR="${CMAKE_CURRENT_SOURCE_DIR}/manifests")

sqlite_mt_configure_target(sqlite_mt_conformance_tests)

gtest_discover_tests(sqlite_mt_conformance_tests
  DISCOVERY_TIMEOUT 60
  PROPERTIES TIMEOUT 3600 LABELS conformance)
