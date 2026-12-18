// CRC32C (Castagnoli) checksums (roadmap M1-4; FR-DUR-05).
// Reference values: RFC 3720, appendix B.4, and the common "123456789" check.

#include "core/crc32c.h"

#include <gtest/gtest.h>

#include <array>
#include <cstdint>
#include <cstring>
#include <numeric>

namespace multisqlite {
namespace {

std::uint32_t crc_of(const char* text) {
  return crc32c(reinterpret_cast<const std::uint8_t*>(text), std::strlen(text));
}

TEST(Crc32cTest, StandardCheckValue) { EXPECT_EQ(crc_of("123456789"), 0xE3069283u); }

TEST(Crc32cTest, EmptyInputIsZero) {
  EXPECT_EQ(crc32c(nullptr, 0), 0u);
  EXPECT_EQ(crc32c_extend(0x12345678u, nullptr, 0), 0x12345678u);
}

TEST(Crc32cTest, Rfc3720Vectors) {
  std::array<std::uint8_t, 32> data{};

  data.fill(0x00);
  EXPECT_EQ(crc32c(data.data(), data.size()), 0x8A9136AAu);

  data.fill(0xFF);
  EXPECT_EQ(crc32c(data.data(), data.size()), 0x62A8AB43u);

  std::iota(data.begin(), data.end(), std::uint8_t{0});  // 00 01 .. 1F
  EXPECT_EQ(crc32c(data.data(), data.size()), 0x46DD794Eu);

  for (std::size_t i = 0; i < data.size(); ++i) {
    data[i] = static_cast<std::uint8_t>(31 - i);  // 1F 1E .. 00
  }
  EXPECT_EQ(crc32c(data.data(), data.size()), 0x113FDB5Cu);
}

TEST(Crc32cTest, ExtendOverChunksEqualsWholeInput) {
  std::array<std::uint8_t, 1000> data{};
  for (std::size_t i = 0; i < data.size(); ++i) {
    data[i] = static_cast<std::uint8_t>(i * 31 + 7);
  }
  const std::uint32_t whole = crc32c(data.data(), data.size());
  for (std::size_t split : {std::size_t{0}, std::size_t{1}, std::size_t{7},
                            std::size_t{500}, std::size_t{999}, std::size_t{1000}}) {
    std::uint32_t crc = crc32c(data.data(), split);
    crc = crc32c_extend(crc, data.data() + split, data.size() - split);
    EXPECT_EQ(crc, whole) << "split at " << split;
  }
}

TEST(Crc32cTest, DetectsSingleBitFlips) {
  std::array<std::uint8_t, 64> data{};
  const std::uint32_t original = crc32c(data.data(), data.size());
  for (std::size_t bit = 0; bit < data.size() * 8; ++bit) {
    data[bit / 8] ^= static_cast<std::uint8_t>(1u << (bit % 8));
    EXPECT_NE(crc32c(data.data(), data.size()), original) << "bit " << bit;
    data[bit / 8] ^= static_cast<std::uint8_t>(1u << (bit % 8));
  }
}

}  // namespace
}  // namespace multisqlite
