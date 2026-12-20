#ifndef SQLITE_MT_STORAGE_JOURNAL_H
#define SQLITE_MT_STORAGE_JOURNAL_H

// Rolling back a hot journal that a crashed SQLite left beside a database
// (roadmap M3-10; docs/file_format/spec.md §10.2), as SQLite's
// hasHotJournal and pager_playback do, so that sqlite-mt recovers exactly
// the state SQLite would.

#include "core/result.h"
#include "vfs/vfs.h"

#include <cstdint>
#include <string>

namespace sqlite_mt {

// What became of `<db_path>-journal`.
enum class JournalOutcome {
  kNone,        // no journal, or one that is not hot (left alone)
  kRolledBack,  // played back into the database, synced, journal deleted
  kDeleted,     // deleted without playback: beside an empty database, or
                // naming a super-journal that no longer exists (stale)
};

// SQLite's journal header magic.
inline constexpr std::uint8_t kJournalMagic[8] = {0xd9, 0xd5, 0x05, 0xf9, 0x20, 0xa1, 0x63, 0xd7};

// Checks for a hot journal and rolls it back into `db` (the database file,
// opened writable and locked exclusively by the caller):
// - hot: the journal exists, the database has more than 0 pages (else the
//   journal is deleted) and the journal's first byte is not 0;
// - a valid super-journal name at its end (SQLite's readSuperJournal) whose
//   file is missing makes it stale: deleted without playback;
// - playback: the journal is synced; segment by segment (a header on each
//   sector boundary; the first gives the sector size, the page size, 0
//   meaning the database's, and the original size), records are written
//   back in order, stopping at page 0, the lock-byte page or a wrong
//   checksum, skipping pages above the original size; the database is
//   truncated or extended to the original size, synced, and the journal
//   deleted; then the super-journal is deleted if it lists this journal and
//   no other journal it lists still names it (pager_delsuper).
// `db_page_size` is the database's page size (from its header), used when
// the journal records 0. If `read_only`, a hot journal is UNSUPPORTED (it
// cannot be rolled back; SQLite: SQLITE_READONLY_ROLLBACK) and nothing is
// changed.
Result<JournalOutcome> roll_back_hot_journal(Vfs& vfs, File& db, const std::string& db_path,
                                             std::uint32_t db_page_size, bool read_only);

}  // namespace sqlite_mt

#endif  // SQLITE_MT_STORAGE_JOURNAL_H
