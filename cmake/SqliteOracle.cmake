# SQLite 3 as the test oracle (ADR-0007), for the unit tests, the
# conformance toolset and the differential fuzz targets.
# Every entry here must also be listed in docs/dependencies.md (NFR-DEP-01).

include_guard(GLOBAL)
include(FetchContent)
if(POLICY CMP0135)
  cmake_policy(SET CMP0135 NEW)
endif()

# SQLite 3, as a test oracle only (ADR-0007, roadmap M3-3): tests create and
# check SQLite databases with the real library. It is never linked into the
# engine. The SHA256 below is enforced; the archive's SHA3-256 was checked
# once by hand against the value sqlite.org publishes
# (d1ae05ff834bde94ce8d795034d3727ea12fae09711b96703539ba580b824214).
# It is built without our warning flags and without sanitizer flags (the
# sanitizer presets set CMAKE_CXX_FLAGS only).
FetchContent_Declare(sqlite3_amalgamation
  URL https://www.sqlite.org/2026/sqlite-amalgamation-3550000.zip
  URL_HASH SHA256=c3408626159420e3096ff78825648787eb92e3e1250ecbae1ea096cfeb1fd782)
FetchContent_MakeAvailable(sqlite3_amalgamation)  # no CMakeLists: just unpacked

enable_language(C)
find_package(Threads REQUIRED)
add_library(sqlite3_oracle STATIC "${sqlite3_amalgamation_SOURCE_DIR}/sqlite3.c")
target_include_directories(sqlite3_oracle SYSTEM PUBLIC "${sqlite3_amalgamation_SOURCE_DIR}")
target_compile_definitions(sqlite3_oracle PRIVATE
  SQLITE_THREADSAFE=1
  SQLITE_DQS=0
  SQLITE_OMIT_LOAD_EXTENSION)
# A fuzz build instruments everything through add_compile_options; the
# oracle keeps none of that (its own flags come from SQLite's defines).
set_property(TARGET sqlite3_oracle PROPERTY COMPILE_OPTIONS "")
target_link_libraries(sqlite3_oracle PUBLIC Threads::Threads)
if(UNIX)
  target_link_libraries(sqlite3_oracle PUBLIC m)
endif()

# The engine must never link SQLite (ADR-0007, CON-04, NFR-DEP-01).
foreach(property LINK_LIBRARIES INTERFACE_LINK_LIBRARIES)
  get_target_property(engine_libraries sqlite_mt ${property})
  if(engine_libraries AND "sqlite3_oracle" IN_LIST engine_libraries)
    message(FATAL_ERROR "the engine library links the SQLite test oracle")
  endif()
endforeach()
file(GLOB_RECURSE engine_sources
  "${PROJECT_SOURCE_DIR}/src/*.h" "${PROJECT_SOURCE_DIR}/src/*.cpp"
  "${PROJECT_SOURCE_DIR}/include/*.h")
foreach(source IN LISTS engine_sources)
  file(STRINGS "${source}" sqlite_includes REGEX "#[ \t]*include[ \t]*[<\"]sqlite3\\.h[>\"]")
  if(sqlite_includes)
    message(FATAL_ERROR "${source} includes sqlite3.h; only tests may use SQLite")
  endif()
endforeach()
