#include "storage/journal.h"

#include "format/database_header.h"
#include "format/sqlite_codec.h"

#include <algorithm>
#include <cctype>
#include <cstring>
#include <filesystem>
#include <memory>
#include <optional>
#include <vector>

namespace sqlite_mt {
namespace {

constexpr Status kHotReadOnly(StatusCode::kUnsupported,
                              "a hot journal beside a database opened read-only cannot be rolled back");
constexpr Status kShortJournalRead(StatusCode::kIoError, "short read in the journal");

// The first sector size SQLite assumes before reading a header: 512, as
// setSectorSize gives with powersafe overwrite (SQLite's default).
constexpr std::uint64_t kInitialSectorSize = 512;
// A super-journal name must be shorter than this (SQLite: the VFS's
// mxPathname + 1: 1040 + 1 for win32, 512 + 1 for unix).
#ifdef _WIN32
constexpr std::uint32_t kMaxSuperName = 1041;
#else
constexpr std::uint32_t kMaxSuperName = 513;
#endif

std::uint32_t be32(const std::uint8_t* p) { return static_cast<std::uint32_t>(sqlite_format::get_be(p, 4)); }

bool power_of_two_in(std::uint32_t v, std::uint32_t low, std::uint32_t high) {
  return v >= low && v <= high && (v & (v - 1)) == 0;
}

bool is_hex(char c) { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F'); }

// SQLite's pagerIsSuperJrnlName: "...-mj" followed by 9 hex digits, the
// seventh of them a '9'.
bool is_super_journal_name(const std::string& name) {
  const std::size_t n = name.size();
  if (n < 12 || name.compare(n - 12, 3, "-mj") != 0 || name[n - 3] != '9') return false;
  for (std::size_t i = n - 9; i < n; ++i) {
    if (!is_hex(name[i])) return false;
  }
  return true;
}

Status read_exact(File& file, std::uint64_t offset, std::uint8_t* buffer, std::size_t size) {
  const Result<std::size_t> got = file.read_at(offset, buffer, size);
  if (!got.ok()) return got.status();
  return got.value() == size ? Status::Ok() : kShortJournalRead;
}

// SQLite's readSuperJournal: the super-journal name at the end of a
// journal (length, checksum, magic after it), or nothing if any check fails.
Result<std::optional<std::string>> super_journal_name(File& journal) {
  const Result<std::uint64_t> size = journal.size();
  if (!size.ok()) return size.status();
  const std::uint64_t n = size.value();
  if (n < 16) return std::optional<std::string>();
  std::uint8_t tail[16];
  const Status read = read_exact(journal, n - 16, tail, sizeof tail);
  if (!read.ok()) return read;
  const std::uint32_t length = be32(tail);
  const std::uint32_t checksum = be32(tail + 4);
  if (length == 0 || length >= kMaxSuperName || length > n - 16 ||
      std::memcmp(tail + 8, kJournalMagic, 8) != 0) {
    return std::optional<std::string>();
  }
  std::vector<std::uint8_t> bytes(length);
  const Status name_read = read_exact(journal, n - 16 - length, bytes.data(), length);
  if (!name_read.ok()) return name_read;
  // Older SQLite versions summed the bytes as signed chars; either sum may
  // match.
  std::uint32_t unsigned_sum = checksum;
  std::uint32_t signed_sum = checksum;
  for (const std::uint8_t b : bytes) {
    unsigned_sum -= b;
    signed_sum -= static_cast<std::uint32_t>(static_cast<std::int32_t>(static_cast<std::int8_t>(b)));
  }
  if (unsigned_sum != 0 && signed_sum != 0) return std::optional<std::string>();
  // The name ends at its first NUL, as SQLite reads it.
  const auto end = std::find(bytes.begin(), bytes.end(), std::uint8_t{0});
  std::string name(bytes.begin(), end);
  if (!is_super_journal_name(name)) return std::optional<std::string>();
  return std::optional<std::string>(std::move(name));
}

// SQLite's pager_truncate: the database file cut to `pages`, or extended
// by writing a zeroed last page when at least one whole page is missing.
Status set_database_size(File& db, std::uint32_t page_size, std::uint32_t pages) {
  const Result<std::uint64_t> current = db.size();
  if (!current.ok()) return current.status();
  const std::uint64_t wanted = std::uint64_t{page_size} * pages;
  if (current.value() > wanted) return db.truncate(wanted);
  if (current.value() + page_size <= wanted) {
    const std::vector<std::uint8_t> zeros(page_size, 0);
    return db.write_at(wanted - page_size, ByteView(zeros.data(), zeros.size()));
  }
  return Status::Ok();
}

// SQLite's pager_playback for a hot journal.
Status play_back(File& journal, File& db, std::uint32_t db_page_size) {
  const Result<std::uint64_t> size = journal.size();
  if (!size.ok()) return size.status();
  const std::uint64_t journal_size = size.value();
  std::uint64_t sector = kInitialSectorSize;
  std::uint32_t page_size = 0;
  std::uint32_t original_pages = 0;
  std::uint64_t offset = 0;
  bool first = true;
  std::vector<std::uint8_t> page;
  for (;;) {
    // The next header starts on a sector boundary.
    if (offset != 0) offset = ((offset - 1) / sector + 1) * sector;
    if (offset + sector > journal_size) return Status::Ok();
    std::uint8_t header[28];
    const Status read = read_exact(journal, offset, header, first ? 28 : 20);
    if (!read.ok()) return read;
    if (std::memcmp(header, kJournalMagic, 8) != 0) return Status::Ok();
    std::uint32_t records = be32(header + 8);
    const std::uint32_t nonce = be32(header + 12);
    const std::uint32_t header_pages = be32(header + 16);
    if (first) {
      const std::uint32_t header_sector = be32(header + 20);
      std::uint32_t header_page_size = be32(header + 24);
      if (header_page_size == 0) header_page_size = db_page_size;  // before SQLite 3.5.8
      if (!power_of_two_in(header_page_size, 512, 65536) || !power_of_two_in(header_sector, 32, 65536)) {
        return Status::Ok();  // nothing is restored
      }
      page_size = header_page_size;
      sector = header_sector;
      page.resize(page_size);
    }
    offset += sector;
    if (records == 0xFFFFFFFFu) {
      records = static_cast<std::uint32_t>((journal_size - sector) / (std::uint64_t{page_size} + 8));
    }
    if (first) {
      original_pages = header_pages;
      const Status sized = set_database_size(db, page_size, original_pages);
      if (!sized.ok()) return sized;
      first = false;
    }
    const std::uint32_t lock_page = sqlite_format::lock_byte_page(page_size);
    for (std::uint32_t r = 0; r < records; ++r) {
      std::uint8_t number_bytes[4];
      std::uint8_t checksum_bytes[4];
      const Result<std::size_t> got_number = journal.read_at(offset, number_bytes, 4);
      if (!got_number.ok()) return got_number.status();
      const Result<std::size_t> got_page = journal.read_at(offset + 4, page.data(), page_size);
      if (!got_page.ok()) return got_page.status();
      if (got_number.value() != 4 || got_page.value() != page_size) return Status::Ok();  // truncated
      const std::uint32_t number = be32(number_bytes);
      offset += std::uint64_t{page_size} + 8;
      // SQLite's order (pager_playback_one_page): page 0 or the lock-byte
      // page ends the playback; a page above the original size is skipped
      // unread; a wrong checksum ends the playback.
      if (number == 0 || number == lock_page) return Status::Ok();
      if (number > original_pages) continue;
      const Result<std::size_t> got_checksum = journal.read_at(offset - 4, checksum_bytes, 4);
      if (!got_checksum.ok()) return got_checksum.status();
      if (got_checksum.value() != 4) return Status::Ok();
      std::uint32_t sum = nonce;
      for (std::int64_t i = static_cast<std::int64_t>(page_size) - 200; i > 0; i -= 200) {
        sum += page[static_cast<std::size_t>(i)];
      }
      if (sum != be32(checksum_bytes)) return Status::Ok();
      const Status written = db.write_at(std::uint64_t{number - 1} * page_size, ByteView(page.data(), page_size));
      if (!written.ok()) return written;
    }
  }
}

// Whether two paths name the same file as SQLite compares them (its full
// pathnames): made absolute and normal, and without case on Windows.
bool same_path(const std::string& a, const std::string& b) {
  namespace fs = std::filesystem;
  std::error_code ignored;
  std::string x = fs::absolute(fs::path(a), ignored).lexically_normal().generic_string();
  std::string y = fs::absolute(fs::path(b), ignored).lexically_normal().generic_string();
#ifdef _WIN32
  std::transform(x.begin(), x.end(), x.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
  std::transform(y.begin(), y.end(), y.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
#endif
  return x == y;
}

// SQLite's pager_delsuper: the super-journal is deleted if it lists
// `journal_path` and no other journal it lists still exists and names it.
Status delete_super_journal(Vfs& vfs, const std::string& super, const std::string& journal_path) {
  std::vector<std::uint8_t> list;
  {
    Result<std::unique_ptr<File>> file = vfs.open(super, {false, true});
    if (!file.ok()) return file.status().code() == StatusCode::kNotFound ? Status::Ok() : file.status();
    const Result<std::uint64_t> size = file.value()->size();
    if (!size.ok()) return size.status();
    if (size.value() > (std::uint64_t{1} << 24)) return Status::Ok();  // not a list of journal names
    list.resize(static_cast<std::size_t>(size.value()));
    const Status read = read_exact(*file.value(), 0, list.data(), list.size());
    if (!read.ok()) return read;
  }
  bool listed = false;
  std::size_t start = 0;
  while (start < list.size()) {
    const auto end = std::find(list.begin() + static_cast<std::ptrdiff_t>(start), list.end(), std::uint8_t{0});
    const std::string name(list.begin() + static_cast<std::ptrdiff_t>(start), end);
    start = static_cast<std::size_t>(end - list.begin()) + 1;
    if (name.empty()) continue;
    if (same_path(name, journal_path)) {
      listed = true;
      continue;
    }
    const Result<bool> exists = vfs.exists(name);
    if (!exists.ok()) return exists.status();
    if (!exists.value()) continue;
    Result<std::unique_ptr<File>> other = vfs.open(name, {false, true});
    if (!other.ok()) return other.status();
    const Result<std::optional<std::string>> other_super = super_journal_name(*other.value());
    if (!other_super.ok()) return other_super.status();
    if (other_super.value() && *other_super.value() == super) return Status::Ok();  // still needed
  }
  if (!listed) return Status::Ok();
  return vfs.remove(super);
}

}  // namespace

Result<JournalOutcome> roll_back_hot_journal(Vfs& vfs, File& db, const std::string& db_path,
                                             std::uint32_t db_page_size, bool read_only) {
  const std::string journal_path = db_path + "-journal";
  const Result<bool> exists = vfs.exists(journal_path);
  if (!exists.ok()) return exists.status();
  if (!exists.value()) return JournalOutcome::kNone;
  const Result<std::uint64_t> db_size = db.size();
  if (!db_size.ok()) return db_size.status();
  if (db_size.value() == 0) {  // SQLite deletes a journal beside an empty database
    if (read_only) return JournalOutcome::kNone;
    const Status removed = vfs.remove(journal_path);
    if (!removed.ok()) return removed;
    const Status synced = vfs.sync_directory(journal_path);  // before the database is written
    if (!synced.ok()) return synced;
    return JournalOutcome::kDeleted;
  }
  std::optional<std::string> super;
  {
    Result<std::unique_ptr<File>> journal = vfs.open(journal_path, {false, read_only});
    if (!journal.ok()) return journal.status();
    std::uint8_t first = 0;
    const Result<std::size_t> got = journal.value()->read_at(0, &first, 1);
    if (!got.ok()) return got.status();
    if (got.value() == 0 || first == 0) return JournalOutcome::kNone;  // not hot
    if (read_only) return kHotReadOnly;
    const Result<std::optional<std::string>> name = super_journal_name(*journal.value());
    if (!name.ok()) return name.status();
    super = name.value();
    if (super) {
      const Result<bool> super_exists = vfs.exists(*super);
      if (!super_exists.ok()) return super_exists.status();
      if (!super_exists.value()) {  // stale: its multi-database commit finished
        journal.value().reset();
        const Status removed = vfs.remove(journal_path);
        if (!removed.ok()) return removed;
        return JournalOutcome::kDeleted;
      }
    }
    const Status synced = journal.value()->sync();  // SQLite's pagerSyncHotJournal
    if (!synced.ok()) return synced;
    const Status played = play_back(*journal.value(), db, db_page_size);
    if (!played.ok()) return played;
  }
  const Status synced = db.sync();
  if (!synced.ok()) return synced;
  const Status removed = vfs.remove(journal_path);
  if (!removed.ok()) return removed;
  if (super) {
    const Status deleted = delete_super_journal(vfs, *super, journal_path);
    if (!deleted.ok()) return deleted;
  }
  return JournalOutcome::kRolledBack;
}

}  // namespace sqlite_mt
