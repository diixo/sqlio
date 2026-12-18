cmake_minimum_required(VERSION 3.20)

project(multisqlite
  VERSION 0.0.1
  DESCRIPTION "Embedded SQL database engine with concurrent write transactions"
  LANGUAGES CXX)

# Strict ISO C++17 for every target (CON-01, CON-02).
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

# PROJECT_IS_TOP_LEVEL needs CMake 3.21; compare directories instead.
if(CMAKE_SOURCE_DIR STREQUAL PROJECT_SOURCE_DIR)
  set(multisqlite_is_top_level ON)
else()
  set(multisqlite_is_top_level OFF)
endif()
option(MULTISQLITE_BUILD_TESTS "Build the multisqlite tests" ${multisqlite_is_top_level})
option(MULTISQLITE_WARNINGS_AS_ERRORS "Treat compiler warnings as errors" OFF)
option(MULTISQLITE_BUILD_FUZZERS "Build libFuzzer targets (Clang or MSVC)" OFF)
option(MULTISQLITE_TEST_POINTS "Compile test sync points into the engine" ${MULTISQLITE_BUILD_TESTS})

list(APPEND CMAKE_MODULE_PATH "${PROJECT_SOURCE_DIR}/cmake")
include(ProjectOptions)

if(MULTISQLITE_BUILD_FUZZERS)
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
    message(FATAL_ERROR "MULTISQLITE_BUILD_FUZZERS needs Clang or MSVC")
  endif()
endif()

add_subdirectory(src)

if(MULTISQLITE_BUILD_TESTS)
  enable_testing()
  include(Dependencies)
  add_subdirectory(tests/unit)
endif()

if(MULTISQLITE_BUILD_FUZZERS)
  add_subdirectory(tests/fuzz)
endif()
