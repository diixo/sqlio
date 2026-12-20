#ifndef SQLITE_MT_FORMAT_DATABASE_HEADER_H
#define SQLITE_MT_FORMAT_DATABASE_HEADER_H

// The 100-byte database header of SQLite format 3 (roadmap M3-6;
// docs/file_format/spec.md §2, §8, §9).

#include "core/result.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <string>

namespace sqlite_mt {
namespace sqlite_format {

inline constexpr std::size_t kHeaderSize = 100;
inline constexpr std::uint32_t kDefaultPageSize = 4096;
inline constexpr std::uint32_t kMinPageSize = 512;
inline constexpr std::uint32_t kMaxPageSize = 65536;

struct DatabaseHeader {
  std::uint32_t page_size = kDefaultPageSize;
  std::uint8_t write_version = 2;
  std::uint8_t read_version = 2;
  std::uint8_t reserved_bytes = 0;
  std::uint32_t change_counter = 0;
  std::uint32_t page_count = 0;  // the header field (valid or not, see below)
  std::uint32_t freelist_trunk = 0;
  std::uint32_t freelist_count = 0;
  std::uint32_t schema_cookie = 0;
  std::uint32_t schema_format = 4;
  std::uint32_t default_cache_size = 0;
  std::uint32_t largest_root_page = 0;  // non-zero: auto-vacuum
  std::uint32_t text_encoding = 1;      // 1 UTF-8, 2 UTF-16le, 3 UTF-16be (as read)
  std::uint32_t user_version = 0;
  std::uint32_t incremental_vacuum = 0;
  std::uint32_t application_id = 0;
  std::uint32_t version_valid_for = 0;
  std::uint32_t sqlite_version = 0;

  // The usable bytes of each page.
  std::uint32_t usable_size() const noexcept { return page_size - reserved_bytes; }
  // Whether the page count field can be trusted (SQLite's rule: non-zero
  // and written by the same transaction as the change counter).
  bool page_count_valid() const noexcept {
    return page_count != 0 && change_counter == version_valid_for;
  }
};

// Parses the first kHeaderSize bytes of a database file. INCOMPATIBLE_FORMAT
// if it is not a SQLite 3 database sqlite-mt can read (wrong magic, a read
// version above 2, a schema format above 4); CORRUPT for an invalid page
// size, payload fractions other than 64/32/32, or a reserved-bytes count
// that leaves fewer than 480 usable bytes. The text encoding is read as
// SQLite reads it: the low two bits, 0 meaning UTF-8.
Result<DatabaseHeader> parse_header(const std::uint8_t* bytes);

// The header bytes for `header` (the inverse of parse_header).
std::array<std::uint8_t, kHeaderSize> encode_header(const DatabaseHeader& header);

// The header of a new, empty database written by sqlite-mt (spec §2): page
// size `page_size`, WAL mode, schema format 4, UTF-8, one page,
// `sqlite_version` as the writer version.
DatabaseHeader new_database_header(std::uint32_t page_size, std::uint32_t sqlite_version);

// Whether sqlite-mt may write a database with this header (spec §8), and if
// not, the feature that stops it, named for the UNSUPPORTED error.
struct Writability {
  bool writable = true;
  std::string reason;  // empty when writable
};
Writability classify(const DatabaseHeader& header);

// The schema format as SQLite uses it: the field's low byte, 0 read as 1
// (sqlite3InitOne).
inline std::uint32_t effective_schema_format(const DatabaseHeader& header) {
  const std::uint32_t low = header.schema_format & 0xFF;
  return low == 0 ? 1 : low;
}

// The page that holds SQLite's lock bytes (byte 2^30); SQLite never stores
// anything in it, and neither may sqlite-mt (spec §11).
std::uint32_t lock_byte_page(std::uint32_t page_size) noexcept;

}  // namespace sqlite_format
}  // namespace sqlite_mt

#endif  // SQLITE_MT_FORMAT_DATABASE_HEADER_H
