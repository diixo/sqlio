// Writing the WAL in SQLite's format (roadmap M3-9; spec §10.1, §12;
// FR-DUR-01, FR-FMT-03): every WAL sqlite-mt writes is opened by the pinned
// SQLite, which replays it with its own checks (salts, checksums, commit
// frames) and must find the committed rows and an intact database. Crashes
// are simulated with MemoryVfs and the surviving files handed to SQLite.

#include "storage/wal.h"

#include "format/database_header.h"
#include "format/sqlite_codec.h"
#include "format/wal_format.h"
#include "storage/btree.h"
#include "storage/btree_write.h"
#include "storage/pager.h"
#include "storage/schema.h"
#include "support/sqlite_oracle.h"
#include "vfs/memory_vfs.h"
#include "vfs/os_vfs.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <cstdint>
#include <fstream>
#include <memory>
#include <set>
#include <stdexcept>
#include <string>
#include <vector>

namespace sqlite_mt {
namespace {

using sqlite_format::Value;
using test_support::OracleDb;
using test_support::TempDir;

void require_ok(const Status& status, const char* what) {
  if (!status.ok()) throw std::runtime_error(std::string(what) + ": " + status.to_string());
}

// A database written through a WAL: the file, its pager and its WAL.
struct WalDatabase {
  std::unique_ptr<File> file;
  std::unique_ptr<Pager> pager;
  std::unique_ptr<Wal> wal;

  // Opens `path` in `vfs`. A new database is initialized (page 1 written to
  // the file, as SQLite does before it uses a WAL) and table t created.
  WalDatabase(Vfs& vfs, const std::string& path, PagerOptions options = PagerOptions(),
              std::uint32_t page_size = 1024) {
    Result<std::unique_ptr<File>> f = vfs.open(path, {true, false});
    if (!f.ok()) throw std::runtime_error("open: " + f.status().to_string());
    file = std::move(f).value();
    Result<std::unique_ptr<Pager>> p = Pager::open(*file, options);
    if (!p.ok()) throw std::runtime_error("pager: " + p.status().to_string());
    pager = std::move(p).value();
    if (pager->is_new()) {
      require_ok(pager->initialize(page_size), "initialize");
      require_ok(pager->flush(), "first flush");
      require_ok(vfs.sync_directory(path), "directory");
    }
    Result<std::unique_ptr<Wal>> w = Wal::open(vfs, path + "-wal", pager->page_size());
    if (!w.ok()) throw std::runtime_error("wal: " + w.status().to_string());
    wal = std::move(w).value();
    require_ok(pager->use_wal(*wal), "use_wal");
  }
  TableDefinition table(const std::string& name) {
    Result<TableDefinition> t = table_definition(*pager, name);
    if (!t.ok()) throw std::runtime_error("table: " + t.status().to_string());
    return std::move(t).value();
  }
  void create_t() {
    require_ok(btree::create_table_in_schema(*pager, "t", "CREATE TABLE t(a INTEGER PRIMARY KEY, b TEXT)").status(),
               "create");
  }
  // Rows [first, last] of t with text that encodes the rowid.
  void write_rows(std::int64_t first, std::int64_t last, std::size_t size = 60) {
    const TableDefinition t = table("t");
    for (std::int64_t i = first; i <= last; ++i) {
      std::string text = std::to_string(i) + ":";
      text.resize(size, 'a' + static_cast<char>(i % 26));
      require_ok(btree::write_row(*pager, t, i, {Value::null(), Value::of_text(text)}), "row");
    }
  }
};

// What SQLite sees in a database: integrity and the number of rows of t
// (-1 if t does not exist).
struct SqliteView {
  std::string integrity;
  long long rows = -1;
};
SqliteView sqlite_view(const std::string& path) {
  OracleDb db(path);
  SqliteView view;
  view.integrity = db.integrity_check();
  if (db.query("SELECT count(*) FROM sqlite_schema WHERE name = 't'").at(0).at(0) == "1") {
    view.rows = std::stoll(db.query("SELECT count(*) FROM t").at(0).at(0));
  }
  return view;
}

// Copies a MemoryVfs file (if it exists) to the disk, for SQLite.
void copy_out(MemoryVfs& vfs, const std::string& from, const std::string& to) {
  if (!vfs.exists(from).value()) return;
  Result<std::unique_ptr<File>> f = vfs.open(from, {false, true});
  if (!f.ok()) throw std::runtime_error("copy_out: " + f.status().to_string());
  const std::uint64_t size = f.value()->size().value();
  std::vector<std::uint8_t> bytes(static_cast<std::size_t>(size));
  if (size > 0) require_ok(f.value()->read_at(0, bytes.data(), bytes.size()).status(), "read");
  std::ofstream out(to, std::ios::binary);
  out.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
}

// After a crash in `vfs`, what SQLite finds in the surviving files.
SqliteView after_crash(MemoryVfs& vfs, CrashMode mode, std::uint64_t seed, const TempDir& dir,
                       const std::string& name) {
  vfs.crash(mode, seed);
  const std::string path = dir.file(name);
  copy_out(vfs, "/db/test.db", path);
  copy_out(vfs, "/db/test.db-wal", path + "-wal");
  return sqlite_view(path);
}

// --- Against SQLite --------------------------------------------------------------

// A new database: page 1 in the file, everything after it only in the WAL;
// SQLite replays the WAL and finds every row. sqlite-mt reads its own
// commits back through the WAL with a one-page cache.
TEST(WalTest, ANewDatabaseWrittenThroughTheWalOpensInSqlite) {
  TempDir dir;
  const std::string path = dir.file("new.db");
  {
    OsVfs vfs;
    PagerOptions small;
    small.cache_bytes = 1024;
    WalDatabase db(vfs, path, small);
    db.create_t();
    require_ok(db.pager->flush(), "commit 1");
    for (std::int64_t chunk = 0; chunk < 5; ++chunk) {
      db.write_rows(chunk * 60 + 1, chunk * 60 + 60, chunk == 2 ? 3000 : 60);  // some overflow
      require_ok(db.pager->flush(), "commit");
    }
    EXPECT_EQ(db.file->size().value(), 1024u);  // only page 1 is in the database file
    std::size_t rows = 0;
    require_ok(btree::scan_table(*db.pager, db.table("t").root,
                                 [&](std::int64_t, const std::string&) {
                                   ++rows;
                                   return Status::Ok();
                                 }),
               "scan");
    EXPECT_EQ(rows, 300u);
  }
  const std::vector<unsigned char> wal = test_support::read_file(path + "-wal");
  ASSERT_GT(wal.size(), sqlite_format::kWalHeaderSize);
  bool ok = false;
  const sqlite_format::WalHeader header = sqlite_format::decode_wal_header(wal.data(), &ok);
  EXPECT_TRUE(ok);
  EXPECT_EQ(header.page_size, 1024u);
  EXPECT_EQ(header.big_endian_checksum, sqlite_format::host_is_big_endian());
  const SqliteView seen = sqlite_view(path);
  EXPECT_EQ(seen.integrity, "ok");
  EXPECT_EQ(seen.rows, 300);
  OracleDb db(path);
  EXPECT_EQ(db.query("PRAGMA journal_mode").at(0).at(0), "wal");
}

// A database SQLite made in rollback mode switches to WAL mode (header
// bytes 18 and 19 = 2, as PRAGMA journal_mode=WAL sets them) and keeps its
// rows; new rows go to the WAL.
TEST(WalTest, ARollbackDatabaseSwitchesToTheWal) {
  TempDir dir;
  const std::string path = dir.file("rollback.db");
  {
    OracleDb db(path);
    db.exec("PRAGMA page_size=1024; CREATE TABLE t(a INTEGER PRIMARY KEY, b TEXT);"
            "WITH RECURSIVE n(i) AS (SELECT 1 UNION ALL SELECT i + 1 FROM n WHERE i < 100)"
            " INSERT INTO t SELECT i, printf('%050d', i) FROM n;");
    EXPECT_EQ(db.query("PRAGMA journal_mode").at(0).at(0), "delete");
  }
  {
    OsVfs vfs;
    WalDatabase db(vfs, path);
    const std::vector<unsigned char> file = test_support::read_file(path);
    EXPECT_EQ(file[18], 2);
    EXPECT_EQ(file[19], 2);
    db.write_rows(101, 400);
    require_ok(db.pager->flush(), "commit");
  }
  const SqliteView seen = sqlite_view(path);
  EXPECT_EQ(seen.integrity, "ok");
  EXPECT_EQ(seen.rows, 400);
}

// --- Durability (MemoryVfs crashes) ---------------------------------------------

// A commit survives a crash once flush() (append and sync) returned; one
// appended but not synced may be lost, or may survive, but never damages
// the database.
TEST(WalTest, ACommitIsDurableOnlyAfterItsSync) {
  TempDir dir;
  for (const CrashMode mode : {CrashMode::kLoseUnsynced, CrashMode::kKeepUnsynced}) {
    MemoryVfs vfs;
    {
      WalDatabase db(vfs, "/db/test.db");
      db.create_t();
      db.write_rows(1, 50);
      require_ok(db.pager->flush(), "commit A");
      db.write_rows(51, 120);
      require_ok(db.pager->write_commit(), "commit B, not synced");
    }
    const bool keep = mode == CrashMode::kKeepUnsynced;
    const SqliteView seen = after_crash(vfs, mode, 0, dir, keep ? "keep.db" : "lose.db");
    EXPECT_EQ(seen.integrity, "ok");
    EXPECT_EQ(seen.rows, keep ? 120 : 50);
  }
}

// Several commits appended, then one sync (group commit): one file sync
// makes them all durable.
TEST(WalTest, GroupCommitSharesOneSync) {
  TempDir dir;
  MemoryVfs vfs;
  {
    WalDatabase db(vfs, "/db/test.db");
    db.create_t();
    require_ok(db.pager->flush(), "create");
    const std::uint64_t syncs = vfs.operation_count(VfsOp::kSync);
    for (std::int64_t i = 0; i < 4; ++i) {
      db.write_rows(i * 30 + 1, i * 30 + 30);
      require_ok(db.pager->write_commit(), "commit");
    }
    require_ok(db.pager->sync(), "sync");
    EXPECT_EQ(vfs.operation_count(VfsOp::kSync) - syncs, 1u);
  }
  const SqliteView seen = after_crash(vfs, CrashMode::kLoseUnsynced, 0, dir, "group.db");
  EXPECT_EQ(seen.integrity, "ok");
  EXPECT_EQ(seen.rows, 120);
}

// The WAL is a new file: its first sync is followed by a sync of its
// directory, or a crash could lose the file and every commit in it.
TEST(WalTest, TheNewWalFileSurvivesACrash) {
  TempDir dir;
  MemoryVfs vfs;
  {
    WalDatabase db(vfs, "/db/test.db");
    db.create_t();
    db.write_rows(1, 10);
    require_ok(db.pager->flush(), "commit");
  }
  const SqliteView seen = after_crash(vfs, CrashMode::kLoseUnsynced, 0, dir, "dir.db");
  EXPECT_EQ(seen.integrity, "ok");
  EXPECT_EQ(seen.rows, 10);
}

// Crashes that tear the unsynced tail at random (sectors old, new or mixed,
// the file shorter or longer): SQLite always finds the synced commits and
// whole later commits only, never part of one.
TEST(WalTest, TornTailsLeaveWholeCommits) {
  TempDir dir;
  for (std::uint64_t seed = 1; seed <= 12; ++seed) {
    SCOPED_TRACE("seed " + std::to_string(seed));
    MemoryVfs vfs;
    {
      WalDatabase db(vfs, "/db/test.db");
      db.create_t();
      db.write_rows(1, 40);
      require_ok(db.pager->flush(), "commit A");
      db.write_rows(41, 80);
      require_ok(db.pager->write_commit(), "commit B");
      db.write_rows(81, 120, 900);
      require_ok(db.pager->write_commit(), "commit C");
    }
    const SqliteView seen = after_crash(vfs, CrashMode::kRandom, seed, dir, "torn" + std::to_string(seed) + ".db");
    EXPECT_EQ(seen.integrity, "ok");
    EXPECT_TRUE(seen.rows == 40 || seen.rows == 80 || seen.rows == 120) << seen.rows;
  }
}

// --- What a commit writes --------------------------------------------------------

std::vector<std::uint32_t> frame_pages(const std::vector<unsigned char>& wal, std::size_t page_size) {
  std::vector<std::uint32_t> pages;
  const std::size_t frame = sqlite_format::kWalFrameHeaderSize + page_size;
  for (std::size_t at = sqlite_format::kWalHeaderSize; at + frame <= wal.size(); at += frame) {
    pages.push_back(static_cast<std::uint32_t>(sqlite_format::get_be(wal.data() + at, 4)));
  }
  return pages;
}

// Page 1 goes into a commit only when it changes (the header's page count,
// freelist or schema cookie, or the schema table), as in SQLite: a commit
// that only rewrites a leaf in place is one frame.
TEST(WalTest, PageOneIsWrittenOnlyWhenItChanges) {
  TempDir dir;
  const std::string path = dir.file("page1.db");
  {
    OsVfs vfs;
    WalDatabase db(vfs, path);
    db.create_t();
    db.write_rows(1, 5);
    require_ok(db.pager->flush(), "create and fill");
    const std::uint64_t before = db.wal->frame_count();
    const TableDefinition t = db.table("t");
    require_ok(btree::write_row(*db.pager, t, 3, {Value::null(), Value::of_text(std::string(60, 'z'))}),
               "same-size update");
    require_ok(db.pager->flush(), "update");
    EXPECT_EQ(db.wal->frame_count() - before, 1u);
    const std::uint64_t middle = db.wal->frame_count();
    db.write_rows(6, 100);  // new pages: the page count changes
    require_ok(db.pager->flush(), "growth");
    const std::vector<std::uint32_t> pages = frame_pages(test_support::read_file(path + "-wal"), 1024);
    ASSERT_EQ(pages.size(), db.wal->frame_count());
    const std::set<std::uint32_t> last(pages.begin() + static_cast<std::ptrdiff_t>(middle), pages.end());
    EXPECT_EQ(last.count(1), 1u);
    EXPECT_EQ(pages[before], 2u);  // the update wrote t's root leaf only
  }
  const SqliteView seen = sqlite_view(path);
  EXPECT_EQ(seen.integrity, "ok");
  EXPECT_EQ(seen.rows, 100);
}

// Page 1's change counter in the newest page-1 frame of a WAL.
std::uint32_t wal_change_counter(const std::vector<unsigned char>& wal, std::size_t page_size) {
  const std::size_t frame = sqlite_format::kWalFrameHeaderSize + page_size;
  std::uint32_t counter = 0;
  for (std::size_t at = sqlite_format::kWalHeaderSize; at + frame <= wal.size(); at += frame) {
    if (sqlite_format::get_be(wal.data() + at, 4) != 1) continue;
    const unsigned char* page = wal.data() + at + sqlite_format::kWalFrameHeaderSize;
    counter = static_cast<std::uint32_t>(sqlite_format::get_be(page + 24, 4));
    EXPECT_EQ(sqlite_format::get_be(page + 92, 4), counter);  // version-valid-for
  }
  return counter;
}

// The change counter moves on exactly when page 1 is in a commit (SQLite's
// pager_write_changecounter in WAL mode).
TEST(WalTest, TheChangeCounterMovesWithPageOne) {
  TempDir dir;
  const std::string path = dir.file("counter.db");
  OsVfs vfs;
  WalDatabase db(vfs, path);
  const std::uint32_t at_start = db.pager->header().change_counter;
  db.create_t();
  db.write_rows(1, 5);
  require_ok(db.pager->flush(), "create and fill");
  EXPECT_EQ(wal_change_counter(test_support::read_file(path + "-wal"), 1024), at_start + 1);
  const TableDefinition t = db.table("t");
  require_ok(btree::write_row(*db.pager, t, 3, {Value::null(), Value::of_text(std::string(60, 'z'))}), "update");
  require_ok(db.pager->flush(), "update without page 1");
  EXPECT_EQ(db.pager->header().change_counter, at_start + 1);
  db.write_rows(6, 100);
  require_ok(db.pager->flush(), "growth");
  EXPECT_EQ(wal_change_counter(test_support::read_file(path + "-wal"), 1024), at_start + 2);
  EXPECT_EQ(db.pager->header().change_counter, at_start + 2);
}

// Switching a rollback database to WAL mode moves the change counter on,
// as PRAGMA journal_mode=WAL does; a crash that tears that header write
// still leaves a database SQLite opens with every row.
TEST(WalTest, SwitchingToTheWalIsCrashSafe) {
  TempDir dir;
  const std::string source = dir.file("source.db");
  {
    OracleDb db(source);
    db.exec("PRAGMA page_size=1024; CREATE TABLE t(a INTEGER PRIMARY KEY, b TEXT);"
            "WITH RECURSIVE n(i) AS (SELECT 1 UNION ALL SELECT i + 1 FROM n WHERE i < 50)"
            " INSERT INTO t SELECT i, printf('%050d', i) FROM n;");
  }
  const std::vector<unsigned char> image = test_support::read_file(source);
  const std::uint32_t counter = static_cast<std::uint32_t>(test_support::read_be(image, 24, 4));
  const auto load = [&](MemoryVfs& vfs) {
    std::unique_ptr<File> f = vfs.open("/db/test.db", {true, false}).value();
    require_ok(f->write_at(0, ByteView(image.data(), image.size())), "load");
    require_ok(f->sync(), "sync");
    require_ok(vfs.sync_directory("/db/test.db"), "directory");
  };
  {
    MemoryVfs vfs;
    load(vfs);
    WalDatabase db(vfs, "/db/test.db");
    EXPECT_EQ(db.pager->header().change_counter, counter + 1);
    EXPECT_EQ(db.pager->header().version_valid_for, counter + 1);
  }
  for (const std::size_t kept : {std::size_t{1}, std::size_t{7}, std::size_t{40}, std::size_t{81}}) {
    SCOPED_TRACE("bytes kept " + std::to_string(kept));
    MemoryVfs vfs;
    load(vfs);
    {
      std::unique_ptr<File> file = vfs.open("/db/test.db", {false, false}).value();
      std::unique_ptr<Pager> pager = Pager::open(*file).value();
      std::unique_ptr<Wal> wal = Wal::open(vfs, "/db/test.db-wal", 1024).value();
      vfs.tear_write(1, kept);  // the header write, torn
      EXPECT_FALSE(pager->use_wal(*wal).ok());
    }
    const SqliteView seen =
        after_crash(vfs, CrashMode::kKeepUnsynced, 0, dir, "switch" + std::to_string(kept) + ".db");
    EXPECT_EQ(seen.integrity, "ok");
    EXPECT_EQ(seen.rows, 50);
  }
}

// 65536-byte pages (stored in full in the WAL header, and an empty page's
// content start stored as 0).
TEST(WalTest, LargestPagesGoThroughTheWal) {
  TempDir dir;
  const std::string path = dir.file("large.db");
  {
    OsVfs vfs;
    WalDatabase db(vfs, path, PagerOptions(), 65536);
    db.create_t();
    db.write_rows(1, 300, 400);
    require_ok(db.pager->flush(), "commit");
  }
  const SqliteView seen = sqlite_view(path);
  EXPECT_EQ(seen.integrity, "ok");
  EXPECT_EQ(seen.rows, 300);
}

// The first WAL commit on a SQLite database with a freelist takes pages from
// it, which changes the header (freelist), so page 1 is in that commit.
TEST(WalTest, AFirstCommitTakingFreelistPagesIncludesPageOne) {
  TempDir dir;
  const std::string path = dir.file("freelist.db");
  {
    OracleDb db(path);
    db.exec("PRAGMA page_size=1024; CREATE TABLE t(a INTEGER PRIMARY KEY, b TEXT);"
            "WITH RECURSIVE n(i) AS (SELECT 1 UNION ALL SELECT i + 1 FROM n WHERE i < 400)"
            " INSERT INTO t SELECT i, printf('%0100d', i) FROM n; DELETE FROM t WHERE a > 100;");
    ASSERT_NE(db.query("PRAGMA freelist_count").at(0).at(0), "0");
  }
  {
    OsVfs vfs;
    WalDatabase db(vfs, path);
    const std::uint32_t free_before = db.pager->header().freelist_count;
    db.write_rows(101, 200, 100);
    require_ok(db.pager->flush(), "commit");
    EXPECT_LT(db.pager->header().freelist_count, free_before);
    const std::vector<std::uint32_t> pages = frame_pages(test_support::read_file(path + "-wal"), 1024);
    EXPECT_NE(std::find(pages.begin(), pages.end(), 1u), pages.end());
  }
  const SqliteView seen = sqlite_view(path);
  EXPECT_EQ(seen.integrity, "ok");
  EXPECT_EQ(seen.rows, 200);
}

// --- Refusals and failures -------------------------------------------------------

// A WAL file of 32 bytes or less counts as empty, as in SQLite.
TEST(WalTest, AWalOfAFewBytesCountsAsEmpty) {
  MemoryVfs vfs;
  {
    std::unique_ptr<File> f = vfs.open("/db/test.db-wal", {true, false}).value();
    const std::uint8_t byte = 1;
    require_ok(f->write_at(0, ByteView(&byte, 1)), "write");
  }
  const std::unique_ptr<Wal> wal = Wal::open(vfs, "/db/test.db-wal", 1024).value();
  EXPECT_EQ(wal->frame_count(), 0u);
  EXPECT_EQ(wal->database_size(), 0u);
}

TEST(WalTest, UseWalNeedsACleanDatabaseOfTheSamePageSize) {
  MemoryVfs vfs;
  std::unique_ptr<File> file = vfs.open("/db/test.db", {true, false}).value();
  std::unique_ptr<Pager> pager = Pager::open(*file).value();
  std::unique_ptr<Wal> wal = Wal::open(vfs, "/db/test.db-wal", 1024).value();
  EXPECT_EQ(pager->use_wal(*wal).code(), StatusCode::kMisuse);  // nothing in the file yet
  require_ok(pager->initialize(1024), "initialize");
  EXPECT_EQ(pager->use_wal(*wal).code(), StatusCode::kMisuse);  // page 1 not written yet
  require_ok(pager->flush(), "flush");
  std::unique_ptr<Wal> other = Wal::open(vfs, "/db/other.db-wal", 4096).value();
  EXPECT_EQ(pager->use_wal(*other).code(), StatusCode::kMisuse);  // page size
  require_ok(pager->use_wal(*wal), "use_wal");
}

// A failed write or sync leaves the WAL's contents unknown: every later
// commit fails (the database is read-only until reopened and recovered).
// A failed WAL write or sync leaves the commit's outcome unknown: the call
// reports COMMIT_OUTCOME_UNKNOWN, and from then on nothing is read or
// written (IO_ERROR) until the database is reopened and recovered.
void expect_unusable(WalDatabase& db) {
  EXPECT_TRUE(db.wal->failed());
  EXPECT_EQ(db.pager->page(1).status().code(), StatusCode::kIoError);
  EXPECT_EQ(db.wal->read(1).status().code(), StatusCode::kIoError);  // the WAL itself refuses too
  EXPECT_EQ(db.pager->sync().code(), StatusCode::kIoError);
}

TEST(WalTest, AFailedSyncMakesTheWalUnusable) {
  MemoryVfs vfs;
  WalDatabase db(vfs, "/db/test.db");
  db.create_t();
  vfs.fail_operation(VfsOp::kSync, 1, Status(StatusCode::kIoError, "injected"));
  EXPECT_EQ(db.pager->flush().code(), StatusCode::kCommitOutcomeUnknown);
  expect_unusable(db);
}

TEST(WalTest, AFailedWriteMakesTheWalUnusable) {
  MemoryVfs vfs;
  WalDatabase db(vfs, "/db/test.db");
  db.create_t();
  require_ok(db.pager->flush(), "create");
  const std::uint64_t frames = db.wal->frame_count();
  db.write_rows(1, 20);
  vfs.fail_operation(VfsOp::kWrite, 1, Status(StatusCode::kIoError, "injected"));
  EXPECT_EQ(db.pager->flush().code(), StatusCode::kCommitOutcomeUnknown);
  EXPECT_EQ(db.wal->frame_count(), frames);  // the failed commit is not indexed
  expect_unusable(db);
}

TEST(WalTest, AFailedDirectorySyncMakesTheWalUnusable) {
  MemoryVfs vfs;
  WalDatabase db(vfs, "/db/test.db");
  db.create_t();
  vfs.fail_operation(VfsOp::kSyncDirectory, 1, Status(StatusCode::kIoError, "injected"));
  EXPECT_EQ(db.pager->flush().code(), StatusCode::kCommitOutcomeUnknown);
  expect_unusable(db);
}

// The size a commit frame carries must cover the commit's pages, as SQLite
// reads it; the lock-byte page is never part of a database.
TEST(WalTest, ACommitNeedsASizeCoveringItsPages) {
  MemoryVfs vfs;
  std::unique_ptr<Wal> wal = Wal::open(vfs, "/db/test.db-wal", 512).value();
  const PageRef page = std::make_shared<const std::vector<std::uint8_t>>(512, std::uint8_t{0});
  EXPECT_EQ(wal->append_commit({{1, page}}, 0).code(), StatusCode::kMisuse);
  EXPECT_EQ(wal->append_commit({{1, page}, {3, page}}, 2).code(), StatusCode::kMisuse);
  const PageNumber lock_page = sqlite_format::lock_byte_page(512);
  EXPECT_EQ(wal->append_commit({{lock_page, page}}, lock_page + 1).code(), StatusCode::kMisuse);
  require_ok(wal->append_commit({{1, page}, {3, page}}, 3), "a valid commit");
}

}  // namespace
}  // namespace sqlite_mt
