#include "format/wal_format.h"

#include "format/sqlite_codec.h"

#include <cstring>

namespace sqlite_mt {
namespace sqlite_format {
namespace {

std::uint32_t word(bool big_endian, const std::uint8_t* p) noexcept {
  if (big_endian) {
    return (std::uint32_t{p[0]} << 24) | (std::uint32_t{p[1]} << 16) | (std::uint32_t{p[2]} << 8) | p[3];
  }
  return (std::uint32_t{p[3]} << 24) | (std::uint32_t{p[2]} << 16) | (std::uint32_t{p[1]} << 8) | p[0];
}

}  // namespace

WalChecksum wal_checksum(bool big_endian, const std::uint8_t* data, std::size_t size,
                         WalChecksum in) noexcept {
  std::uint32_t s1 = in.s1;
  std::uint32_t s2 = in.s2;
  for (std::size_t i = 0; i + 8 <= size; i += 8) {
    s1 += word(big_endian, data + i) + s2;
    s2 += word(big_endian, data + i + 4) + s1;
  }
  return WalChecksum{s1, s2};
}

bool host_is_big_endian() noexcept {
  const std::uint32_t one = 1;
  std::uint8_t first = 0;
  std::memcpy(&first, &one, 1);
  return first == 0;
}

std::array<std::uint8_t, kWalHeaderSize> encode_wal_header(const WalHeader& header) noexcept {
  std::array<std::uint8_t, kWalHeaderSize> bytes{};
  put_be(kWalMagic | (header.big_endian_checksum ? 1u : 0u), 4, bytes.data());
  put_be(header.version, 4, bytes.data() + 4);
  put_be(header.page_size, 4, bytes.data() + 8);
  put_be(header.checkpoint_sequence, 4, bytes.data() + 12);
  put_be(header.salt1, 4, bytes.data() + 16);
  put_be(header.salt2, 4, bytes.data() + 20);
  const WalChecksum sum = wal_checksum(header.big_endian_checksum, bytes.data(), 24);
  put_be(sum.s1, 4, bytes.data() + 24);
  put_be(sum.s2, 4, bytes.data() + 28);
  return bytes;
}

WalHeader decode_wal_header(const std::uint8_t* bytes, bool* checksum_ok) noexcept {
  WalHeader header;
  const std::uint32_t magic = static_cast<std::uint32_t>(get_be(bytes, 4));
  header.big_endian_checksum = (magic & 1u) != 0;
  header.version = static_cast<std::uint32_t>(get_be(bytes + 4, 4));
  header.page_size = static_cast<std::uint32_t>(get_be(bytes + 8, 4));
  header.checkpoint_sequence = static_cast<std::uint32_t>(get_be(bytes + 12, 4));
  header.salt1 = static_cast<std::uint32_t>(get_be(bytes + 16, 4));
  header.salt2 = static_cast<std::uint32_t>(get_be(bytes + 20, 4));
  header.checksum.s1 = static_cast<std::uint32_t>(get_be(bytes + 24, 4));
  header.checksum.s2 = static_cast<std::uint32_t>(get_be(bytes + 28, 4));
  if (checksum_ok != nullptr) {
    *checksum_ok = (magic & ~1u) == kWalMagic &&
                   wal_checksum(header.big_endian_checksum, bytes, 24) == header.checksum;
  }
  return header;
}

std::array<std::uint8_t, kWalFrameHeaderSize> encode_frame_header(
    std::uint32_t page_number, std::uint32_t commit_size, const WalHeader& wal,
    const std::uint8_t* page, std::size_t page_size, WalChecksum previous, WalChecksum* next) noexcept {
  std::array<std::uint8_t, kWalFrameHeaderSize> bytes{};
  put_be(page_number, 4, bytes.data());
  put_be(commit_size, 4, bytes.data() + 4);
  put_be(wal.salt1, 4, bytes.data() + 8);
  put_be(wal.salt2, 4, bytes.data() + 12);
  WalChecksum sum = wal_checksum(wal.big_endian_checksum, bytes.data(), 8, previous);
  sum = wal_checksum(wal.big_endian_checksum, page, page_size, sum);
  put_be(sum.s1, 4, bytes.data() + 16);
  put_be(sum.s2, 4, bytes.data() + 20);
  if (next != nullptr) *next = sum;
  return bytes;
}

}  // namespace sqlite_format
}  // namespace sqlite_mt
