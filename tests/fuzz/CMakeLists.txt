# libFuzzer targets (docs/testing/strategy.md, "Fuzzing"). Built only with
# SQLITE_MT_BUILD_FUZZERS=ON (presets "fuzz" and "msvc-fuzz"); the root
# CMakeLists.txt then instruments the library for coverage and ASan.

function(sqlite_mt_add_fuzzer name source)
  add_executable(${name} ${source})
  target_link_libraries(${name} PRIVATE sqlite_mt::sqlite_mt)
  target_include_directories(${name} PRIVATE "${PROJECT_SOURCE_DIR}/src")
  sqlite_mt_configure_target(${name})
  if(MSVC)
    target_compile_options(${name} PRIVATE /fsanitize=fuzzer)
  else()
    target_compile_options(${name} PRIVATE -fsanitize=fuzzer)
    target_link_options(${name} PRIVATE -fsanitize=fuzzer)
  endif()
endfunction()

sqlite_mt_add_fuzzer(byte_reader_fuzz byte_reader_fuzz.cpp)
sqlite_mt_add_fuzzer(sqlite_record_fuzz sqlite_record_fuzz.cpp)
sqlite_mt_add_fuzzer(pager_fuzz pager_fuzz.cpp)
sqlite_mt_add_fuzzer(btree_fuzz btree_fuzz.cpp)
sqlite_mt_add_fuzzer(sql_value_fuzz sql_value_fuzz.cpp)
target_link_libraries(sql_value_fuzz PRIVATE sqlite3_oracle)  # the oracle (ADR-0007)
sqlite_mt_add_fuzzer(sql_parse_fuzz sql_parse_fuzz.cpp)
target_link_libraries(sql_parse_fuzz PRIVATE sqlite3_oracle)  # the oracle (ADR-0007)
target_include_directories(sql_parse_fuzz PRIVATE "${PROJECT_SOURCE_DIR}/tests")  # support/sqlite_verdict.h
sqlite_mt_add_fuzzer(sql_exec_fuzz sql_exec_fuzz.cpp)  # SQL executed through api::Session (M4-14b)
target_sources(sql_exec_fuzz PRIVATE "${PROJECT_SOURCE_DIR}/tests/conformance/sql_generator.cpp")
target_include_directories(sql_exec_fuzz PRIVATE "${PROJECT_SOURCE_DIR}/tests")
