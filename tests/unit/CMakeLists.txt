add_executable(multisqlite_unit_tests
  version_test.cpp)

target_link_libraries(multisqlite_unit_tests PRIVATE
  multisqlite::multisqlite
  GTest::gtest_main)

target_compile_definitions(multisqlite_unit_tests PRIVATE
  EXPECTED_VERSION_STRING="${PROJECT_VERSION}")

multisqlite_configure_target(multisqlite_unit_tests)

gtest_discover_tests(multisqlite_unit_tests DISCOVERY_TIMEOUT 30)
