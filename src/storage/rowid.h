#ifndef SQLITE_MT_STORAGE_ROWID_H
#define SQLITE_MT_STORAGE_ROWID_H

#include "core/result.h"

#include <atomic>
#include <cstdint>
#include <string>
#include <string_view>

namespace sqlite_mt {

// Row ids as table keys: 8 bytes, big-endian, with the sign bit flipped, so
// that unsigned bytewise key order equals numeric order (negative < 0 <
// positive).
std::string encode_rowid(std::int64_t rowid);
Result<std::int64_t> decode_rowid(std::string_view key);  // kCorrupt unless 8 bytes

// Per-table row id counter (ADR-0001 "Row ids"). It hands out implicit row
// ids outside transaction validation, so concurrent inserts never conflict
// over allocation. Ids are never reused, also not after a rollback (gaps are
// fine). An explicit row id advances the counter past itself. The counter
// saturates: after INT64_MAX has been handed out or used explicitly,
// allocate() fails with kLimitExceeded instead of overflowing. Thread-safe,
// lock-free. (Persisted as a non-versioned record from M3.)
class RowidCounter {
 public:
  Result<std::int64_t> allocate() noexcept;
  void advance_past(std::int64_t rowid) noexcept;  // negative ids change nothing

  // The id allocate() would return next. Also INT64_MAX once exhausted, so
  // only allocate()'s kLimitExceeded tells exhaustion apart.
  std::int64_t next_value() const noexcept;

 private:
  static constexpr std::uint64_t kExhausted = std::uint64_t{1} << 63;  // INT64_MAX + 1
  std::atomic<std::uint64_t> next_{1};
};

}  // namespace sqlite_mt

#endif  // SQLITE_MT_STORAGE_ROWID_H
