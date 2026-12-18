// Smoke test for the build skeleton (roadmap M1-1): the library links, its
// version matches the CMake project version, and the strict C++17 guard is
// active in test code too.

#include "multisqlite/version.h"

#include <gtest/gtest.h>

#include <string>

namespace {

TEST(VersionTest, StringMatchesProjectVersion) {
  EXPECT_STREQ(multisqlite::version_string(), EXPECTED_VERSION_STRING);
}

TEST(VersionTest, NumbersMatchString) {
  const multisqlite::Version v = multisqlite::version();
  const std::string joined = std::to_string(v.major) + "." +
                             std::to_string(v.minor) + "." +
                             std::to_string(v.patch);
  EXPECT_EQ(joined, multisqlite::version_string());
}

TEST(BuildConfigTest, CompiledAsExactlyCxx17) {
  EXPECT_EQ(MULTISQLITE_CPLUSPLUS, 201703L);
}

}  // namespace
