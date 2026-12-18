#include "core/bytes.h"

#include <cstring>

namespace multisqlite {
namespace {

constexpr Status kTruncated(StatusCode::kCorrupt, "unexpected end of data");
constexpr Status kVarintTooLarge(StatusCode::kCorrupt, "varint exceeds 64 bits");
constexpr Status kVarintNonCanonical(StatusCode::kCorrupt, "non-canonical varint");
constexpr Status kNoSpace(StatusCode::kLimitExceeded, "not enough space in buffer");

}  // namespace

// --- ByteReader -------------------------------------------------------------

std::uint64_t ByteReader::load_le(std::size_t width) const noexcept {
  std::uint64_t value = 0;
  for (std::size_t i = 0; i < width; ++i) {
    value |= static_cast<std::uint64_t>(data_[pos_ + i]) << (8 * i);
  }
  return value;
}

Result<std::uint8_t> ByteReader::read_u8() {
  if (remaining() < 1) return kTruncated;
  return data_[pos_++];
}

Result<std::uint16_t> ByteReader::read_u16_le() {
  if (remaining() < 2) return kTruncated;
  const auto v = static_cast<std::uint16_t>(load_le(2));
  pos_ += 2;
  return v;
}

Result<std::uint32_t> ByteReader::read_u32_le() {
  if (remaining() < 4) return kTruncated;
  const auto v = static_cast<std::uint32_t>(load_le(4));
  pos_ += 4;
  return v;
}

Result<std::uint64_t> ByteReader::read_u64_le() {
  if (remaining() < 8) return kTruncated;
  const std::uint64_t v = load_le(8);
  pos_ += 8;
  return v;
}

Result<std::uint64_t> ByteReader::read_varint() {
  std::uint64_t value = 0;
  for (std::size_t i = 0; i < kMaxVarintSize; ++i) {
    if (i >= remaining()) return kTruncated;
    const std::uint8_t byte = data_[pos_ + i];
    // The tenth byte may only carry bit 63, and must end the varint.
    if (i == kMaxVarintSize - 1 && byte > 0x01) return kVarintTooLarge;
    value |= static_cast<std::uint64_t>(byte & 0x7F) << (7 * i);
    if ((byte & 0x80) == 0) {
      // A zero final byte after other bytes means a shorter encoding exists.
      if (byte == 0 && i > 0) return kVarintNonCanonical;
      pos_ += i + 1;
      return value;
    }
  }
  return kVarintTooLarge;  // not reached: the tenth byte check returns first
}

Result<std::int64_t> ByteReader::read_signed_varint() {
  MULTISQLITE_ASSIGN_OR_RETURN(const std::uint64_t raw, read_varint());
  return zigzag_decode(raw);
}

Result<ByteView> ByteReader::read_bytes(std::size_t n) {
  if (n > remaining()) return kTruncated;  // no pos_ + n, which could wrap
  const ByteView view(data_ + pos_, n);
  pos_ += n;
  return view;
}

Status ByteReader::skip(std::size_t n) {
  if (n > remaining()) return kTruncated;
  pos_ += n;
  return Status::Ok();
}

// --- ByteWriter -------------------------------------------------------------

Status ByteWriter::store_le(std::uint64_t value, std::size_t width) noexcept {
  if (remaining() < width) return kNoSpace;
  for (std::size_t i = 0; i < width; ++i) {
    data_[pos_ + i] = static_cast<std::uint8_t>(value >> (8 * i));
  }
  pos_ += width;
  return Status::Ok();
}

Status ByteWriter::write_u8(std::uint8_t value) noexcept { return store_le(value, 1); }
Status ByteWriter::write_u16_le(std::uint16_t value) noexcept { return store_le(value, 2); }
Status ByteWriter::write_u32_le(std::uint32_t value) noexcept { return store_le(value, 4); }
Status ByteWriter::write_u64_le(std::uint64_t value) noexcept { return store_le(value, 8); }

Status ByteWriter::write_varint(std::uint64_t value) noexcept {
  if (remaining() < varint_size(value)) return kNoSpace;
  while (value >= 0x80) {
    data_[pos_++] = static_cast<std::uint8_t>((value & 0x7F) | 0x80);
    value >>= 7;
  }
  data_[pos_++] = static_cast<std::uint8_t>(value);
  return Status::Ok();
}

Status ByteWriter::write_signed_varint(std::int64_t value) noexcept {
  return write_varint(zigzag_encode(value));
}

Status ByteWriter::write_bytes(ByteView bytes) noexcept {
  MULTISQLITE_CHECK(bytes.data() != nullptr || bytes.empty(), "ByteView over null data");
  if (bytes.size() > remaining()) return kNoSpace;
  if (!bytes.empty()) {
    std::memcpy(data_ + pos_, bytes.data(), bytes.size());
    pos_ += bytes.size();
  }
  return Status::Ok();
}

}  // namespace multisqlite
