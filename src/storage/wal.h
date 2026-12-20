#ifndef SQLITE_MT_STORAGE_WAL_H
#define SQLITE_MT_STORAGE_WAL_H

// Writing a WAL in SQLite's format (roadmap M3-9; docs/file_format/spec.md
// §10.1, §12; FR-DUR-01, FR-FMT-03). A commit is a run of frames whose last
// one carries the database size; it is durable once sync() returns, and
// several commits may share one sync (group commit). The WAL index is kept
// in memory (no -shm file): the newest committed frame of each page.
//
// open() recovers a WAL that is already there as SQLite does (M3-10);
// checkpoints and restarts are M3-11, until then a WAL only grows.

#include "core/result.h"
#include "format/wal_format.h"
#include "storage/pager.h"
#include "vfs/vfs.h"

#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <string>

namespace sqlite_mt {

class Wal {
 public:
  // The WAL at `path` (normally "<database>-wal") of a database with pages
  // of `page_size` bytes, recovered as SQLite's walIndexRecover does: a file
  // that is missing, 32 bytes or shorter, or has a wrong magic, page size or
  // header checksum is an empty WAL (the next commit writes a new header
  // with random salts over it); a valid header of another format version is
  // INCOMPATIBLE_FORMAT; one of another page size is CORRUPT if it holds a
  // commit (SQLite would adopt it; it never writes such a pair) and empty
  // otherwise; otherwise the
  // WAL holds the frames up to the last commit frame of its valid prefix,
  // and new commits continue after it. `read_only` opens without creating
  // or writing (null if there is no file).
  static Result<std::unique_ptr<Wal>> open(Vfs& vfs, const std::string& path, std::uint32_t page_size,
                                           bool read_only = false);

  Wal(const Wal&) = delete;
  Wal& operator=(const Wal&) = delete;

  std::uint32_t page_size() const noexcept { return header_.page_size; }

  // Appends one commit: a frame per page, written in page order, the last
  // one a commit frame with `database_size` (MISUSE if it is 0, below a
  // page of the commit, or the commit has the lock-byte page). The first
  // commit also writes the WAL header. Not durable until sync(). A failed
  // write or sync returns COMMIT_OUTCOME_UNKNOWN: the WAL's contents are
  // unknown, and every later call, reads included, fails with IO_ERROR
  // until the database is reopened and recovered (M3-10).
  Status append_commit(const std::map<PageNumber, PageRef>& pages, PageNumber database_size);

  // Makes every appended commit durable. The first sync also syncs the
  // WAL's directory, so the new file's name survives a crash (spec §12).
  Status sync();

  // The newest committed copy of `number` in the WAL, or null if the WAL
  // has none. Pages appended by a commit are returned before its sync:
  // keeping them from other readers until the commit is durable is the
  // transaction layer's job (visible_ts, M3-12).
  Result<PageRef> read(PageNumber number);

  // The database size in pages after the last commit (0: no commit).
  PageNumber database_size() const;
  std::uint64_t frame_count() const;
  std::uint64_t durable_frame_count() const;
  bool failed() const;

 private:
  Wal(Vfs& vfs, std::string path, std::unique_ptr<File> file) : vfs_(vfs), path_(std::move(path)), file_(std::move(file)) {}
  Status fail(const Status& status);  // records the unknown state
  void start_new(std::uint32_t page_size);
  Status recover(std::uint32_t page_size);

  Vfs& vfs_;
  const std::string path_;
  std::unique_ptr<File> file_;
  sqlite_format::WalHeader header_;

  mutable std::mutex mutex_;
  std::uint64_t frames_ = 0;          // frames written (all belong to whole commits)
  std::uint64_t durable_frames_ = 0;  // frames covered by a successful sync
  PageNumber database_size_ = 0;      // from the last commit frame
  bool read_only_ = false;
  sqlite_format::WalChecksum chain_;  // checksum of the last frame (or the header)
  std::map<PageNumber, std::uint64_t> index_;  // page -> newest frame (1-based)
  bool directory_synced_ = false;
  bool failed_ = false;
};

}  // namespace sqlite_mt

#endif  // SQLITE_MT_STORAGE_WAL_H
