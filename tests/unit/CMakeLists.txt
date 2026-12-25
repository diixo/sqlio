add_executable(sqlio_unit_tests
  version_test.cpp
  catalog/catalog_test.cpp
  schema/index_schema_test.cpp
  schema/table_schema_test.cpp
  core/status_test.cpp
  core/result_test.cpp
  core/limits_test.cpp
  core/bytes_test.cpp
  core/crc32c_test.cpp
  core/latch_test.cpp
  storage/ordered_table_test.cpp
  property/ordered_table_property_test.cpp
  vfs/memory_vfs_test.cpp
  vfs/os_vfs_test.cpp
  support/interleaving_test.cpp
  core/test_points_test.cpp
  storage/versioned_table_test.cpp
  transaction/snapshot_registry_test.cpp
  transaction/transaction_manager_test.cpp
  transaction/scan_validation_test.cpp
  transaction/insert_uniqueness_test.cpp
  transaction/concurrency_proof_test.cpp
  transaction/garbage_collection_test.cpp
  transaction/cursor_test.cpp
  transaction/database_test.cpp
  transaction/ddl_test.cpp
  transaction/exclusive_test.cpp
  transaction/connection_test.cpp
  scheduler/thread_pool_test.cpp
  core/metrics_test.cpp
  transaction/metrics_test.cpp
  oracle/sqlite_oracle_test.cpp
  format/sqlite_codec_test.cpp
  format/compare_test.cpp
  api/database_registry_test.cpp
  api/memory_registry_test.cpp
  api/session_test.cpp
  api/sql_concurrency_proof_test.cpp
  api/subset_test.cpp
  capi/capi_test.cpp
  capi/decltype_test.cpp
  capi/functions_test.cpp
  capi/parameters_test.cpp
  capi/open_target_test.cpp
  capi/result_codes_test.cpp
  capi/shared_memory_test.cpp
  exec/executor_test.cpp
  sql/binder_test.cpp
  sql/functions_test.cpp
  sql/lexer_test.cpp
  sql/number_test.cpp
  sql/parser_test.cpp
  sql/value_test.cpp
  format/wal_format_test.cpp
  storage/pager_test.cpp
  storage/wal_test.cpp
  storage/recovery_test.cpp
  storage/checkpoint_test.cpp
  storage/storage_failure_test.cpp
  storage/durable_table_test.cpp
  storage/btree_test.cpp
  storage/btree_write_test.cpp
  storage/index_write_test.cpp
  property/history_checker_test.cpp)

target_link_libraries(sqlio_unit_tests PRIVATE
  sqlio::sqlio
  GTest::gtest_main
  sqlite3_oracle)

# Unit tests exercise internal headers under src/ as well as the public API.
target_include_directories(sqlio_unit_tests PRIVATE
  "${PROJECT_SOURCE_DIR}/src"
  "${PROJECT_SOURCE_DIR}/tests")  # tests/support/

target_compile_definitions(sqlio_unit_tests PRIVATE
  EXPECTED_VERSION_STRING="${PROJECT_VERSION}"
  SQLIO_SQLITE_AMALGAMATION="${sqlite3_amalgamation_SOURCE_DIR}/sqlite3.c")

sqlio_configure_target(sqlio_unit_tests)

# A hanging test must fail, not stall CI: every test gets a time limit.
gtest_discover_tests(sqlio_unit_tests
  DISCOVERY_TIMEOUT 30
  PROPERTIES TIMEOUT 120)
