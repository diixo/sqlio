#include "storage/rowid.h"

#include "core/status.h"

namespace sqlite_mt {
namespace {

constexpr std::uint64_t kSignBit = std::uint64_t{1} << 63;
constexpr Status kWrongSize(StatusCode::kCorrupt, "row id key is not 8 bytes");
constexpr Status kNoMoreRowids(StatusCode::kLimitExceeded, "no row id left in this table");

}  // namespace

std::string encode_rowid(std::int64_t rowid) {
  const std::uint64_t u = static_cast<std::uint64_t>(rowid) ^ kSignBit;
  std::string key(8, '\0');
  for (int i = 0; i < 8; ++i) {
    key[static_cast<std::size_t>(i)] = static_cast<char>((u >> (8 * (7 - i))) & 0xFF);
  }
  return key;
}

Result<std::int64_t> decode_rowid(std::string_view key) {
  if (key.size() != 8) return kWrongSize;
  std::uint64_t u = 0;
  for (const char c : key) u = (u << 8) | static_cast<unsigned char>(c);
  u ^= kSignBit;
  // Converting a value above INT64_MAX is implementation-defined before
  // C++20, so map it explicitly.
  constexpr auto kMax = static_cast<std::uint64_t>(INT64_MAX);
  return u <= kMax ? static_cast<std::int64_t>(u) : -static_cast<std::int64_t>(~u) - 1;
}

Result<std::int64_t> RowidCounter::allocate() noexcept {
  std::uint64_t current = next_.load(std::memory_order_relaxed);
  for (;;) {
    if (current >= kExhausted) return kNoMoreRowids;
    if (next_.compare_exchange_weak(current, current + 1, std::memory_order_relaxed)) {
      return static_cast<std::int64_t>(current);  // current <= INT64_MAX
    }
  }
}

void RowidCounter::advance_past(std::int64_t rowid) noexcept {
  if (rowid < 0) return;
  const std::uint64_t wanted = static_cast<std::uint64_t>(rowid) + 1;  // at most kExhausted
  std::uint64_t current = next_.load(std::memory_order_relaxed);
  while (current < wanted &&
         !next_.compare_exchange_weak(current, wanted, std::memory_order_relaxed)) {
  }
}

std::int64_t RowidCounter::next_value() const noexcept {
  const std::uint64_t current = next_.load(std::memory_order_relaxed);
  return current >= kExhausted ? INT64_MAX : static_cast<std::int64_t>(current);
}

}  // namespace sqlite_mt
