add_executable(multisqlite_unit_tests
  version_test.cpp
  core/status_test.cpp
  core/result_test.cpp
  core/limits_test.cpp
  core/bytes_test.cpp
  core/crc32c_test.cpp
  core/latch_test.cpp
  storage/ordered_table_test.cpp
  property/ordered_table_property_test.cpp
  vfs/memory_vfs_test.cpp
  support/interleaving_test.cpp
  core/test_points_test.cpp
  storage/versioned_table_test.cpp
  transaction/snapshot_registry_test.cpp)

target_link_libraries(multisqlite_unit_tests PRIVATE
  multisqlite::multisqlite
  GTest::gtest_main)

# Unit tests exercise internal headers under src/ as well as the public API.
target_include_directories(multisqlite_unit_tests PRIVATE
  "${PROJECT_SOURCE_DIR}/src"
  "${PROJECT_SOURCE_DIR}/tests")  # tests/support/

target_compile_definitions(multisqlite_unit_tests PRIVATE
  EXPECTED_VERSION_STRING="${PROJECT_VERSION}")

multisqlite_configure_target(multisqlite_unit_tests)

# A hanging test must fail, not stall CI: every test gets a time limit.
gtest_discover_tests(multisqlite_unit_tests
  DISCOVERY_TIMEOUT 30
  PROPERTIES TIMEOUT 120)
