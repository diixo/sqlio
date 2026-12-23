#ifndef SQLITE_MT_FORMAT_SQLITE_CODEC_H
#define SQLITE_MT_FORMAT_SQLITE_CODEC_H

// Encodings of SQLite format 3 (roadmap M3-4; docs/file_format/spec.md
// sections 2-4): big-endian integers, SQLite varints, serial types and
// records. Everything that decodes bytes from a file checks bounds and
// returns kCorrupt instead of reading past the input (FR-DUR-05).

#include "core/result.h"

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace sqlite_mt {
namespace sqlite_format {

// --- Big-endian integers ---------------------------------------------------------

// The unsigned big-endian integer of `width` (1..8) bytes at `p`.
std::uint64_t get_be(const std::uint8_t* p, std::size_t width) noexcept;
// Writes the low `width` (1..8) bytes of `value` big-endian to `out`.
void put_be(std::uint64_t value, std::size_t width, std::uint8_t* out) noexcept;

// --- Varints (spec section 4) ----------------------------------------------------

// 1 to 9 bytes, big-endian groups of 7 bits with the high bit set on every
// byte but the last; a ninth byte contributes all 8 bits. Not the LEB128
// varint of core/bytes.h.
inline constexpr std::size_t kMaxVarintSize = 9;

std::size_t varint_size(std::uint64_t value) noexcept;
// Writes `value` to `out` (room for kMaxVarintSize bytes); returns the size.
std::size_t put_varint(std::uint64_t value, std::uint8_t* out) noexcept;

struct Varint {
  std::uint64_t value;
  std::size_t size;  // bytes read
};
// Reads a varint from the `available` bytes at `p`; kCorrupt if it would
// run past them.
Result<Varint> get_varint(const std::uint8_t* p, std::size_t available);

// --- Values and serial types (spec section 4) -----------------------------------

// One column value as stored in a record. `bytes` holds text (in the
// database encoding, UTF-8 for writable files) or a BLOB.
struct Value {
  enum class Type { kNull, kInteger, kReal, kText, kBlob };
  Type type = Type::kNull;
  std::int64_t integer = 0;
  double real = 0.0;
  std::string bytes;

  static Value null() { return Value{}; }
  static Value of_integer(std::int64_t v) { return Value{Type::kInteger, v, 0.0, {}}; }
  static Value of_real(double v) { return Value{Type::kReal, 0, v, {}}; }
  static Value of_text(std::string v) { return Value{Type::kText, 0, 0.0, std::move(v)}; }
  static Value of_blob(std::string v) { return Value{Type::kBlob, 0, 0.0, std::move(v)}; }
};

bool operator==(const Value& a, const Value& b) noexcept;
inline bool operator!=(const Value& a, const Value& b) noexcept { return !(a == b); }

// The serial type SQLite writes for `value`: the smallest integer type
// (8 and 9 for 0 and 1 when schema_format >= 4), 7 for reals, and NULL (0)
// for a NaN real, which SQLite stores as NULL.
std::uint64_t serial_type(const Value& value, std::uint32_t schema_format = 4) noexcept;

// Bytes the value of `serial_type` occupies (0 for the reserved types 10
// and 11, which SQLite reads as NULL); kCorrupt for lengths beyond `limit`
// (to bound allocation).
Result<std::size_t> serial_type_size(std::uint64_t serial_type,
                                     std::size_t limit = static_cast<std::size_t>(-1));

// --- Records (spec section 4) ----------------------------------------------------

// The record SQLite writes for `values`.
std::string encode_record(const std::vector<Value>& values, std::uint32_t schema_format = 4);

// SQLite's largest record header: 32768 columns of up to 3-byte types plus
// the size itself (sqlite3VdbeRecordCompare, OP_Column).
constexpr std::uint64_t kMaxRecordHeader = 98307;

// Decodes a whole record of `size` bytes; a real with NaN bits and the
// reserved types 10 and 11 read as NULL, and an empty record or a header
// size of 0 as no columns, as in SQLite. kCorrupt if the
// header size is impossible or above kMaxRecordHeader, the serial types do
// not end exactly at the header size, or the values do not end exactly at
// `size`.
Result<std::vector<Value>> decode_record(const std::uint8_t* data, std::size_t size);

// decode_record into `*values` (its memory reused). Every check runs, but a
// column `wanted` marks false (a column at or past wanted->size() counts as
// unwanted) is stored as NULL without its value being built (M4.5-6); with
// no `wanted`, every column is built. On failure `*values` is unspecified.
Status decode_record_into(const std::uint8_t* data, std::size_t size, std::vector<Value>* values,
                          const std::vector<bool>* wanted = nullptr);

// Text of a UTF-16 database (header byte 56 = 2 little-endian, 3 big-endian)
// as UTF-8, converted exactly as SQLite's default build converts it
// (sqlite3VdbeMemTranslate): an odd last byte is dropped, a surrogate code
// unit is combined with the next one whatever it is, and a surrogate at the
// end is written as it is. Never fails.
std::string utf16_to_utf8(std::string_view utf16, bool big_endian);

}  // namespace sqlite_format
}  // namespace sqlite_mt

#endif  // SQLITE_MT_FORMAT_SQLITE_CODEC_H
