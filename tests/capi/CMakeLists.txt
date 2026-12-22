# The C ABI from C (ADR-0010 "Verification"; roadmap M4-10): the header
# compiles as C99, a C program calls every function through the shared
# library, and the shared library exports exactly the sqlite_mt_* functions.

add_executable(sqlite_mt_c_api_test c_api_test.c)
target_link_libraries(sqlite_mt_c_api_test PRIVATE sqlite_mt_shared)
set_target_properties(sqlite_mt_c_api_test PROPERTIES
  C_STANDARD 99
  C_STANDARD_REQUIRED ON
  C_EXTENSIONS OFF
  RUNTIME_OUTPUT_DIRECTORY "${PROJECT_BINARY_DIR}/bin"
  # Compiled as C, linked by the C++ driver: the library inside is C++, and
  # sanitizer builds need the C++ parts of their runtimes (UBSan's).
  LINKER_LANGUAGE CXX)
if(MSVC)
  target_compile_options(sqlite_mt_c_api_test PRIVATE /W4 /utf-8)
  if(SQLITE_MT_WARNINGS_AS_ERRORS)
    target_compile_options(sqlite_mt_c_api_test PRIVATE /WX)
  endif()
else()
  target_compile_options(sqlite_mt_c_api_test PRIVATE -Wall -Wextra -Wpedantic)
  if(SQLITE_MT_WARNINGS_AS_ERRORS)
    target_compile_options(sqlite_mt_c_api_test PRIVATE -Werror)
  endif()
endif()

add_test(NAME CApi.FromC COMMAND sqlite_mt_c_api_test "${CMAKE_CURRENT_BINARY_DIR}")
set_tests_properties(CApi.FromC PROPERTIES TIMEOUT 60)

# The tool that lists a shared library's exports.
if(MSVC)
  get_filename_component(sqlite_mt_linker_dir "${CMAKE_LINKER}" DIRECTORY)
  find_program(SQLITE_MT_DUMPBIN dumpbin HINTS "${sqlite_mt_linker_dir}")
  set(sqlite_mt_export_tool "-DDUMPBIN=${SQLITE_MT_DUMPBIN}")
else()
  set(sqlite_mt_export_tool "-DNM=${CMAKE_NM}")
endif()
add_test(NAME CApi.ExportsOnlyTheCApi
  COMMAND "${CMAKE_COMMAND}" "-DLIBRARY=$<TARGET_FILE:sqlite_mt_shared>" ${sqlite_mt_export_tool}
          "-DHEADER=${PROJECT_SOURCE_DIR}/include/sqlite_mt/sqlite_mt.h"
          -P "${PROJECT_SOURCE_DIR}/cmake/CheckExports.cmake")
set_tests_properties(CApi.ExportsOnlyTheCApi PROPERTIES TIMEOUT 60)

# The C++ facade (FR-API-02), tested through the shared library only, so it
# can use nothing but the C API.
add_executable(sqlite_mt_cxx_facade_test cxx_facade_test.cpp)
target_link_libraries(sqlite_mt_cxx_facade_test PRIVATE sqlite_mt_shared GTest::gtest_main)
set_target_properties(sqlite_mt_cxx_facade_test PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${PROJECT_BINARY_DIR}/bin")
sqlite_mt_configure_target(sqlite_mt_cxx_facade_test)
gtest_discover_tests(sqlite_mt_cxx_facade_test
  DISCOVERY_TIMEOUT 30
  PROPERTIES TIMEOUT 120)

# The facade as an application sees it: C++20, no SQLITE_MT_BUILDING, all
# warnings as errors (when the build treats them so).
add_executable(sqlite_mt_cxx20_consumer cxx20_consumer.cpp)
target_link_libraries(sqlite_mt_cxx20_consumer PRIVATE sqlite_mt_shared)
set_target_properties(sqlite_mt_cxx20_consumer PROPERTIES
  CXX_STANDARD 20
  CXX_STANDARD_REQUIRED ON
  CXX_EXTENSIONS OFF
  RUNTIME_OUTPUT_DIRECTORY "${PROJECT_BINARY_DIR}/bin")
if(MSVC)
  target_compile_options(sqlite_mt_cxx20_consumer PRIVATE /W4 /permissive- /Zc:__cplusplus /utf-8)
  if(SQLITE_MT_WARNINGS_AS_ERRORS)
    target_compile_options(sqlite_mt_cxx20_consumer PRIVATE /WX)
  endif()
else()
  target_compile_options(sqlite_mt_cxx20_consumer PRIVATE -Wall -Wextra -Wpedantic)
  if(SQLITE_MT_WARNINGS_AS_ERRORS)
    target_compile_options(sqlite_mt_cxx20_consumer PRIVATE -Werror)
  endif()
endif()
add_test(NAME CApi.CxxFacadeAsCxx20 COMMAND sqlite_mt_cxx20_consumer)
set_tests_properties(CApi.CxxFacadeAsCxx20 PROPERTIES TIMEOUT 60)
