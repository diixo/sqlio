#include "format/database_header.h"

#include "format/sqlite_codec.h"
#include "vfs/vfs.h"

#include <cstring>

namespace sqlite_mt {
namespace sqlite_format {
namespace {

constexpr char kMagic[16] = {'S', 'Q', 'L', 'i', 't', 'e', ' ', 'f',
                             'o', 'r', 'm', 'a', 't', ' ', '3', '\0'};

constexpr Status kNotSqlite(StatusCode::kIncompatibleFormat, "not a SQLite 3 database");
constexpr Status kNewerFormat(StatusCode::kIncompatibleFormat,
                              "database file format version is newer than supported");
constexpr Status kBadPageSize(StatusCode::kCorrupt, "invalid page size in database header");
constexpr Status kBadFractions(StatusCode::kCorrupt, "invalid payload fractions in database header");
constexpr Status kBadReserved(StatusCode::kCorrupt, "reserved bytes leave too few usable bytes");
constexpr Status kNewerSchema(StatusCode::kIncompatibleFormat,
                              "schema format newer than supported");

std::uint32_t be32(const std::uint8_t* p) { return static_cast<std::uint32_t>(get_be(p, 4)); }

}  // namespace

Result<DatabaseHeader> parse_header(const std::uint8_t* bytes) {
  if (std::memcmp(bytes, kMagic, sizeof kMagic) != 0) return kNotSqlite;
  DatabaseHeader h;
  const std::uint32_t raw_page_size = static_cast<std::uint32_t>(get_be(bytes + 16, 2));
  h.page_size = raw_page_size == 1 ? kMaxPageSize : raw_page_size;
  if (h.page_size < kMinPageSize || h.page_size > kMaxPageSize ||
      (h.page_size & (h.page_size - 1)) != 0) {
    return kBadPageSize;
  }
  h.write_version = bytes[18];
  h.read_version = bytes[19];
  if (h.read_version > 2) return kNewerFormat;
  h.reserved_bytes = bytes[20];
  if (bytes[21] != 64 || bytes[22] != 32 || bytes[23] != 32) return kBadFractions;
  if (h.usable_size() < 480) return kBadReserved;  // SQLite's minimum usable size
  h.change_counter = be32(bytes + 24);
  h.page_count = be32(bytes + 28);
  h.freelist_trunk = be32(bytes + 32);
  h.freelist_count = be32(bytes + 36);
  h.schema_cookie = be32(bytes + 40);
  h.schema_format = be32(bytes + 44);
  h.default_cache_size = be32(bytes + 48);
  h.largest_root_page = be32(bytes + 52);
  // SQLite uses only the low two bits (sqlite3InitOne); 0 means UTF-8.
  h.text_encoding = be32(bytes + 56) & 3;
  if (h.text_encoding == 0) h.text_encoding = 1;
  // SQLite keeps only the low byte (sqlite3InitOne: (u8)meta[...]).
  if ((h.schema_format & 0xFF) > 4) return kNewerSchema;  // SQLite: "unsupported file format"
  h.user_version = be32(bytes + 60);
  h.incremental_vacuum = be32(bytes + 64);
  h.application_id = be32(bytes + 68);
  h.version_valid_for = be32(bytes + 92);
  h.sqlite_version = be32(bytes + 96);
  return h;
}

std::array<std::uint8_t, kHeaderSize> encode_header(const DatabaseHeader& h) {
  std::array<std::uint8_t, kHeaderSize> bytes{};
  std::memcpy(bytes.data(), kMagic, sizeof kMagic);
  put_be(h.page_size == kMaxPageSize ? 1 : h.page_size, 2, bytes.data() + 16);
  bytes[18] = h.write_version;
  bytes[19] = h.read_version;
  bytes[20] = h.reserved_bytes;
  bytes[21] = 64;
  bytes[22] = 32;
  bytes[23] = 32;
  const auto put32 = [&bytes](std::size_t offset, std::uint32_t value) {
    put_be(value, 4, bytes.data() + offset);
  };
  put32(24, h.change_counter);
  put32(28, h.page_count);
  put32(32, h.freelist_trunk);
  put32(36, h.freelist_count);
  put32(40, h.schema_cookie);
  put32(44, h.schema_format);
  put32(48, h.default_cache_size);
  put32(52, h.largest_root_page);
  put32(56, h.text_encoding);
  put32(60, h.user_version);
  put32(64, h.incremental_vacuum);
  put32(68, h.application_id);
  put32(92, h.version_valid_for);
  put32(96, h.sqlite_version);
  return bytes;
}

DatabaseHeader new_database_header(std::uint32_t page_size, std::uint32_t sqlite_version) {
  DatabaseHeader h;
  h.page_size = page_size;
  h.write_version = 2;
  h.read_version = 2;
  h.change_counter = 1;
  h.page_count = 1;
  h.schema_format = 4;
  h.text_encoding = 1;
  h.version_valid_for = 1;
  h.sqlite_version = sqlite_version;
  return h;
}

Writability classify(const DatabaseHeader& h) {
  const auto no = [](const char* reason) { return Writability{false, reason}; };
  if (h.write_version > 2) return no("file format write version above 2");
  if (h.reserved_bytes != 0) return no("reserved bytes per page");
  if (h.text_encoding == 2 || h.text_encoding == 3) return no("UTF-16 text encoding");
  if (h.largest_root_page != 0) return no("auto-vacuum");
  if (h.incremental_vacuum != 0) return no("incremental vacuum");
  if (h.schema_format > 0xFF) return no("schema format with bytes above its low byte");
  // 1-4 are readable and, for rowid tables and plain indexes, writable
  // (spec §2). 0 on a database with content is read as format 1, as SQLite
  // does; above 4 is refused by parse_header. Only the low byte counts, as
  // in SQLite (effective_schema_format).
  return Writability{};
}

std::uint32_t lock_byte_page(std::uint32_t page_size) noexcept {
  return static_cast<std::uint32_t>(kPendingByte / page_size) + 1;
}

}  // namespace sqlite_format
}  // namespace sqlite_mt
