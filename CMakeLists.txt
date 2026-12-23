cmake_minimum_required(VERSION 3.20)

project(sqlite-mt
  VERSION 0.0.1
  DESCRIPTION "Embedded SQL database engine with concurrent write transactions"
  LANGUAGES C CXX)

# Strict ISO C++17 for every target (CON-01, CON-02).
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

# PROJECT_IS_TOP_LEVEL needs CMake 3.21; compare directories instead.
if(CMAKE_SOURCE_DIR STREQUAL PROJECT_SOURCE_DIR)
  set(sqlite_mt_is_top_level ON)
else()
  set(sqlite_mt_is_top_level OFF)
endif()
option(SQLITE_MT_BUILD_TESTS "Build the sqlite-mt tests" ${sqlite_mt_is_top_level})
option(SQLITE_MT_WARNINGS_AS_ERRORS "Treat compiler warnings as errors" OFF)
option(SQLITE_MT_BUILD_FUZZERS "Build libFuzzer targets (Clang or MSVC)" OFF)
option(SQLITE_MT_TEST_POINTS "Compile test sync points into the engine" ${SQLITE_MT_BUILD_TESTS})
# sqlite_mt_bench (M4.5-1); without the tests (and so without test points,
# the *-bench presets) for the published numbers (M4.5-15).
option(SQLITE_MT_BUILD_BENCH "Build the benchmark sqlite_mt_bench (fetches the SQLite oracle)" ${SQLITE_MT_BUILD_TESTS})
option(SQLITE_MT_CONFORMANCE "Build the conformance toolset (ADR-0009): fetches SQLite's source tree" OFF)

list(APPEND CMAKE_MODULE_PATH "${PROJECT_SOURCE_DIR}/cmake")
include(ProjectOptions)

if(SQLITE_MT_BUILD_FUZZERS)
  # Instrument everything that is built, including the library, for coverage
  # feedback and AddressSanitizer; fuzz targets add the libFuzzer driver.
  if(MSVC)
    add_compile_options(/fsanitize=address
      /fsanitize-coverage=inline-8bit-counters /fsanitize-coverage=edge
      /fsanitize-coverage=trace-cmp /fsanitize-coverage=trace-div)
  elseif(CMAKE_CXX_COMPILER_ID MATCHES "Clang")
    add_compile_options(-fsanitize=fuzzer-no-link,address,undefined
      -fno-omit-frame-pointer -fno-sanitize-recover=all)
    add_link_options(-fsanitize=address,undefined)
  else()
    message(FATAL_ERROR "SQLITE_MT_BUILD_FUZZERS needs Clang or MSVC")
  endif()
endif()

add_subdirectory(src)

if(SQLITE_MT_BUILD_TESTS)
  enable_testing()
  include(Dependencies)
  add_subdirectory(tests/unit)
  add_subdirectory(tests/capi)
  if(SQLITE_MT_CONFORMANCE)
    add_subdirectory(tests/conformance)
  endif()
endif()

if(SQLITE_MT_BUILD_BENCH)
  include(SqliteOracle)  # the benchmark compares with SQLite
  add_subdirectory(bench)
endif()

if(SQLITE_MT_BUILD_FUZZERS)
  include(SqliteOracle)  # the differential fuzz targets compare with SQLite
  add_subdirectory(tests/fuzz)
endif()
