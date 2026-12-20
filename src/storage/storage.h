#ifndef SQLITE_MT_STORAGE_STORAGE_H
#define SQLITE_MT_STORAGE_STORAGE_H

// Opening a SQLite format 3 database for sqlite-mt, with recovery (roadmap
// M3-10; docs/file_format/spec.md §9-§12): in SQLite's order, the file is
// locked, a hot journal left by SQLite is rolled back, the pager opens, and
// a WAL beside the database is recovered and read through; a writable
// database without a WAL switches to WAL mode, and a new one is created.

#include "core/result.h"
#include "storage/journal.h"
#include "storage/pager.h"
#include "storage/wal.h"
#include "vfs/vfs.h"

#include <cstdint>
#include <memory>
#include <string>

namespace sqlite_mt {

struct StorageOptions {
  bool read_only = false;  // open the file read-only: nothing is written
  bool create = false;     // a missing or empty file becomes a new database
  std::uint32_t new_page_size = 4096;
  PagerOptions pager;
};

// An open database. Members are destroyed in reverse order: the pager, then
// the WAL, then the file (whose lock is released last).
struct Storage {
  std::unique_ptr<File> file;
  std::unique_ptr<Wal> wal;  // null when opened read-only without a WAL
  std::unique_ptr<Pager> pager;
  JournalOutcome journal = JournalOutcome::kNone;  // what open did with a journal
};

// Opens `path`:
// 1. the file (created if `create`), locked (spec §11; BUSY_TIMEOUT if
//    another process holds it): exclusively, except a database opened
//    read-only in rollback mode, which is shared; a WAL-mode database opened
//    read-only is still held exclusively (SQLite's WAL writers ignore a
//    shared lock), which needs write access to the file (UNSUPPORTED
//    without it; nothing is written);
// 2. a hot journal is rolled back (roll_back_hot_journal; UNSUPPORTED when
//    opened read-only), using the page size of the file's header;
// 3. the pager opens (rejected files fail here, spec §9);
// 4. an empty file: a new database (page 1 written and synced, with its
//    directory) if `create`, else opened as it is (no WAL); a WAL beside an
//    empty file is deleted, as SQLite does;
// 5. a WAL beside the database is recovered (Wal::open) and the pager
//    reads through it (page 1 and the page count checked after replay); a
//    writable database without one gets a new WAL and switches to WAL mode.
Result<Storage> open_storage(Vfs& vfs, const std::string& path, const StorageOptions& options = StorageOptions());

// Closes `storage` as SQLite closes a WAL database (spec §10.1): a
// writable one is checkpointed (TRUNCATE) and its WAL deleted, so the
// closed file is a self-contained database in WAL mode; then the pager, the
// WAL and the file (with its lock) are released. If the checkpoint fails,
// the WAL is kept (complete, for the next open to recover) and the error
// returned. `path` is the database's path. Pending changes are dropped.
Status close_storage(Vfs& vfs, Storage& storage, const std::string& path);

}  // namespace sqlite_mt

#endif  // SQLITE_MT_STORAGE_STORAGE_H
