add_library(multisqlite
  core/bytes.cpp
  core/check.cpp
  core/crc32c.cpp
  core/latch.cpp
  core/limits.cpp
  core/status.cpp
  core/test_points.cpp
  core/version.cpp
  storage/ordered_table.cpp
  storage/versioned_table.cpp
  transaction/snapshot_registry.cpp
  vfs/memory_vfs.cpp)
add_library(multisqlite::multisqlite ALIAS multisqlite)

# Public headers live in include/; internal headers under src/ are included
# as "core/status.h" and are not part of the installed API.
target_include_directories(multisqlite
  PUBLIC "$<BUILD_INTERFACE:${PROJECT_SOURCE_DIR}/include>"
  PRIVATE "${PROJECT_SOURCE_DIR}/src")

target_compile_definitions(multisqlite PRIVATE
  MULTISQLITE_VERSION_MAJOR=${PROJECT_VERSION_MAJOR}
  MULTISQLITE_VERSION_MINOR=${PROJECT_VERSION_MINOR}
  MULTISQLITE_VERSION_PATCH=${PROJECT_VERSION_PATCH}
  MULTISQLITE_VERSION_STRING="${PROJECT_VERSION}")

# std::thread, std::mutex and std::condition_variable need the platform
# threads library on some systems.
find_package(Threads REQUIRED)
target_link_libraries(multisqlite PUBLIC Threads::Threads)

# Test sync points (core/test_points.h) are compiled in only for builds with
# tests, so release builds of the engine carry no hooks.
if(MULTISQLITE_TEST_POINTS)
  target_compile_definitions(multisqlite PUBLIC MULTISQLITE_TEST_POINTS=1)
endif()

multisqlite_configure_target(multisqlite)
