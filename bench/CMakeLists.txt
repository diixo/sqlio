# sqlite_mt_bench (roadmap M4.5-1): workloads on sqlite-mt and SQLite 3.55.0
# (the pinned oracle, ADR-0007) with the same settings. Built with the tests;
# published numbers come from Release builds on one machine (docs/benchmarks).
add_executable(sqlite_mt_bench bench_main.cpp)
target_link_libraries(sqlite_mt_bench PRIVATE sqlite_mt::sqlite_mt sqlite3_oracle)
target_include_directories(sqlite_mt_bench PRIVATE "${PROJECT_SOURCE_DIR}/include")
sqlite_mt_configure_target(sqlite_mt_bench)
# A short run keeps the tool working; its numbers mean nothing.
add_test(NAME Bench.Smoke COMMAND sqlite_mt_bench --scale 0.002 --repetitions 1
         --dir "${CMAKE_CURRENT_BINARY_DIR}/bench-smoke")
set_tests_properties(Bench.Smoke PROPERTIES TIMEOUT 300 LABELS bench
  ENVIRONMENT "TSAN_OPTIONS=halt_on_error=1 second_deadlock_stack=1 suppressions=${CMAKE_CURRENT_SOURCE_DIR}/tsan-sqlite.supp")
