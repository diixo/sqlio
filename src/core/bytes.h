#ifndef MULTISQLITE_CORE_BYTES_H
#define MULTISQLITE_CORE_BYTES_H

#include "core/check.h"
#include "core/result.h"
#include "core/status.h"

#include <cstddef>
#include <cstdint>

namespace multisqlite {

// Non-owning view of bytes (std::span is C++20). The bytes must outlive it.
class ByteView {
 public:
  constexpr ByteView() noexcept = default;
  constexpr ByteView(const std::uint8_t* data, std::size_t size) noexcept
      : data_(data), size_(size) {}

  constexpr const std::uint8_t* data() const noexcept { return data_; }
  constexpr std::size_t size() const noexcept { return size_; }
  constexpr bool empty() const noexcept { return size_ == 0; }

  // Checked: an index outside the view aborts instead of reading past it.
  std::uint8_t operator[](std::size_t i) const noexcept {
    MULTISQLITE_CHECK(i < size_, "ByteView index out of range");
    return data_[i];
  }

 private:
  const std::uint8_t* data_ = nullptr;
  std::size_t size_ = 0;
};

// Varints are unsigned LEB128: 7 bits per byte, least significant group
// first, high bit set on every byte except the last. A 64-bit value takes at
// most 10 bytes. Only the canonical (shortest) encoding is accepted.
inline constexpr std::size_t kMaxVarintSize = 10;

constexpr std::size_t varint_size(std::uint64_t value) noexcept {
  std::size_t n = 1;
  while (value >= 0x80) {
    value >>= 7;
    ++n;
  }
  return n;
}

// ZigZag maps signed to unsigned so that small magnitudes of either sign
// encode as short varints: 0, -1, 1, -2, ... -> 0, 1, 2, 3, ...
// Written without signed shifts or narrowing casts whose results are
// implementation-defined before C++20.
constexpr std::uint64_t zigzag_encode(std::int64_t value) noexcept {
  const auto u = static_cast<std::uint64_t>(value);
  return (u << 1) ^ (std::uint64_t{0} - (u >> 63));
}

constexpr std::int64_t zigzag_decode(std::uint64_t value) noexcept {
  const std::uint64_t u = (value >> 1) ^ (std::uint64_t{0} - (value & 1));
  constexpr auto kMax = static_cast<std::uint64_t>(INT64_MAX);
  return u <= kMax ? static_cast<std::int64_t>(u)
                   : -static_cast<std::int64_t>(~u) - 1;
}

// Reads fixed-width little-endian integers, varints and byte ranges from
// untrusted input (FR-DUR-05, INV-10). Every read checks the remaining length
// first; a failed read returns kCorrupt and leaves the position unchanged.
class ByteReader {
 public:
  ByteReader(const std::uint8_t* data, std::size_t size) noexcept
      : data_(data), size_(size) {
    MULTISQLITE_CHECK(data != nullptr || size == 0, "ByteReader over null data");
  }
  explicit ByteReader(ByteView view) noexcept : ByteReader(view.data(), view.size()) {}

  std::size_t position() const noexcept { return pos_; }
  std::size_t remaining() const noexcept { return size_ - pos_; }

  Result<std::uint8_t> read_u8();
  Result<std::uint16_t> read_u16_le();
  Result<std::uint32_t> read_u32_le();
  Result<std::uint64_t> read_u64_le();
  Result<std::uint64_t> read_varint();
  Result<std::int64_t> read_signed_varint();  // ZigZag varint

  // A view of the next `n` bytes inside the input; no copy.
  Result<ByteView> read_bytes(std::size_t n);
  Status skip(std::size_t n);

 private:
  std::uint64_t load_le(std::size_t width) const noexcept;

  const std::uint8_t* data_;
  std::size_t size_;
  std::size_t pos_ = 0;
};

// Writes into a fixed-capacity buffer. A write that does not fit returns
// kLimitExceeded and writes nothing.
class ByteWriter {
 public:
  ByteWriter(std::uint8_t* data, std::size_t capacity) noexcept
      : data_(data), capacity_(capacity) {
    MULTISQLITE_CHECK(data != nullptr || capacity == 0, "ByteWriter over null buffer");
  }

  std::size_t position() const noexcept { return pos_; }
  std::size_t remaining() const noexcept { return capacity_ - pos_; }

  Status write_u8(std::uint8_t value) noexcept;
  Status write_u16_le(std::uint16_t value) noexcept;
  Status write_u32_le(std::uint32_t value) noexcept;
  Status write_u64_le(std::uint64_t value) noexcept;
  Status write_varint(std::uint64_t value) noexcept;
  Status write_signed_varint(std::int64_t value) noexcept;  // ZigZag varint
  Status write_bytes(ByteView bytes) noexcept;

 private:
  Status store_le(std::uint64_t value, std::size_t width) noexcept;

  std::uint8_t* data_;
  std::size_t capacity_;
  std::size_t pos_ = 0;
};

}  // namespace multisqlite

#endif  // MULTISQLITE_CORE_BYTES_H
