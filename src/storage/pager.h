#ifndef SQLITE_MT_STORAGE_PAGER_H
#define SQLITE_MT_STORAGE_PAGER_H

// Pages of a SQLite format 3 database file (roadmap M3-6;
// docs/file_format/spec.md §1-3, §7-9).

#include "core/result.h"
#include "format/database_header.h"
#include "vfs/vfs.h"

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <list>
#include <map>
#include <set>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace sqlite_mt {

class Wal;

using PageNumber = std::uint32_t;
// The bytes of one page, shared and immutable once read.
using PageRef = std::shared_ptr<const std::vector<std::uint8_t>>;

struct PagerOptions {
  // Bytes of page images the cache keeps (at least one page is kept).
  std::size_t cache_bytes = 8 * 1024 * 1024;
  // A WAL will be attached right after open (use_wal): the header's page
  // count is then checked against the database as the WAL leaves it, not
  // against the file (spec §9: page 1 and the page count after replay).
  bool wal_follows = false;
  // The file was opened read-only: nothing may be written (writable() is
  // false, whatever the file's content allows).
  bool read_only = false;
  // With a WAL: after a durable commit, a PASSIVE checkpoint runs when the
  // WAL holds at least this many frames not yet in the database file
  // (SQLite's wal_autocheckpoint default, 1000; 0 disables it).
  std::uint64_t autocheckpoint_frames = 1000;
  // A page being written keeps its checked mark across a writer's change
  // that keep_checked() vouches for (M4.5-14). The default, from the
  // library's own build: Debug builds check every page the writer wrote
  // again when it is next read, so tests verify the writer; Release builds
  // trust it.
  bool trust_written_pages = default_trust_written_pages();

  static bool default_trust_written_pages() noexcept;  // defined in pager.cpp
};

struct CheckpointResult;
enum class CheckpointMode;

// Reads the pages of one database file through a bounded LRU cache. Opening
// classifies the file (spec §1): rejected files fail to open; a valid file
// that uses something outside the supported subset opens read-only with the
// reason; an empty file is a new database (read-write, no pages yet).
//
// Without a WAL it reads the main database file only. With use_wal(), pages
// committed to the WAL are read from it and commits go to it (M3-9); a WAL
// recovered at open (Wal::open) gives the database its state after the
// last commit (M3-10). open_storage (storage/storage.h) opens a database
// with that recovery in SQLite's order; a Pager opened alone does not see a
// WAL, so is_new() does not mean "safe to create" until the WAL is checked. Unsupported schema content (triggers,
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
  // Read without the lock by readers of any table while a commit changes
  // the header: kept apart from it (sizes change only at initialize, or
  // when a discard undoes one).
  std::uint32_t page_size() const noexcept { return page_size_.load(std::memory_order_acquire); }
  std::uint32_t usable_size() const noexcept { return usable_size_.load(std::memory_order_acquire); }
  // Pages in the database: the header's count if valid (open fails with
  // CORRUPT if it is more than the file holds), else the file size in pages
  // rounded up, as in SQLite.
  PageNumber page_count() const noexcept { return page_count_.load(std::memory_order_acquire); }

  // Page `number` (1-based). CORRUPT beyond the database or for the lock-byte
  // page; the missing tail of a partial last page reads as zeros, as in
  // SQLite.
  Result<PageRef> page(PageNumber number);

  // As page(), and sets *checked to whether the bytes returned were marked
  // by mark_checked() (or kept so by keep_checked()) and have not changed
  // since. Cached bytes never change (nothing edits an entry; a commit
  // drops it), so a check of them holds while the entry lives (M4.5-9). A
  // page being written (dirty) loses its mark whenever modify() hands it
  // out (M4.5-14): a writer writes through the pointer modify() gives only
  // until the page is read again. Used by btree::read_page to check a
  // page's layout once.
  Result<PageRef> page(PageNumber number, bool* checked);

  // Marks page `number` as checked if the pager holds exactly `bytes` for
  // it: its dirty copy, or else the cache's entry (not bytes read before a
  // commit that the cache did not take).
  void mark_checked(PageNumber number, const PageRef& bytes);

  // Called by a writer after a change to dirty page `number` that keeps a
  // page it had read checked a sound b-tree page (a cell changed in place,
  // a page stored whole from cells): the mark comes back, so the next read
  // does not check the page again. Only with
  // PagerOptions::trust_written_pages; otherwise nothing.
  void keep_checked(PageNumber number);

  // Every page on the freelist (trunks and leaves), in chain order. CORRUPT
  // if the chain leaves the database, repeats a page, has a trunk with too
  // many leaves, or disagrees with the header's count.
  Result<std::vector<PageNumber>> freelist();

  // --- Writing (roadmap M3-8) -----------------------------------------------
  // Changes are kept as dirty pages until flush() writes them and the header
  // to the file, or discard() drops them. page() returns a page's dirty
  // version. Writing needs a writable file and one writer at a time (the
  // commit critical section). Readers may run meanwhile under this rule:
  // every page belongs to one table, whose readers hold its latch shared
  // while the writer changes its pages only under that latch exclusively
  // (VersionedTable, TransactionManager), so a reader never sees a page of
  // its table change under it. Pages are shared as immutable copies; one
  // read without the lock across a commit, discard or WAL switch is not
  // cached (it may be older than the page). Without a WAL flush() writes the
  // database file in place: a crash in it can leave a damaged file.

  // Makes a new database: page 1 with the header and an empty sqlite_schema
  // root. Only for a new (empty) file; `page_size` a power of two in
  // 512..65536.
  Status initialize(std::uint32_t page_size);

  // A modifiable copy of page `number`, kept until flush() or discard().
  Result<std::vector<std::uint8_t>*> modify(PageNumber number);

  // A page for new content: from the freelist if it has one (the last leaf
  // of the first trunk, or the trunk itself when it has no leaves), else at
  // the end of the database (never the lock-byte page). Zeroed.
  Result<PageNumber> allocate();

  // Puts a page no longer used on the freelist (as a leaf of the first
  // trunk while it has room, else as a new trunk).
  Status release(PageNumber number);

  // The header as it will be written (page count and freelist kept in
  // step), for writers to change the schema cookie and user fields; counts
  // as a change (page 1 becomes dirty), so flush() and discard() see it.
  Result<sqlite_format::DatabaseHeader*> modify_header();

  // Without a WAL: writes the dirty pages and the header (change counter
  // incremented, page count valid, sqlite-mt's writer version) to the
  // database file in place, then syncs it. With a WAL: write_commit(), then
  // sync().
  Status flush();

  // --- Through a WAL (roadmap M3-9) -----------------------------------------
  // Pages are read from `wal` when it has them, and commits go to it. If the
  // WAL holds commits (recovered by Wal::open), the database is as the last
  // one leaves it: its size, and page 1 and the header read through the
  // WAL, checked as at open (spec §9). A writable file switches to WAL mode
  // (header bytes 18 and 19 = 2 and the change counter, as PRAGMA
  // journal_mode=WAL does: written in place and synced, or, when page 1 is
  // in the WAL, with the next commit). MISUSE unless the file already holds
  // page 1 (SQLite deletes a WAL beside an empty database file), nothing is
  // pending, and the page sizes match. `wal` must outlive the Pager.
  Status use_wal(Wal& wal);

  // Appends the dirty pages to the WAL as one commit, not yet durable.
  // Page 1 is included only if it changed: the header (page count,
  // freelist, schema cookie, ...) or its content; then its change counter is
  // incremented, as SQLite does in WAL mode. After a failure the caller
  // must discard().
  Status write_commit();
  // Makes the commits written so far durable (one sync for all of them).
  Status sync();

  // Copies the WAL's committed pages into the database file
  // (Wal::checkpoint); the next commit restarts the WAL. Commits must not
  // run meanwhile; readers may. MISUSE without a WAL or with pending
  // changes; UNSUPPORTED when read-only.
  Result<CheckpointResult> checkpoint(CheckpointMode mode);
  // Frames in the WAL not yet copied into the database file (0 without a WAL).
  std::uint64_t wal_uncheckpointed_frames() const;
  // Drops every change since the last flush() (or open).
  void discard() noexcept;
  bool has_changes() const;

  // The writer version recorded at header offset 96: the pinned SQLite
  // release sqlite-mt is tested against (spec §2).
  static constexpr std::uint32_t kWriterVersion = 3055000;

  struct CacheStats {
    std::size_t hits = 0;
    std::size_t misses = 0;
    std::size_t cached_pages = 0;
    std::size_t checked_hits = 0;  // page(number, &checked) found the page marked
    std::size_t shards = 0;        // how many parts the cache is split into (M4.5-5)
  };
  CacheStats cache_stats() const;

 private:
  Pager(File& file, PagerOptions options);

  File& file_;
  const PagerOptions options_;
  std::atomic<Wal*> wal_{nullptr};  // read by readers without mutex_
  bool is_new_ = false;
  sqlite_format::DatabaseHeader header_;
  sqlite_format::Writability writability_;
  std::atomic<PageNumber> page_count_{0};  // read by readers while a commit allocates
  std::atomic<std::uint32_t> page_size_{sqlite_format::kDefaultPageSize};
  std::atomic<std::uint32_t> usable_size_{sqlite_format::kDefaultPageSize};
  void set_header(const sqlite_format::DatabaseHeader& header) noexcept;  // header_ and the sizes
  std::uint64_t file_size_ = 0;
  PageNumber pages_in_file_ = 0;      // the file's size in pages, rounded up
  bool count_check_deferred_ = false; // the header count exceeds the file (wal_follows)

  // The writing state and the header. Never taken while a shard's mutex is
  // held (a writer holding it takes shards' mutexes to drop pages).
  mutable std::mutex mutex_;

  // The cache of committed pages, split by page number into shards with a
  // mutex and an LRU list each, so that readers on different threads do
  // not queue on one lock (M4.5-5, after a profile of reads under a
  // writer). A cache of less than 64 pages of the largest size is one
  // shard: an exact LRU over all of it.
  struct Entry {
    PageRef bytes;
    std::list<PageNumber>::iterator position;
    bool checked = false;  // mark_checked() found these bytes
  };
  struct Shard {
    std::mutex mutex;
    std::list<PageNumber> lru;  // front: most recently used
    std::map<PageNumber, Entry> cache;
    std::size_t hits = 0;
    std::size_t misses = 0;
    std::size_t checked_hits = 0;
  };
  static constexpr std::size_t kMaxShards = 16;
  mutable std::array<Shard, kMaxShards> shards_;
  std::size_t shard_count_ = 1;  // fixed at open from PagerOptions::cache_bytes
  Shard& shard_of(PageNumber number) const noexcept { return shards_[number % shard_count_]; }
  std::size_t shard_capacity() const noexcept;  // pages per shard, at the current page size
  void drop_cached(PageNumber number) noexcept;  // takes the page's shard's mutex
  void drop_all_cached() noexcept;

  // Moves on, before the cached pages concerned are dropped, when dirty
  // pages go or the WAL changes: a page read before it is not cached.
  std::atomic<std::uint64_t> epoch_{0};
  // Whether there are dirty pages (dirty_ not empty): while there are none,
  // page() takes mutex_ only for a miss read from the file (for its size).
  // A reader that sees none gets the committed state, as if it had read
  // just before the next change; the pages of its own table cannot change
  // meanwhile: readers of a table hold its latch shared, a writer changes
  // its pages only under it exclusively (see Writing below).
  std::atomic<bool> has_dirty_{false};
  std::atomic<std::size_t> dirty_checked_hits_{0};

  // Writing state: dirty pages and what to restore on discard().
  std::map<PageNumber, std::shared_ptr<std::vector<std::uint8_t>>> dirty_;
  std::set<PageNumber> checked_dirty_;  // dirty pages marked checked since modify() last gave them out
  sqlite_format::DatabaseHeader saved_header_;
  PageNumber saved_page_count_ = 0;
  bool saved_is_new_ = false;
  void save_state_if_clean();
  Result<PageRef> read_from_file(PageNumber number);
  sqlite_format::Writability writability_for(const sqlite_format::DatabaseHeader& header) const;
};

}  // namespace sqlite_mt

#endif  // SQLITE_MT_STORAGE_PAGER_H
