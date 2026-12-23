// Checkpoints and WAL restarts (roadmap M3-11; spec §10.1, §12;
// FR-DUR-04, ADR-0008): after a checkpoint the database file alone holds
// every committed row (SQLite reads it without the WAL), the next commit
// restarts the WAL with new salts, TRUNCATE empties it, the WAL stays
// bounded under an automatic checkpoint, crashes at any point of a
// checkpoint lose nothing, and readers keep reading correctly while one runs.

#include "storage/storage.h"

#include "format/sqlite_codec.h"
#include "format/wal_format.h"
#include "storage/btree.h"
#include "storage/btree_write.h"
#include "storage/schema.h"
#include "core/test_points.h"
#include "support/sqlite_oracle.h"
#include "vfs/memory_vfs.h"
#include "vfs/os_vfs.h"

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

namespace sqlite_mt {
namespace {

using sqlite_format::Value;
using test_support::OracleDb;
using test_support::TempDir;

void require_ok(const Status& status, const char* what) {
  if (!status.ok()) throw std::runtime_error(std::string(what) + ": " + status.to_string());
}

StorageOptions created(std::uint64_t autocheckpoint = 0) {
  StorageOptions o;
  o.create = true;
  o.new_page_size = 1024;
  o.pager.autocheckpoint_frames = autocheckpoint;
  return o;
}

Storage open_or_throw(Vfs& vfs, const std::string& path, StorageOptions options = StorageOptions()) {
  Result<Storage> storage = open_storage(vfs, path, options);
  if (!storage.ok()) throw std::runtime_error("open_storage: " + storage.status().to_string());
  return std::move(storage).value();
}

void write_rows(Storage& s, std::int64_t first, std::int64_t last, std::size_t size = 60) {
  Result<TableDefinition> t = table_definition(*s.pager, "t");
  if (t.status().code() == StatusCode::kNotFound) {
    require_ok(btree::create_table_in_schema(*s.pager, "t", "CREATE TABLE t(a INTEGER PRIMARY KEY, b TEXT)")
                   .status(),
               "create");
    t = table_definition(*s.pager, "t");
  }
  if (!t.ok()) throw std::runtime_error("table: " + t.status().to_string());
  for (std::int64_t i = first; i <= last; ++i) {
    std::string text = std::to_string(i) + ":";
    text.resize(size, static_cast<char>('a' + i % 26));
    require_ok(btree::write_row(*s.pager, t.value(), i, {Value::null(), Value::of_text(text)}), "row");
  }
}

long long rows_seen_by_sqlite_mt(Storage& s) {
  Result<TableDefinition> t = table_definition(*s.pager, "t");
  if (!t.ok()) return -1;
  long long rows = 0;
  require_ok(btree::scan_table(*s.pager, t.value().root,
                               [&](std::int64_t, const std::string&) {
                                 ++rows;
                                 return Status::Ok();
                               }),
             "scan");
  return rows;
}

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

// The database file alone, copied without its WAL, as SQLite sees it.
SqliteView file_alone(const std::string& path, const TempDir& dir, const std::string& name) {
  const std::string copy = dir.file(name);
  std::filesystem::copy_file(path, copy);
  return sqlite_view(copy);
}

sqlite_format::WalHeader wal_header(const std::string& path) {
  const std::vector<unsigned char> wal = test_support::read_file(path + "-wal");
  if (wal.size() < sqlite_format::kWalHeaderSize) throw std::runtime_error("no WAL header");
  bool ok = false;
  sqlite_format::WalHeader h = sqlite_format::decode_wal_header(wal.data(), &ok);
  if (!ok) throw std::runtime_error("bad WAL header");
  return h;
}

// --- Against SQLite --------------------------------------------------------------

// Every mode copies all committed frames: the database file alone then holds
// every row, at its page count; SQLite's counts are reported (TRUNCATE: an
// empty WAL, 0 and 0).
TEST(CheckpointTest, EveryModeLeavesTheDatabaseFileComplete) {
  TempDir dir;
  for (const CheckpointMode mode :
       {CheckpointMode::kPassive, CheckpointMode::kFull, CheckpointMode::kRestart, CheckpointMode::kTruncate}) {
    const std::string name = "mode" + std::to_string(static_cast<int>(mode));
    SCOPED_TRACE(name);
    const std::string path = dir.file(name + ".db");
    OsVfs vfs;
    Storage s = open_or_throw(vfs, path, created());
    write_rows(s, 1, 150);
    require_ok(s.pager->flush(), "commit 1");
    write_rows(s, 151, 200, 3000);  // overflow pages
    require_ok(s.pager->flush(), "commit 2");
    const std::uint64_t frames = s.wal->frame_count();
    ASSERT_GT(frames, 10u);
    const Result<CheckpointResult> done = s.pager->checkpoint(mode);
    ASSERT_TRUE(done.ok()) << done.status().to_string();
    if (mode == CheckpointMode::kTruncate) {
      EXPECT_EQ(done.value().log_frames, 0u);
      EXPECT_EQ(done.value().checkpointed_frames, 0u);
      EXPECT_EQ(std::filesystem::file_size(path + "-wal"), 0u);
    } else {
      EXPECT_EQ(done.value().log_frames, frames);
      EXPECT_EQ(done.value().checkpointed_frames, frames);
    }
    EXPECT_EQ(std::filesystem::file_size(path), std::uint64_t{s.pager->page_count()} * 1024);
    const SqliteView alone = file_alone(path, dir, name + ".alone.db");
    EXPECT_EQ(alone.integrity, "ok");
    EXPECT_EQ(alone.rows, 200);
    EXPECT_EQ(rows_seen_by_sqlite_mt(s), 200);  // now read from the file
  }
}

// The commit after a checkpoint restarts the WAL at its beginning: salt-1
// + 1, a new salt-2, checkpoint sequence + 1, frames from 1 over the old
// ones; SQLite reads the database file and the new WAL together.
TEST(CheckpointTest, TheNextCommitRestartsTheWal) {
  TempDir dir;
  const std::string path = dir.file("restart.db");
  {
    OsVfs vfs;
    Storage s = open_or_throw(vfs, path, created());
    write_rows(s, 1, 300);
    require_ok(s.pager->flush(), "commit 1");
    const sqlite_format::WalHeader before = wal_header(path);
    const std::uint64_t size_before = std::filesystem::file_size(path + "-wal");
    require_ok(s.pager->checkpoint(CheckpointMode::kRestart).status(), "checkpoint");
    write_rows(s, 301, 310);
    require_ok(s.pager->flush(), "commit 2");
    const sqlite_format::WalHeader after = wal_header(path);
    EXPECT_EQ(after.salt1, before.salt1 + 1);
    EXPECT_NE(after.salt2, before.salt2);
    EXPECT_EQ(after.checkpoint_sequence, before.checkpoint_sequence + 1);
    EXPECT_LT(s.wal->frame_count(), 10u);  // started again from frame 1
    EXPECT_EQ(std::filesystem::file_size(path + "-wal"), size_before);  // written over, not cut
    EXPECT_EQ(rows_seen_by_sqlite_mt(s), 310);
  }
  const SqliteView seen = sqlite_view(path);
  EXPECT_EQ(seen.integrity, "ok");
  EXPECT_EQ(seen.rows, 310);
}

// Commits appended without a sync (group commit) are synced by the
// checkpoint before their pages are copied.
TEST(CheckpointTest, UnsyncedCommitsAreSyncedFirst) {
  TempDir dir;
  MemoryVfs vfs;
  {
    Storage s = open_or_throw(vfs, "/db/test.db", created());
    write_rows(s, 1, 40);
    require_ok(s.pager->write_commit(), "commit, not synced");
    require_ok(s.pager->checkpoint(CheckpointMode::kPassive).status(), "checkpoint");
    EXPECT_EQ(s.wal->durable_frame_count(), s.wal->frame_count());
  }
  vfs.crash(CrashMode::kLoseUnsynced);
  Storage s = open_or_throw(vfs, "/db/test.db");
  EXPECT_EQ(rows_seen_by_sqlite_mt(s), 40);
}

// A checkpoint after the database shrank (a table dropped, its pages freed
// and the page count lower... here: rows deleted leave pages free; the
// count stays) cuts the file to the last commit's size: the file never
// keeps pages beyond the database.
TEST(CheckpointTest, TheFileIsCutToTheDatabaseSize) {
  TempDir dir;
  const std::string path = dir.file("cut.db");
  OsVfs vfs;
  Storage s = open_or_throw(vfs, path, created());
  write_rows(s, 1, 200);
  require_ok(s.pager->flush(), "commit");
  require_ok(s.pager->checkpoint(CheckpointMode::kPassive).status(), "checkpoint");
  // Make the file longer than the database, as a crashed SQLite checkpoint
  // that extended it could leave it.
  {
    std::ofstream out(path, std::ios::binary | std::ios::app);
    const std::string extra(4096, 'x');
    out.write(extra.data(), static_cast<std::streamsize>(extra.size()));
  }
  write_rows(s, 201, 210);
  require_ok(s.pager->flush(), "commit");
  require_ok(s.pager->checkpoint(CheckpointMode::kPassive).status(), "checkpoint");
  EXPECT_EQ(std::filesystem::file_size(path), std::uint64_t{s.pager->page_count()} * 1024);
}

// With an automatic checkpoint every few frames, the WAL never grows beyond
// about that many frames, and every row stays readable by both engines.
TEST(CheckpointTest, TheAutomaticCheckpointBoundsTheWal) {
  TempDir dir;
  const std::string path = dir.file("auto.db");
  std::uint64_t largest = 0;
  {
    OsVfs vfs;
    Storage s = open_or_throw(vfs, path, created(20));
    for (int c = 0; c < 40; ++c) {
      write_rows(s, c * 25 + 1, c * 25 + 25);
      require_ok(s.pager->flush(), "commit");
      largest = std::max<std::uint64_t>(largest, s.wal->frame_count());
    }
    EXPECT_EQ(rows_seen_by_sqlite_mt(s), 1000);
  }
  EXPECT_LT(largest, 60u);
  EXPECT_LT(std::filesystem::file_size(path + "-wal"), 60u * (24 + 1024) + 32);
  const SqliteView seen = sqlite_view(path);
  EXPECT_EQ(seen.integrity, "ok");
  EXPECT_EQ(seen.rows, 1000);
}

// A WAL written by SQLite, recovered by sqlite-mt and checkpointed: the
// file alone then holds SQLite's committed rows.
TEST(CheckpointTest, ASqliteWalIsCheckpointedIntoTheFile) {
  TempDir dir;
  const std::string live = dir.file("sqlite.db");
  const std::string path = dir.file("sqlite.copy.db");
  {
    OracleDb db(live);
    db.exec("PRAGMA page_size=1024; PRAGMA journal_mode=WAL; PRAGMA wal_autocheckpoint=0;"
            "CREATE TABLE t(a INTEGER PRIMARY KEY, b TEXT);"
            "WITH RECURSIVE n(i) AS (SELECT 1 UNION ALL SELECT i + 1 FROM n WHERE i < 250)"
            " INSERT INTO t SELECT i, printf('%070d', i) FROM n; DELETE FROM t WHERE a > 200;");
    std::filesystem::copy_file(live, path);
    std::filesystem::copy_file(live + "-wal", path + "-wal");
  }
  OsVfs vfs;
  Storage s = open_or_throw(vfs, path);
  require_ok(s.pager->checkpoint(CheckpointMode::kTruncate).status(), "checkpoint");
  const SqliteView alone = file_alone(path, dir, "sqlite.alone.db");
  EXPECT_EQ(alone.integrity, "ok");
  EXPECT_EQ(alone.rows, 200);
}

// Closing checkpoints and deletes the WAL: the file is a self-contained
// database in WAL mode, for SQLite and for sqlite-mt.
TEST(CheckpointTest, CloseLeavesASelfContainedFile) {
  TempDir dir;
  const std::string path = dir.file("close.db");
  {
    OsVfs vfs;
    Storage s = open_or_throw(vfs, path, created());
    write_rows(s, 1, 120);
    require_ok(s.pager->flush(), "commit");
    require_ok(close_storage(vfs, s, path), "close");
    EXPECT_EQ(s.pager, nullptr);
  }
  EXPECT_FALSE(std::filesystem::exists(path + "-wal"));
  const std::vector<unsigned char> file = test_support::read_file(path);
  EXPECT_EQ(file[18], 2);  // still in WAL mode
  {
    OsVfs vfs;
    Storage s = open_or_throw(vfs, path);
    EXPECT_EQ(rows_seen_by_sqlite_mt(s), 120);
    require_ok(close_storage(vfs, s, path), "close");
  }
  const SqliteView seen = sqlite_view(path);
  EXPECT_EQ(seen.integrity, "ok");
  EXPECT_EQ(seen.rows, 120);
}

TEST(CheckpointTest, CheckpointRefusals) {
  TempDir dir;
  const std::string path = dir.file("refuse.db");
  OsVfs vfs;
  {
    Storage s = open_or_throw(vfs, path, created());
    write_rows(s, 1, 5);
    EXPECT_EQ(s.pager->checkpoint(CheckpointMode::kPassive).status().code(), StatusCode::kMisuse);  // pending
    require_ok(s.pager->flush(), "commit");
    require_ok(close_storage(vfs, s, path), "close");
  }
  StorageOptions read_only;
  read_only.read_only = true;
  {
    Storage s = open_or_throw(vfs, path, read_only);  // no WAL beside it
    EXPECT_EQ(s.pager->checkpoint(CheckpointMode::kPassive).status().code(), StatusCode::kMisuse);
  }
  const std::string copy = dir.file("refuse.copy.db");
  {
    OracleDb db(path);  // a WAL beside it again, from SQLite (copied while it is open)
    db.exec("PRAGMA wal_autocheckpoint=0; INSERT INTO t VALUES (100, 'x');");
    std::filesystem::copy_file(path, copy);
    std::filesystem::copy_file(path + "-wal", copy + "-wal");
  }
  Storage s = open_or_throw(vfs, copy, read_only);
  ASSERT_NE(s.wal, nullptr);
  EXPECT_EQ(s.pager->checkpoint(CheckpointMode::kPassive).status().code(), StatusCode::kUnsupported);
}

// --- Crashes ------------------------------------------------------------------------

std::string copy_out(MemoryVfs& vfs, const TempDir& dir, const std::string& name) {
  const std::string copy = dir.file(name);
  for (const char* suffix : {"", "-wal"}) {
    if (!vfs.exists(std::string("/db/test.db") + suffix).value()) continue;
    std::unique_ptr<File> f = vfs.open(std::string("/db/test.db") + suffix, {false, true}).value();
    std::vector<std::uint8_t> bytes(static_cast<std::size_t>(f->size().value()));
    if (!bytes.empty()) require_ok(f->read_at(0, bytes.data(), bytes.size()).status(), "read");
    std::ofstream out(copy + suffix, std::ios::binary);
    out.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
  }
  return copy;
}

// A fault at every write, sync, truncate and directory sync of a checkpoint
// (and of the restarting commit after it), then a crash: both engines find
// every row that was committed before.
TEST(CheckpointTest, CrashesDuringACheckpointLoseNothing) {
  TempDir dir;
  struct Fault {
    VfsOp op;
    const char* name;
  };
  for (const CheckpointMode mode : {CheckpointMode::kPassive, CheckpointMode::kTruncate}) {
    for (const Fault fault : {Fault{VfsOp::kWrite, "write"}, Fault{VfsOp::kSync, "sync"},
                              Fault{VfsOp::kTruncate, "truncate"}}) {
      for (std::uint64_t k = 1; k <= 40; ++k) {
        SCOPED_TRACE(std::string(fault.name) + " " + std::to_string(k) + " mode " +
                     std::to_string(static_cast<int>(mode)));
        MemoryVfs vfs;
        long long committed = 0;
        {
          Storage s = open_or_throw(vfs, "/db/test.db", created());
          write_rows(s, 1, 100);
          require_ok(s.pager->flush(), "commit");
          committed = 100;
          vfs.fail_operation(fault.op, k, Status(StatusCode::kIoError, "injected"));
          if (s.pager->checkpoint(mode).ok()) {
            write_rows(s, 101, 130);
            if (s.pager->flush().ok()) committed = 130;
          }
        }
        vfs.crash(CrashMode::kRandom, k * 4 + static_cast<std::uint64_t>(fault.op));
        const std::string copy =
            copy_out(vfs, dir, "crash" + std::to_string(static_cast<int>(mode)) + fault.name + std::to_string(k) + ".db");
        const SqliteView seen = sqlite_view(copy);
        EXPECT_EQ(seen.integrity, "ok");
        EXPECT_GE(seen.rows, committed);
        Storage s = open_or_throw(vfs, "/db/test.db");
        EXPECT_EQ(rows_seen_by_sqlite_mt(s), seen.rows);
      }
    }
  }
}

// Two commits that change the same page, a checkpoint, then the restarting
// commit cut off by a crash (any mix of old and new sectors survives): the
// old header with the first commit's frames must never come back without
// the second's, or the first commit would be replayed over the second in
// the database file. Small pages and small commits make such a mix likely
// among the seeds: old sectors at the start of the WAL, a new one inside
// the second commit's frame.
TEST(CheckpointTest, ACrashWhileRestartingNeverReplaysOldFrames) {
  TempDir dir;
  StorageOptions options = created();
  options.new_page_size = 512;
  int checked = 0;
  for (std::uint64_t seed = 1; seed <= 400; ++seed) {
    SCOPED_TRACE("seed " + std::to_string(seed));
    MemoryVfs vfs;
    {
      Storage s = open_or_throw(vfs, "/db/test.db", options);
      write_rows(s, 1, 1, 40);
      require_ok(s.pager->flush(), "commit A: pages 1 and 2");
      write_rows(s, 1, 1, 41);
      require_ok(s.pager->flush(), "commit B: page 2 again");
      require_ok(s.pager->checkpoint(CheckpointMode::kPassive).status(), "checkpoint");
      write_rows(s, 2, 40, 100);
      require_ok(s.pager->write_commit(), "commit C, not synced");
    }
    vfs.crash(CrashMode::kRandom, seed);
    Storage s = open_or_throw(vfs, "/db/test.db");
    Result<TableDefinition> t = table_definition(*s.pager, "t");
    ASSERT_TRUE(t.ok()) << t.status().to_string();
    const Result<std::optional<std::string>> row = btree::find_row(*s.pager, t.value().root, 1);
    ASSERT_TRUE(row.ok()) << row.status().to_string();
    ASSERT_TRUE(row.value().has_value());
    const Result<std::vector<Value>> values = sqlite_format::decode_record(
        reinterpret_cast<const std::uint8_t*>(row.value()->data()), row.value()->size());
    ASSERT_TRUE(values.ok());
    EXPECT_EQ(values.value().at(1).bytes.size(), 41u);  // commit B's row, never A's
    ++checked;
  }
  EXPECT_EQ(checked, 400);
}

// --- Readers during a checkpoint ---------------------------------------------------

// Threads keep reading every row while checkpoints run, with a one-page
// cache so that reads keep going to the WAL and to the file: every scan
// sees every row. Each round commits more rows first (these raw readers
// hold no table latch, so they do not run during the commit), then
// checkpoints PASSIVE or TRUNCATE under the readers. (Run under TSan in CI.)
TEST(CheckpointTest, ReadersReadCorrectlyDuringACheckpoint) {
  TempDir dir;
  const std::string path = dir.file("readers.db");
  OsVfs vfs;
  StorageOptions options = created();
  options.pager.cache_bytes = 1024;
  Storage s = open_or_throw(vfs, path, options);
  for (int round = 1; round <= 6; ++round) {
    SCOPED_TRACE("round " + std::to_string(round));
    write_rows(s, (round - 1) * 100 + 1, round * 100);
    require_ok(s.pager->flush(), "commit");
    const PageNumber root = table_definition(*s.pager, "t").value().root;
    const long long expected = round * 100;
    std::atomic<bool> stop{false};
    std::atomic<int> bad{0};
    std::atomic<int> scans{0};
    std::vector<std::thread> readers;
    struct Join {
      std::vector<std::thread>& threads;
      std::atomic<bool>& stop;
      ~Join() {
        stop.store(true);
        for (std::thread& t : threads) t.join();
      }
    } join{readers, stop};
    for (int r = 0; r < 3; ++r) {
      readers.emplace_back([&] {
        while (!stop.load()) {
          long long rows = 0;
          const Status status = btree::scan_table(*s.pager, root, [&](std::int64_t, const std::string&) {
            ++rows;
            return Status::Ok();
          });
          if (!status.ok() || rows != expected) bad.fetch_add(1);
          scans.fetch_add(1);
        }
      });
    }
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(60);
    const auto wait_for_scans = [&](int count) {
      while (scans.load() < count) {
        if (std::chrono::steady_clock::now() > deadline) {
          ADD_FAILURE() << "readers made no progress";
          return;
        }
        std::this_thread::yield();
      }
    };
    wait_for_scans(3);
    const Result<CheckpointResult> done =
        s.pager->checkpoint(round % 2 == 0 ? CheckpointMode::kTruncate : CheckpointMode::kPassive);
    EXPECT_TRUE(done.ok()) << done.status().to_string();
    wait_for_scans(scans.load() + 6);
    stop.store(true);
    EXPECT_EQ(bad.load(), 0);
  }
}

// A page read from the WAL just before a commit replaced it is not cached
// over the new one: a reader parked between its read and the cache insert
// while a commit writes that page; afterwards the page reads as committed.
TEST(CheckpointTest, APageReadBeforeACommitIsNotCachedOverIt) {
  if (!test_points::enabled()) GTEST_SKIP() << "test points are compiled out";
  MemoryVfs vfs;
  Storage s = open_or_throw(vfs, "/db/stale.db", created());
  write_rows(s, 1, 3);
  require_ok(s.pager->flush(), "commit");
  const PageNumber root = table_definition(*s.pager, "t").value().root;

  std::mutex mutex;
  std::condition_variable changed;
  bool parked = false;
  bool released = false;
  std::atomic<std::thread::id> reader_id{};
  test_points::ScopedHandler park("storage.pager.page.before_cache", [&] {
    if (std::this_thread::get_id() != reader_id.load()) return;
    std::unique_lock<std::mutex> lock(mutex);
    parked = true;
    changed.notify_all();
    changed.wait_for(lock, std::chrono::seconds(30), [&] { return released; });
  });
  std::vector<std::uint8_t> old_bytes;
  std::thread reader([&] {
    reader_id.store(std::this_thread::get_id());
    const Result<PageRef> page = s.pager->page(root);  // parks with the old bytes
    if (page.ok()) old_bytes = *page.value();
  });
  {
    std::unique_lock<std::mutex> lock(mutex);
    EXPECT_TRUE(changed.wait_for(lock, std::chrono::seconds(30), [&] { return parked; }));
  }
  const auto release_reader = [&] {
    {
      std::lock_guard<std::mutex> lock(mutex);
      released = true;
      changed.notify_all();
    }
    if (reader.joinable()) reader.join();
  };
  try {
    write_rows(s, 2, 2, 90);  // rewrites row 2 on the root leaf
    require_ok(s.pager->flush(), "commit");
  } catch (...) {
    release_reader();  // no joinable thread left behind a failure
    throw;
  }
  release_reader();
  const std::vector<std::uint8_t> now = *s.pager->page(root).value();
  EXPECT_NE(now, old_bytes) << "the reader's stale copy was cached over the commit";
  EXPECT_EQ(rows_seen_by_sqlite_mt(s), 3);
}

// M4.5-5's order inside a commit, which only a test that stops a commit
// halfway can show: the epoch moves before the changed pages are dropped
// from the cache, so a reader that read a page before the commit and comes
// to cache it once the drops are done finds the epoch moved and does not.
TEST(CheckpointTest, AReaderReleasedAfterTheDropsDoesNotCacheItsCopy) {
  if (!test_points::enabled()) GTEST_SKIP() << "test points are compiled out";
  MemoryVfs vfs;
  Storage s = open_or_throw(vfs, "/db/drops.db", created());
  write_rows(s, 1, 3);
  require_ok(s.pager->flush(), "commit");
  const PageNumber root = table_definition(*s.pager, "t").value().root;

  std::mutex mutex;
  std::condition_variable changed;
  bool parked = false;
  bool released = false;
  std::atomic<std::thread::id> reader_id{};
  test_points::ScopedHandler park("storage.pager.page.before_cache", [&] {
    if (std::this_thread::get_id() != reader_id.load()) return;
    std::unique_lock<std::mutex> lock(mutex);
    parked = true;
    changed.notify_all();
    changed.wait_for(lock, std::chrono::seconds(30), [&] { return released; });
  });
  std::vector<std::uint8_t> old_bytes;
  std::thread reader([&] {
    reader_id.store(std::this_thread::get_id());
    const Result<PageRef> page = s.pager->page(root);  // parks with the old bytes
    if (page.ok()) old_bytes = *page.value();
  });
  {
    std::unique_lock<std::mutex> lock(mutex);
    ASSERT_TRUE(changed.wait_for(lock, std::chrono::seconds(30), [&] { return parked; }));
  }
  const auto release_reader = [&] {
    {
      std::lock_guard<std::mutex> lock(mutex);
      released = true;
      changed.notify_all();
    }
    if (reader.joinable()) reader.join();
  };
  // Inside the commit, after its drops: the reader goes on and finishes.
  test_points::ScopedHandler dropped("storage.pager.commit.dropped", [&] {
    if (std::this_thread::get_id() != reader_id.load()) release_reader();
  });
  try {
    write_rows(s, 2, 2, 90);  // rewrites row 2 on the root leaf
    require_ok(s.pager->flush(), "commit");
  } catch (...) {
    release_reader();
    throw;
  }
  release_reader();
  const std::vector<std::uint8_t> now = *s.pager->page(root).value();
  EXPECT_NE(now, old_bytes) << "the reader's copy from before the commit was cached";
  EXPECT_EQ(rows_seen_by_sqlite_mt(s), 3);
}

// And while a commit drops its pages there are still dirty pages: a reader
// that comes then waits for the commit (mutex_) instead of taking the old
// copy still cached, and reads the committed page.
TEST(CheckpointTest, AReaderDuringTheDropsWaitsForTheCommit) {
  if (!test_points::enabled()) GTEST_SKIP() << "test points are compiled out";
  MemoryVfs vfs;
  Storage s = open_or_throw(vfs, "/db/during.db", created());
  write_rows(s, 1, 3);
  require_ok(s.pager->flush(), "commit");
  const PageNumber root = table_definition(*s.pager, "t").value().root;
  const std::vector<std::uint8_t> old_bytes = *s.pager->page(root).value();  // cached

  const std::thread::id writer = std::this_thread::get_id();
  std::atomic<bool> started{false};
  std::atomic<bool> done{false};
  bool done_during_commit = false;
  std::vector<std::uint8_t> read;
  std::thread reader;
  test_points::ScopedHandler drop("storage.pager.drop_cached.before", [&] {
    if (std::this_thread::get_id() != writer || started.exchange(true)) return;
    reader = std::thread([&] {
      const Result<PageRef> page = s.pager->page(root);
      if (page.ok()) read = *page.value();
      done = true;
    });
    const auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(300);
    while (!done && std::chrono::steady_clock::now() < until) std::this_thread::sleep_for(std::chrono::milliseconds(5));
    done_during_commit = done;
  });
  try {
    write_rows(s, 2, 2, 90);
    require_ok(s.pager->flush(), "commit");
  } catch (...) {
    if (reader.joinable()) reader.join();
    throw;
  }
  if (reader.joinable()) reader.join();
  ASSERT_TRUE(started.load());
  EXPECT_FALSE(done_during_commit) << "a reader took a page while the commit was dropping it";
  EXPECT_NE(read, old_bytes);
  EXPECT_EQ(read, *s.pager->page(root).value());
}

}  // namespace
}  // namespace sqlite_mt
