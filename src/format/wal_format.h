#ifndef SQLITE_MT_FORMAT_WAL_FORMAT_H
#define SQLITE_MT_FORMAT_WAL_FORMAT_H

// SQLite's WAL file format (roadmap M3-9; docs/file_format/spec.md §10.1):
// the 32-byte WAL header, 24-byte frame headers and SQLite's cumulative
// checksum (walChecksumBytes). Pure functions over bytes; storage/wal.h
// does the I/O.

#include <array>
#include <cstddef>
#include <cstdint>

namespace sqlite_mt {
namespace sqlite_format {

inline constexpr std::size_t kWalHeaderSize = 32;
inline constexpr std::size_t kWalFrameHeaderSize = 24;
inline constexpr std::uint32_t kWalMagic = 0x377f0682;  // low bit: checksum byte order
inline constexpr std::uint32_t kWalVersion = 3007000;

// The running checksum: two 32-bit sums.
struct WalChecksum {
  std::uint32_t s1 = 0;
  std::uint32_t s2 = 0;
  friend bool operator==(const WalChecksum& a, const WalChecksum& b) noexcept {
    return a.s1 == b.s1 && a.s2 == b.s2;
  }
};

// SQLite's walChecksumBytes: continues `in` over `size` bytes (a positive
// multiple of 8), reading 32-bit words big-endian if `big_endian`, else
// little-endian: s1 += w0 + s2; s2 += w1 + s1, wrapping.
WalChecksum wal_checksum(bool big_endian, const std::uint8_t* data, std::size_t size,
                         WalChecksum in = WalChecksum()) noexcept;

// Whether this machine is big-endian. sqlite-mt writes the magic whose low
// bit matches it, as SQLite does, so checksums use the native byte order.
bool host_is_big_endian() noexcept;

struct WalHeader {
  bool big_endian_checksum = false;  // the magic's low bit
  std::uint32_t version = kWalVersion;
  std::uint32_t page_size = 0;       // stored in full: 65536 as 65536
  std::uint32_t checkpoint_sequence = 0;
  std::uint32_t salt1 = 0;
  std::uint32_t salt2 = 0;
  WalChecksum checksum;              // over the first 24 bytes
};

// The header bytes; the checksum is computed (header.checksum is ignored).
std::array<std::uint8_t, kWalHeaderSize> encode_wal_header(const WalHeader& header) noexcept;

// The header's fields as stored, and whether the stored checksum matches
// the first 24 bytes (`checksum_ok`). Nothing is validated beyond that;
// recovery (M3-10) applies SQLite's rules for what counts.
WalHeader decode_wal_header(const std::uint8_t* bytes, bool* checksum_ok) noexcept;

// A frame header for `page` (page_size bytes): page number, database size
// in pages for a commit frame (0 otherwise), the WAL's salts, and the
// checksum continued from `previous` over the header's first 8 bytes and
// the page; `*next` receives that checksum, which the next frame continues.
std::array<std::uint8_t, kWalFrameHeaderSize> encode_frame_header(
    std::uint32_t page_number, std::uint32_t commit_size, const WalHeader& wal,
    const std::uint8_t* page, std::size_t page_size, WalChecksum previous, WalChecksum* next) noexcept;

}  // namespace sqlite_format
}  // namespace sqlite_mt

#endif  // SQLITE_MT_FORMAT_WAL_FORMAT_H
