# libFuzzer targets (docs/testing/strategy.md, "Fuzzing"). Built only with
# MULTISQLITE_BUILD_FUZZERS=ON (presets "fuzz" and "msvc-fuzz"); the root
# CMakeLists.txt then instruments the library for coverage and ASan.

function(multisqlite_add_fuzzer name source)
  add_executable(${name} ${source})
  target_link_libraries(${name} PRIVATE multisqlite::multisqlite)
  target_include_directories(${name} PRIVATE "${PROJECT_SOURCE_DIR}/src")
  multisqlite_configure_target(${name})
  if(MSVC)
    target_compile_options(${name} PRIVATE /fsanitize=fuzzer)
  else()
    target_compile_options(${name} PRIVATE -fsanitize=fuzzer)
    target_link_options(${name} PRIVATE -fsanitize=fuzzer)
  endif()
endfunction()

multisqlite_add_fuzzer(byte_reader_fuzz byte_reader_fuzz.cpp)
