// SQLite's WAL format (roadmap M3-9; spec §10.1; FR-FMT-03): the header,
// frame headers and checksums are checked against a WAL written by the
// pinned SQLite.

#include "format/wal_format.h"

#include "format/sqlite_codec.h"
#include "support/sqlite_oracle.h"

#include <gtest/gtest.h>

#include <cstdint>
#include <string>
#include <vector>

namespace sqlite_mt {
namespace {

using namespace sqlite_format;

TEST(WalFormatTest, ChecksumFollowsSqlitesDefinition) {
  // Two words per step: s1 += w0 + s2; s2 += w1 + s1.
  const std::uint8_t data[16] = {0, 0, 0, 1, 0, 0, 0, 2, 0, 0, 0, 3, 0, 0, 0, 4};
  const WalChecksum big = wal_checksum(true, data, 16);
  // Step 1: s1 = 1, s2 = 2 + 1 = 3. Step 2: s1 = 1 + 3 + 3 = 7, s2 = 3 + 4 + 7 = 14.
  EXPECT_EQ(big.s1, 7u);
  EXPECT_EQ(big.s2, 14u);
  // Little-endian words: 0x01000000 and so on.
  const WalChecksum little = wal_checksum(false, data, 8);
  EXPECT_EQ(little.s1, 0x01000000u);
  EXPECT_EQ(little.s2, 0x02000000u + 0x01000000u);
  // Continuing a checksum equals checksumming the whole at once.
  EXPECT_EQ(wal_checksum(true, data + 8, 8, wal_checksum(true, data, 8)), big);
  // Sums wrap.
  const std::uint8_t ones[8] = {0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF};
  const WalChecksum wrapped = wal_checksum(true, ones, 8, WalChecksum{1, 0});
  EXPECT_EQ(wrapped.s1, 0u);
  EXPECT_EQ(wrapped.s2, 0xFFFFFFFFu);
}

TEST(WalFormatTest, HeaderRoundTrips) {
  for (const bool big : {false, true}) {
    WalHeader h;
    h.big_endian_checksum = big;
    h.page_size = 65536;
    h.checkpoint_sequence = 7;
    h.salt1 = 0x01020304;
    h.salt2 = 0xA0B0C0D0;
    const auto bytes = encode_wal_header(h);
    EXPECT_EQ(get_be(bytes.data(), 4), kWalMagic | (big ? 1u : 0u));
    EXPECT_EQ(get_be(bytes.data() + 8, 4), 65536u);  // stored in full
    bool ok = false;
    const WalHeader back = decode_wal_header(bytes.data(), &ok);
    EXPECT_TRUE(ok);
    EXPECT_EQ(back.big_endian_checksum, big);
    EXPECT_EQ(back.version, kWalVersion);
    EXPECT_EQ(back.page_size, 65536u);
    EXPECT_EQ(back.checkpoint_sequence, 7u);
    EXPECT_EQ(back.salt1, h.salt1);
    EXPECT_EQ(back.salt2, h.salt2);
    auto damaged = bytes;
    damaged[17] ^= 1;  // a salt bit
    decode_wal_header(damaged.data(), &ok);
    EXPECT_FALSE(ok);
    damaged = bytes;
    damaged[3] ^= 0x10;  // not a WAL magic
    decode_wal_header(damaged.data(), &ok);
    EXPECT_FALSE(ok);
  }
}

// A WAL SQLite wrote (WAL mode, no checkpoint): our encoder reproduces its
// header checksum and every frame header, checksum chain included.
TEST(WalFormatTest, ReproducesTheWalSqliteWrites) {
  test_support::TempDir dir;
  const std::string path = dir.file("sqlite.db");
  test_support::OracleDb db(path);
  db.exec("PRAGMA page_size=1024; PRAGMA journal_mode=WAL; PRAGMA wal_autocheckpoint=0;"
          "CREATE TABLE t(a INTEGER PRIMARY KEY, b);"
          "WITH RECURSIVE n(i) AS (SELECT 1 UNION ALL SELECT i + 1 FROM n WHERE i < 200)"
          " INSERT INTO t SELECT i, printf('%0100d', i) FROM n;"
          "UPDATE t SET b = 'x' WHERE a % 3 = 0; DELETE FROM t WHERE a > 150;");
  const std::vector<unsigned char> wal = test_support::read_file(path + "-wal");  // while open
  ASSERT_GE(wal.size(), kWalHeaderSize);
  bool ok = false;
  const WalHeader header = decode_wal_header(wal.data(), &ok);
  ASSERT_TRUE(ok);
  EXPECT_EQ(header.version, kWalVersion);
  ASSERT_EQ(header.page_size, 1024u);
  EXPECT_EQ(header.big_endian_checksum, host_is_big_endian());  // SQLite uses the native order
  const auto again = encode_wal_header(header);
  EXPECT_TRUE(std::equal(again.begin(), again.end(), wal.begin()));

  const std::size_t frame_size = kWalFrameHeaderSize + header.page_size;
  const std::size_t frames = (wal.size() - kWalHeaderSize) / frame_size;
  ASSERT_GE(frames, 10u);
  WalChecksum chain = header.checksum;
  std::size_t commits = 0;
  for (std::size_t i = 0; i < frames; ++i) {
    const unsigned char* frame = wal.data() + kWalHeaderSize + i * frame_size;
    const std::uint32_t page = static_cast<std::uint32_t>(get_be(frame, 4));
    const std::uint32_t commit = static_cast<std::uint32_t>(get_be(frame + 4, 4));
    if (commit != 0) ++commits;
    WalChecksum next;
    const auto ours = encode_frame_header(page, commit, header, frame + kWalFrameHeaderSize, header.page_size,
                                          chain, &next);
    ASSERT_TRUE(std::equal(ours.begin(), ours.end(), frame)) << "frame " << i + 1;
    chain = next;
  }
  EXPECT_GE(commits, 3u);
}

}  // namespace
}  // namespace sqlite_mt
