#ifndef SQLITE_MT_STORAGE_WAL_H
#define SQLITE_MT_STORAGE_WAL_H

// Writing a WAL in SQLite's format (roadmap M3-9; docs/file_format/spec.md
// §10.1, §12; FR-DUR-01, FR-FMT-03). A commit is a run of frames whose last
// one carries the database size; it is durable once sync() returns, and
// several commits may share one sync (group commit). The WAL index is kept
// in memory (no -shm file): the newest committed frame of each page.
//
// open() recovers a WAL that is already there as SQLite does (M3-10);
// checkpoint() copies its pages into the database file, after which the
// next commit restarts it from the beginning (M3-11).

#include "core/result.h"
#include "format/wal_format.h"
#include "storage/pager.h"
#include "vfs/vfs.h"

#include <condition_variable>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <string>

namespace sqlite_mt {

// SQLite's checkpoint modes (sqlite3_wal_checkpoint_v2). sqlite-mt keeps
// older row versions in memory (ADR-0002), so no reader ever needs WAL
// frames and a checkpoint never waits: PASSIVE, FULL and RESTART all copy
// every committed frame and let the next commit restart the WAL; TRUNCATE
// also cuts the WAL file to 0 bytes.
enum class CheckpointMode { kPassive, kFull, kRestart, kTruncate };

// As SQLite reports it: the frames in the WAL file and how many of them
// are in the database file (both 0 after TRUNCATE).
struct CheckpointResult {
  std::uint64_t log_frames = 0;
  std::uint64_t checkpointed_frames = 0;
};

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

  // Copies the newest committed copy of every page into `db` (the database
  // file) and makes the WAL restart with the next commit (spec §10.1):
  // appended commits are synced first; pages above the last commit's
  // database size are skipped; the file is cut to that size and synced;
  // then the pages are read from the file again. TRUNCATE also cuts the WAL
  // to 0 bytes and syncs it. The restart writes a new header (salt-1 + 1, a
  // random salt-2, checkpoint sequence + 1) at offset 0 and frames after it,
  // over the old ones. A failed database write or sync leaves the WAL as it
  // was (still complete); a failed WAL truncate or sync leaves it unusable.
  // The caller serializes checkpoints with commits (if a commit runs anyway,
  // the WAL is left as it was); readers may go on: a read that raced the
  // checkpoint looks its page up again.
  Result<CheckpointResult> checkpoint(File& db, CheckpointMode mode);

  // The newest committed copy of `number` in the WAL, or null if the WAL
  // has none. Pages appended by a commit are returned before its sync:
  // keeping them from other readers until the commit is durable is the
  // transaction layer's job (visible_ts, M3-12).
  Result<PageRef> read(PageNumber number);

  // The database size in pages after the last commit (0: no commit).
  PageNumber database_size() const;
  std::uint64_t frame_count() const;
  // Frames already copied into the database file by a checkpoint.
  std::uint64_t checkpointed_frame_count() const;
  // frame_count() - checkpointed_frame_count(), read together (each alone
  // may change in between: a restart lowers one, a checkpoint raises the other).
  std::uint64_t uncheckpointed_frames() const;
  std::uint64_t durable_frame_count() const;
  bool failed() const;

 private:
  Wal(Vfs& vfs, std::string path, std::unique_ptr<File> file) : vfs_(vfs), path_(std::move(path)), file_(std::move(file)) {}
  Status fail(const Status& status);  // records the unknown state
  void start_new(std::uint32_t page_size);
  Status append_locked(const std::map<PageNumber, PageRef>& pages, PageNumber database_size);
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
  std::uint64_t checkpointed_ = 0;  // frames copied into the database file
  std::uint64_t generation_ = 0;    // incremented when the index is emptied by a checkpoint
  bool restart_pending_ = false;    // the next commit starts the WAL again
  std::uint64_t restarts_ = 0;      // frame numbering restarted (restart or TRUNCATE)
  bool syncing_ = false;            // a sync is running (without the lock)
  std::condition_variable sync_done_;
};

}  // namespace sqlite_mt

#endif  // SQLITE_MT_STORAGE_WAL_H
