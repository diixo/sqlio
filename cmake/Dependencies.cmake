# Third-party dependencies, pinned by version and archive hash.
# Every entry here must also be listed in docs/dependencies.md (NFR-DEP-01).

include(FetchContent)

# Extract archives with the current time as file timestamps (CMake 3.24+
# policy). The DOWNLOAD_EXTRACT_TIMESTAMP option would need 3.24, and older
# CMake would misparse it as part of URL_HASH.
if(POLICY CMP0135)
  cmake_policy(SET CMP0135 NEW)
endif()

FetchContent_Declare(googletest
  URL https://github.com/google/googletest/archive/refs/tags/v1.17.0.tar.gz
  URL_HASH SHA256=65fab701d9829d38cb77c14acdc431d2108bfdbf8979e40eb8ae567edf10b27c)

# Use the same MSVC runtime library as our targets; build only GoogleTest
# itself (no gmock, no install rules).
set(gtest_force_shared_crt ON CACHE BOOL "" FORCE)
set(INSTALL_GTEST OFF CACHE BOOL "" FORCE)
set(BUILD_GMOCK OFF CACHE BOOL "" FORCE)

FetchContent_MakeAvailable(googletest)

include(GoogleTest)

include(SqliteOracle)
