#ifndef SQLITE_MT_STORAGE_PAGER_H
#define SQLITE_MT_STORAGE_PAGER_H

// Pages of a SQLite format 3 database file (roadmap M3-6;
// docs/file_format/spec.md §1-3, §7-9).

#include "core/result.h"
#include "format/database_header.h"
#include "vfs/vfs.h"

#include <cstddef>
#include <cstdint>
#include <list>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace sqlite_mt {

using PageNumber = std::uint32_t;
// The bytes of one page, shared and immutable once read.
using PageRef = std::shared_ptr<const std::vector<std::uint8_t>>;

struct PagerOptions {
  // Bytes of page images the cache keeps (at least one page is kept).
  std::size_t cache_bytes = 8 * 1024 * 1024;
};

// Reads the pages of one database file through a bounded LRU cache. Opening
// classifies the file (spec §1): rejected files fail to open; a valid file
// that uses something outside the supported subset opens read-only with the
// reason; an empty file is a new database (read-write, no pages yet).
//
// M3-6 reads the main database file only. Frames in a WAL are applied from
// M3-9/M3-10, so a database whose WAL is not empty is not yet read
// correctly by this class alone; in particular SQLite can leave a WAL-mode
// database at 0 bytes with its data in the WAL, so is_new() does not mean
// "safe to create" until the WAL has been checked. Unsupported schema content (triggers,
// WITHOUT ROWID, ...) is found from sqlite_schema in M3-7.
//
// Thread-safe. The File must outlive the Pager.
class Pager {
 public:
  static Result<std::unique_ptr<Pager>> open(File& file, PagerOptions options = PagerOptions());

  Pager(const Pager&) = delete;
  Pager& operator=(const Pager&) = delete;

  bool is_new() const noexcept { return is_new_; }  // empty file
  bool writable() const noexcept { return writability_.writable; }
  // Why the file is read-only (empty when writable).
  const std::string& read_only_reason() const noexcept { return writability_.reason; }
  const sqlite_format::DatabaseHeader& header() const noexcept { return header_; }
  std::uint32_t page_size() const noexcept { return header_.page_size; }
  std::uint32_t usable_size() const noexcept { return header_.usable_size(); }
  // Pages in the database: the header's count if valid (open fails with
  // CORRUPT if it is more than the file holds), else the file size in pages
  // rounded up, as in SQLite.
  PageNumber page_count() const noexcept { return page_count_; }

  // Page `number` (1-based). CORRUPT beyond the database or for the lock-byte
  // page; the missing tail of a partial last page reads as zeros, as in
  // SQLite.
  Result<PageRef> page(PageNumber number);

  // Every page on the freelist (trunks and leaves), in chain order. CORRUPT
  // if the chain leaves the database, repeats a page, has a trunk with too
  // many leaves, or disagrees with the header's count.
  Result<std::vector<PageNumber>> freelist();

  struct CacheStats {
    std::size_t hits = 0;
    std::size_t misses = 0;
    std::size_t cached_pages = 0;
  };
  CacheStats cache_stats() const;

 private:
  Pager(File& file, PagerOptions options) : file_(file), options_(options) {}

  File& file_;
  const PagerOptions options_;
  bool is_new_ = false;
  sqlite_format::DatabaseHeader header_;
  sqlite_format::Writability writability_;
  PageNumber page_count_ = 0;
  std::uint64_t file_size_ = 0;

  mutable std::mutex mutex_;
  std::list<PageNumber> lru_;  // front: most recently used
  struct Entry {
    PageRef bytes;
    std::list<PageNumber>::iterator position;
  };
  std::map<PageNumber, Entry> cache_;
  CacheStats stats_;
};

}  // namespace sqlite_mt

#endif  // SQLITE_MT_STORAGE_PAGER_H
