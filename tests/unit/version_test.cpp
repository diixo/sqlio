// Smoke test for the build skeleton (roadmap M1-1): the library links, its
// version matches the CMake project version, and the strict C++17 guard is
// active in test code too.

#include "sqlite_mt/version.h"

#include <gtest/gtest.h>

#include <string>

namespace {

TEST(VersionTest, StringMatchesProjectVersion) {
  EXPECT_STREQ(sqlite_mt::version_string(), EXPECTED_VERSION_STRING);
}

TEST(VersionTest, NumbersMatchString) {
  const sqlite_mt::Version v = sqlite_mt::version();
  const std::string joined = std::to_string(v.major) + "." +
                             std::to_string(v.minor) + "." +
                             std::to_string(v.patch);
  EXPECT_EQ(joined, sqlite_mt::version_string());
}

TEST(BuildConfigTest, CompiledAsExactlyCxx17) {
  EXPECT_EQ(SQLITE_MT_CPLUSPLUS, 201703L);
}

}  // namespace
