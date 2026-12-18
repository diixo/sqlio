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

list(APPEND CMAKE_MODULE_PATH "${PROJECT_SOURCE_DIR}/cmake")
include(ProjectOptions)

add_subdirectory(src)

if(MULTISQLITE_BUILD_TESTS)
  enable_testing()
  include(Dependencies)
  add_subdirectory(tests/unit)
endif()
