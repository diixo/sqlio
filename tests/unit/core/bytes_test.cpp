// Bounded byte codec (roadmap M1-4; FR-DUR-05, INV-10, NFR-SEC-01).
// Every read of untrusted bytes is checked against the remaining input; a
// failed read or write changes nothing.

#include "core/bytes.h"

#include <gtest/gtest.h>

#include <array>
#include <cstdint>
#include <limits>
#include <random>
#include <vector>

namespace multisqlite {
namespace {

using Bytes = std::vector<std::uint8_t>;

ByteReader reader_of(const Bytes& b) { return ByteReader(b.data(), b.size()); }

// --- ByteView ---------------------------------------------------------------

TEST(ByteViewTest, DefaultIsEmpty) {
  const ByteView v;
  EXPECT_TRUE(v.empty());
  EXPECT_EQ(v.size(), 0u);
}

TEST(ByteViewTest, RefersToGivenBytes) {
  const Bytes b{1, 2, 3};
  const ByteView v(b.data(), b.size());
  EXPECT_EQ(v.data(), b.data());
  EXPECT_EQ(v.size(), 3u);
  EXPECT_EQ(v[2], 3);
}

// --- Fixed-width little-endian reads ----------------------------------------

TEST(ByteReaderTest, EmptyInputFailsWithoutMoving) {
  ByteReader r(nullptr, 0);
  EXPECT_EQ(r.remaining(), 0u);
  EXPECT_EQ(r.read_u8().status().code(), StatusCode::kCorrupt);
  EXPECT_EQ(r.read_u64_le().status().code(), StatusCode::kCorrupt);
  EXPECT_EQ(r.position(), 0u);
}

TEST(ByteReaderTest, DecodesLittleEndian) {
  const Bytes b{0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08,
                0xAA, 0xBB, 0xCC, 0xDD, 0xEE};
  ByteReader r = reader_of(b);
  EXPECT_EQ(r.read_u64_le().value(), 0x0807060504030201u);
  EXPECT_EQ(r.read_u16_le().value(), 0xBBAAu);
  EXPECT_EQ(r.read_u8().value(), 0xCCu);
  EXPECT_EQ(r.remaining(), 2u);
  EXPECT_EQ(r.position(), 11u);
}

TEST(ByteReaderTest, DecodesU32AndExtremes) {
  const Bytes b{0x78, 0x56, 0x34, 0x12, 0xFF, 0xFF, 0xFF, 0xFF,
                0xFF, 0xFF, 0xFF, 0xFF};
  ByteReader r = reader_of(b);
  EXPECT_EQ(r.read_u32_le().value(), 0x12345678u);
  EXPECT_EQ(r.read_u64_le().value(), std::numeric_limits<std::uint64_t>::max());
}

TEST(ByteReaderTest, ExactFitSucceedsThenNextReadFails) {
  const Bytes b{1, 0, 0, 0};
  ByteReader r = reader_of(b);
  EXPECT_EQ(r.read_u32_le().value(), 1u);
  EXPECT_EQ(r.remaining(), 0u);
  EXPECT_EQ(r.read_u8().status().code(), StatusCode::kCorrupt);
  EXPECT_EQ(r.position(), 4u);
}

TEST(ByteReaderTest, OneByteShortFailsAndKeepsPosition) {
  const Bytes b{1, 2, 3};
  ByteReader r = reader_of(b);
  EXPECT_EQ(r.read_u32_le().status().code(), StatusCode::kCorrupt);
  EXPECT_EQ(r.position(), 0u);
  EXPECT_EQ(r.read_u16_le().value(), 0x0201u);
  EXPECT_EQ(r.read_u16_le().status().code(), StatusCode::kCorrupt);
  EXPECT_EQ(r.read_u8().value(), 3u);
  const Bytes seven(7, 0);
  ByteReader r7 = reader_of(seven);
  EXPECT_EQ(r7.read_u64_le().status().code(), StatusCode::kCorrupt);
  EXPECT_EQ(r7.position(), 0u);
}

// --- Byte ranges ------------------------------------------------------------

TEST(ByteReaderTest, ReadBytesWithinBounds) {
  const Bytes b{10, 20, 30, 40};
  ByteReader r = reader_of(b);
  const ByteView none = r.read_bytes(0).value();
  EXPECT_TRUE(none.empty());
  const ByteView two = r.read_bytes(2).value();
  ASSERT_EQ(two.size(), 2u);
  EXPECT_EQ(two.data(), b.data());
  const ByteView rest = r.read_bytes(2).value();
  EXPECT_EQ(rest[1], 40);
  EXPECT_EQ(r.remaining(), 0u);
}

TEST(ByteReaderTest, ReadBytesPastEndFailsWithoutOverflow) {
  const Bytes b{10, 20, 30, 40};
  ByteReader r = reader_of(b);
  ASSERT_TRUE(r.skip(1).ok());
  EXPECT_EQ(r.read_bytes(4).status().code(), StatusCode::kCorrupt);
  // A huge length from a corrupt file must not wrap around position + n.
  EXPECT_EQ(r.read_bytes(std::numeric_limits<std::size_t>::max()).status().code(),
            StatusCode::kCorrupt);
  EXPECT_EQ(r.skip(std::numeric_limits<std::size_t>::max()).code(), StatusCode::kCorrupt);
  EXPECT_EQ(r.position(), 1u);
  EXPECT_TRUE(r.skip(3).ok());
  EXPECT_EQ(r.remaining(), 0u);
}

// --- Varints (unsigned LEB128, canonical, at most 10 bytes) -----------------

struct VarintCase {
  std::uint64_t value;
  Bytes encoding;
};

const std::array<VarintCase, 8>& varint_cases() {
  static const std::array<VarintCase, 8> cases{{
      {0, {0x00}},
      {1, {0x01}},
      {127, {0x7F}},
      {128, {0x80, 0x01}},
      {300, {0xAC, 0x02}},
      {16383, {0xFF, 0x7F}},
      {16384, {0x80, 0x80, 0x01}},
      {std::numeric_limits<std::uint64_t>::max(),
       {0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0x01}},
  }};
  return cases;
}

TEST(VarintTest, DecodesKnownEncodings) {
  for (const VarintCase& c : varint_cases()) {
    ByteReader r = reader_of(c.encoding);
    const Result<std::uint64_t> v = r.read_varint();
    ASSERT_TRUE(v.ok()) << c.value;
    EXPECT_EQ(v.value(), c.value);
    EXPECT_EQ(r.remaining(), 0u) << c.value;
    EXPECT_EQ(varint_size(c.value), c.encoding.size()) << c.value;
  }
  EXPECT_EQ(kMaxVarintSize, 10u);
}

TEST(VarintTest, EncodesKnownEncodings) {
  for (const VarintCase& c : varint_cases()) {
    std::array<std::uint8_t, kMaxVarintSize> buffer{};
    ByteWriter w(buffer.data(), buffer.size());
    ASSERT_TRUE(w.write_varint(c.value).ok()) << c.value;
    EXPECT_EQ(Bytes(buffer.begin(), buffer.begin() + static_cast<std::ptrdiff_t>(w.position())),
              c.encoding)
        << c.value;
  }
}

TEST(VarintTest, TruncatedInputFailsAndKeepsPosition) {
  const Bytes b{0x80, 0x80};
  ByteReader r = reader_of(b);
  EXPECT_EQ(r.read_varint().status().code(), StatusCode::kCorrupt);
  EXPECT_EQ(r.position(), 0u);
  ByteReader empty(nullptr, 0);
  EXPECT_EQ(empty.read_varint().status().code(), StatusCode::kCorrupt);
}

TEST(VarintTest, ValuesAbove64BitsAreRejected) {
  // Tenth byte may only contribute bit 63.
  const Bytes too_big{0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0x02};
  ByteReader r = reader_of(too_big);
  EXPECT_EQ(r.read_varint().status().code(), StatusCode::kCorrupt);
  EXPECT_EQ(r.position(), 0u);

  // Continuation past the tenth byte.
  const Bytes too_long{0x80, 0x80, 0x80, 0x80, 0x80, 0x80, 0x80, 0x80, 0x80, 0x80, 0x01};
  ByteReader r2 = reader_of(too_long);
  EXPECT_EQ(r2.read_varint().status().code(), StatusCode::kCorrupt);
  EXPECT_EQ(r2.position(), 0u);
}

TEST(VarintTest, NonCanonicalEncodingsAreRejected) {
  // Each value has exactly one valid encoding, so checksums and comparisons
  // of encoded records are stable.
  for (const Bytes& b : {Bytes{0x80, 0x00}, Bytes{0x81, 0x80, 0x00},
                         Bytes{0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0x00}}) {
    ByteReader r = reader_of(b);
    EXPECT_EQ(r.read_varint().status().code(), StatusCode::kCorrupt);
    EXPECT_EQ(r.position(), 0u);
  }
}

TEST(VarintTest, ZigZagMapsSignedValues) {
  EXPECT_EQ(zigzag_encode(0), 0u);
  EXPECT_EQ(zigzag_encode(-1), 1u);
  EXPECT_EQ(zigzag_encode(1), 2u);
  EXPECT_EQ(zigzag_encode(-2), 3u);
  EXPECT_EQ(zigzag_encode(std::numeric_limits<std::int64_t>::max()),
            std::numeric_limits<std::uint64_t>::max() - 1);
  EXPECT_EQ(zigzag_encode(std::numeric_limits<std::int64_t>::min()),
            std::numeric_limits<std::uint64_t>::max());
  for (std::int64_t v : {std::int64_t{0}, std::int64_t{-1}, std::int64_t{42},
                         std::numeric_limits<std::int64_t>::min(),
                         std::numeric_limits<std::int64_t>::max()}) {
    EXPECT_EQ(zigzag_decode(zigzag_encode(v)), v);
  }
}

TEST(VarintTest, SignedVarintRoundTrip) {
  std::array<std::uint8_t, 2 * kMaxVarintSize> buffer{};
  ByteWriter w(buffer.data(), buffer.size());
  ASSERT_TRUE(w.write_signed_varint(-5).ok());
  ASSERT_TRUE(w.write_signed_varint(std::numeric_limits<std::int64_t>::min()).ok());
  ByteReader r(buffer.data(), w.position());
  EXPECT_EQ(r.read_signed_varint().value(), -5);
  EXPECT_EQ(r.read_signed_varint().value(), std::numeric_limits<std::int64_t>::min());
  EXPECT_EQ(r.remaining(), 0u);
}

// --- Writer -----------------------------------------------------------------

TEST(ByteWriterTest, WritesLittleEndian) {
  std::array<std::uint8_t, 15> buffer{};
  ByteWriter w(buffer.data(), buffer.size());
  ASSERT_TRUE(w.write_u8(0xAB).ok());
  ASSERT_TRUE(w.write_u16_le(0x0201).ok());
  ASSERT_TRUE(w.write_u32_le(0x06050403).ok());
  ASSERT_TRUE(w.write_u64_le(0x0E0D0C0B0A090807).ok());
  EXPECT_EQ(w.position(), 15u);
  EXPECT_EQ(w.remaining(), 0u);
  const Bytes expected{0xAB, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07,
                       0x08, 0x09, 0x0A, 0x0B, 0x0C, 0x0D, 0x0E};
  EXPECT_EQ(Bytes(buffer.begin(), buffer.end()), expected);
}

TEST(ByteWriterTest, OverflowFailsAndWritesNothing) {
  std::array<std::uint8_t, 3> buffer{0x11, 0x22, 0x33};
  ByteWriter w(buffer.data(), buffer.size());
  EXPECT_EQ(w.write_u32_le(0xFFFFFFFF).code(), StatusCode::kLimitExceeded);
  EXPECT_EQ(w.position(), 0u);
  EXPECT_EQ(buffer[0], 0x11);
  ASSERT_TRUE(w.write_u16_le(0).ok());
  EXPECT_EQ(w.write_varint(128).code(), StatusCode::kLimitExceeded);  // needs 2 bytes
  EXPECT_EQ(buffer[2], 0x33);
  ASSERT_TRUE(w.write_varint(127).ok());  // exact fit
  EXPECT_EQ(w.remaining(), 0u);
  EXPECT_EQ(w.write_u8(0).code(), StatusCode::kLimitExceeded);
}

TEST(ByteWriterTest, WriteBytesChecksBoundsWithoutOverflow) {
  std::array<std::uint8_t, 4> buffer{};
  ByteWriter w(buffer.data(), buffer.size());
  const Bytes src{1, 2, 3};
  ASSERT_TRUE(w.write_bytes(ByteView(src.data(), src.size())).ok());
  EXPECT_EQ(w.write_bytes(ByteView(src.data(), src.size())).code(),
            StatusCode::kLimitExceeded);
  EXPECT_TRUE(w.write_bytes(ByteView()).ok());
  EXPECT_EQ(w.position(), 3u);
  EXPECT_EQ(buffer[2], 3);
  EXPECT_EQ(buffer[3], 0);
}

TEST(ByteWriterTest, ZeroCapacityWriterRejectsEverything) {
  ByteWriter w(nullptr, 0);
  EXPECT_EQ(w.write_u8(1).code(), StatusCode::kLimitExceeded);
  EXPECT_TRUE(w.write_bytes(ByteView()).ok());
  EXPECT_EQ(w.position(), 0u);
}

TEST(ByteWriterDeathTest, NullViewWithSizeAborts) {
  std::array<std::uint8_t, 8> buffer{};
  ByteWriter w(buffer.data(), buffer.size());
  EXPECT_DEATH((void)w.write_bytes(ByteView(nullptr, 5)), "ByteView over null data");
}

TEST(ByteReaderDeathTest, NullDataWithSizeAborts) {
  EXPECT_DEATH((void)ByteReader(nullptr, 3), "ByteReader over null data");
}

// --- Round trip over random values (seeded, replayable) ---------------------

TEST(ByteCodecPropertyTest, RandomValuesRoundTrip) {
  constexpr std::uint64_t kSeed = 0x5EED0001;
  std::mt19937_64 rng(kSeed);
  for (int i = 0; i < 10000; ++i) {
    // Vary the magnitude so every varint length is exercised.
    const unsigned shift = static_cast<unsigned>(rng() % 64);
    const std::uint64_t u = rng() >> shift;
    const std::int64_t s = static_cast<std::int64_t>(rng() >> shift) * ((i % 2) ? -1 : 1);
    const std::uint32_t u32 = static_cast<std::uint32_t>(rng());

    std::array<std::uint8_t, 2 * kMaxVarintSize + 4> buffer{};
    ByteWriter w(buffer.data(), buffer.size());
    ASSERT_TRUE(w.write_varint(u).ok());
    ASSERT_TRUE(w.write_signed_varint(s).ok());
    ASSERT_TRUE(w.write_u32_le(u32).ok());
    ASSERT_EQ(w.position(), varint_size(u) + varint_size(zigzag_encode(s)) + 4)
        << "seed " << kSeed << " iteration " << i;

    ByteReader r(buffer.data(), w.position());
    ASSERT_EQ(r.read_varint().value(), u) << "seed " << kSeed << " iteration " << i;
    ASSERT_EQ(r.read_signed_varint().value(), s) << "seed " << kSeed << " iteration " << i;
    ASSERT_EQ(r.read_u32_le().value(), u32) << "seed " << kSeed << " iteration " << i;
    ASSERT_EQ(r.remaining(), 0u);
  }
}

}  // namespace
}  // namespace multisqlite
