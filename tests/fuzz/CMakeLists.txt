# libFuzzer targets (docs/testing/strategy.md, "Fuzzing"). Built only with
# SQLIO_BUILD_FUZZERS=ON (presets "fuzz" and "msvc-fuzz"); the root
# CMakeLists.txt then instruments the library for coverage and ASan.

function(sqlio_add_fuzzer name source)
  add_executable(${name} ${source})
  target_link_libraries(${name} PRIVATE sqlio::sqlio)
  target_include_directories(${name} PRIVATE "${PROJECT_SOURCE_DIR}/src")
  sqlio_configure_target(${name})
  if(MSVC)
    target_compile_options(${name} PRIVATE /fsanitize=fuzzer)
  else()
    target_compile_options(${name} PRIVATE -fsanitize=fuzzer)
    target_link_options(${name} PRIVATE -fsanitize=fuzzer)
  endif()
endfunction()

sqlio_add_fuzzer(byte_reader_fuzz byte_reader_fuzz.cpp)
sqlio_add_fuzzer(sqlite_record_fuzz sqlite_record_fuzz.cpp)
sqlio_add_fuzzer(pager_fuzz pager_fuzz.cpp)
sqlio_add_fuzzer(btree_fuzz btree_fuzz.cpp)
sqlio_add_fuzzer(sql_value_fuzz sql_value_fuzz.cpp)
target_link_libraries(sql_value_fuzz PRIVATE sqlite3_oracle)  # the oracle (ADR-0007)
sqlio_add_fuzzer(sql_parse_fuzz sql_parse_fuzz.cpp)
target_link_libraries(sql_parse_fuzz PRIVATE sqlite3_oracle)  # the oracle (ADR-0007)
target_include_directories(sql_parse_fuzz PRIVATE "${PROJECT_SOURCE_DIR}/tests")  # support/sqlite_verdict.h
sqlio_add_fuzzer(sql_exec_fuzz sql_exec_fuzz.cpp)  # SQL executed through api::Session (M4-14b)
target_sources(sql_exec_fuzz PRIVATE "${PROJECT_SOURCE_DIR}/tests/conformance/sql_generator.cpp")
target_include_directories(sql_exec_fuzz PRIVATE "${PROJECT_SOURCE_DIR}/tests")
