// Commits through the WAL (roadmap M3-12b; ADR-0001, architecture §4:
// Accepted → Durable → Committed; FR-DUR-01…04): a commit is published and
// acknowledged only once durable, a log failure leaves the outcome unknown
// and stops further commits, data survives restarts and crashes, the WAL
// stays bounded, and concurrent writers, readers and autocommit retries work
// on durable tables.

#include "transaction/database.h"

#include "format/sqlite_codec.h"
#include "storage/rowid.h"
#include "support/child_process.h"
#include "support/sqlite_oracle.h"
#include "support/storage_test_util.h"
#include "core/test_points.h"
#include "transaction/connection.h"
#include "vfs/memory_vfs.h"
#include "vfs/os_vfs.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <set>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <iostream>
#include <memory>
#include <mutex>
#include <new>
#include <string>
#include <thread>
#include <vector>

namespace sqlite_mt {
namespace {

using sqlite_format::Value;
using test_support::OracleDb;
using test_support::TempDir;
using test_support::require_ok;

std::string record(const std::string& b) { return sqlite_format::encode_record({Value::null(), Value::of_text(b)}); }
std::string text_of(const std::string& payload) {
  const auto values = sqlite_format::decode_record(reinterpret_cast<const std::uint8_t*>(payload.data()), payload.size());
  if (!values.ok() || values.value().size() < 2) throw std::runtime_error("not a row record");
  return values.value()[1].bytes;
}
std::string key(std::int64_t rowid) { return encode_rowid(rowid); }

// --- The protocol, with a log the test controls -----------------------------------

class ControlledLog final : public CommitLog {
 public:
  Status append() override {
    ++appends;
    if (throw_append) throw std::bad_alloc();
    return fail_append ? Status(StatusCode::kIoError, "injected") : Status::Ok();
  }
  Status sync() override {
    std::unique_lock<std::mutex> guard(mutex);
    ++syncs_started;
    changed.notify_all();
    if (!changed.wait_for(guard, std::chrono::seconds(30), [&] { return !hold_sync; })) {
      ADD_FAILURE() << "the test never released the sync";
    }
    if (throw_sync) throw std::bad_alloc();
    return fail_sync ? Status(StatusCode::kIoError, "injected") : Status::Ok();
  }
  bool checkpoint_due() override { return throw_checkpoint; }
  Status checkpoint() override {
    if (throw_checkpoint) throw std::bad_alloc();
    return Status::Ok();
  }

  std::atomic<int> appends{0};
  bool fail_append = false;
  bool throw_append = false;
  bool fail_sync = false;
  bool throw_sync = false;
  bool throw_checkpoint = false;
  std::mutex mutex;
  std::condition_variable changed;
  bool hold_sync = false;
  int syncs_started = 0;
  void release() {
    std::lock_guard<std::mutex> guard(mutex);
    hold_sync = false;
    changed.notify_all();
  }
  void wait_for_sync() {
    std::unique_lock<std::mutex> guard(mutex);
    if (!changed.wait_for(guard, std::chrono::seconds(30), [&] { return syncs_started > 0; })) {
      ADD_FAILURE() << "no sync started";
    }
  }
};

// A commit is invisible to new snapshots until its sync returns: it is
// accepted (appended) but not acknowledged.
TEST(CommitLogTest, ACommitIsVisibleOnlyOnceDurable) {
  ControlledLog log;
  log.hold_sync = true;
  TransactionManager manager(&log);
  VersionedTable table;
  std::thread committer([&] {
    auto w = manager.begin();
    w->put(table, "k", "v");
    EXPECT_TRUE(manager.commit(*w).ok());
  });
  log.wait_for_sync();
  EXPECT_EQ(log.appends.load(), 1);
  auto reader = manager.begin();
  EXPECT_FALSE(reader->get(table, "k").value().found);  // accepted, not durable: not visible
  EXPECT_EQ(manager.visible_ts(), kNoTimestamp);
  log.release();
  committer.join();
  EXPECT_EQ(manager.visible_ts(), 1u);
  auto after = manager.begin();
  EXPECT_TRUE(after->get(table, "k").value().found);
}

// A commit accepted but not yet durable is not reported to others before it
// is: an insert of its key gets CONSTRAINT only once it is published, and a
// read-only transaction that observed it is serialized after it.
TEST(CommitLogTest, NothingIsReportedFromACommitBeforeItIsDurable) {
  ControlledLog log;
  TransactionManager manager(&log);
  VersionedTable table;
  auto reader = manager.begin();
  log.hold_sync = true;
  std::thread committer([&] {
    auto w = manager.begin();
    w->put(table, "k", "v");
    EXPECT_TRUE(manager.commit(*w).ok());
  });
  log.wait_for_sync();  // accepted, not durable
  std::atomic<bool> released{false};
  std::atomic<bool> early{false};
  std::thread inserter([&] {
    EXPECT_EQ(reader->insert(table, "k", "mine").code(), StatusCode::kConstraint);  // observed
    if (!released.load()) early.store(true);
    EXPECT_TRUE(manager.commit(*reader).ok());
  });
  std::this_thread::sleep_for(std::chrono::milliseconds(100));
  released.store(true);
  log.release();
  committer.join();
  inserter.join();
  EXPECT_FALSE(early.load());
  EXPECT_EQ(reader->serialization_timestamp(), 1u);
}

// If the log fails meanwhile, the waiting insert gets IO_ERROR instead.
TEST(CommitLogTest, AWaitForACommitEndsWhenTheLogFails) {
  ControlledLog log;
  TransactionManager manager(&log);
  VersionedTable table;
  auto reader = manager.begin();
  log.hold_sync = true;
  log.fail_sync = true;
  std::thread committer([&] {
    auto w = manager.begin();
    w->put(table, "k", "v");
    EXPECT_EQ(manager.commit(*w).code(), StatusCode::kCommitOutcomeUnknown);
  });
  log.wait_for_sync();
  std::thread inserter([&] { EXPECT_EQ(reader->insert(table, "k", "mine").code(), StatusCode::kIoError); });
  std::this_thread::sleep_for(std::chrono::milliseconds(50));
  log.release();
  committer.join();
  inserter.join();
}

// An exception from the append (the commit already has its timestamp and
// installed versions) leaves the outcome unknown too: it is not a rollback.
TEST(CommitLogTest, AnExceptionFromTheAppendLeavesTheOutcomeUnknown) {
  ControlledLog log;
  log.throw_append = true;
  TransactionManager manager(&log);
  VersionedTable table;
  auto w = manager.begin();
  w->put(table, "k", "v");
  EXPECT_EQ(manager.commit(*w).code(), StatusCode::kCommitOutcomeUnknown);
  EXPECT_TRUE(manager.failed());
}

// An exception from the sync leaves the outcome unknown, as a failed sync.
TEST(CommitLogTest, AnExceptionFromTheSyncLeavesTheOutcomeUnknown) {
  ControlledLog log;
  log.throw_sync = true;
  TransactionManager manager(&log);
  VersionedTable table;
  auto w = manager.begin();
  w->put(table, "k", "v");
  EXPECT_EQ(manager.commit(*w).code(), StatusCode::kCommitOutcomeUnknown);
  EXPECT_FALSE(w->active());
  EXPECT_TRUE(manager.failed());
}

// A checkpoint after a durable, published commit cannot fail it: one that
// throws leaves the commit committed (and the transaction finished).
TEST(CommitLogTest, AnExceptionFromTheCheckpointDoesNotUndoACommit) {
  ControlledLog log;
  log.throw_checkpoint = true;
  TransactionManager manager(&log);
  VersionedTable table;
  auto w = manager.begin();
  w->put(table, "k", "v");
  EXPECT_TRUE(manager.commit(*w).ok());
  EXPECT_FALSE(w->active());
  EXPECT_EQ(w->commit_timestamp(), 1u);
  EXPECT_FALSE(manager.failed());
  auto r = manager.begin();
  EXPECT_TRUE(r->get(table, "k").value().found);
}

// close_log() waits for a commit that is accepted but not yet durable, and
// later commits with writes fail with MISUSE (read-only ones still commit).
TEST(CommitLogTest, ClosingTheLogWaitsForCommitsInFlight) {
  ControlledLog log;
  log.hold_sync = true;
  TransactionManager manager(&log);
  VersionedTable table;
  std::thread committer([&] {
    auto w = manager.begin();
    w->put(table, "k", "v");
    EXPECT_TRUE(manager.commit(*w).ok());
  });
  log.wait_for_sync();
  std::atomic<bool> closed{false};
  std::thread closer([&] {
    manager.close_log();
    closed = true;
  });
  std::this_thread::sleep_for(std::chrono::milliseconds(100));
  EXPECT_FALSE(closed.load()) << "closed while a commit still used the log";
  log.release();
  committer.join();
  closer.join();
  EXPECT_TRUE(closed.load());
  auto late = manager.begin();
  late->put(table, "k2", "v");
  EXPECT_EQ(manager.commit(*late).code(), StatusCode::kMisuse);
  auto reader = manager.begin();
  EXPECT_TRUE(reader->get(table, "k").value().found);
  EXPECT_TRUE(manager.commit(*reader).ok());
}

// A lost insert race is reported (CONSTRAINT at commit) only once the
// winning commit is durable.
TEST(CommitLogTest, ALostInsertRaceIsReportedOnceTheWinnerIsDurable) {
  ControlledLog log;
  TransactionManager manager(&log);
  VersionedTable table;
  auto loser = manager.begin();
  require_ok(loser->insert(table, "k", "mine"), "insert");  // absent at its snapshot
  log.hold_sync = true;
  std::thread winner([&] {
    auto w = manager.begin();
    require_ok(w->insert(table, "k", "theirs"), "insert");
    EXPECT_TRUE(manager.commit(*w).ok());
  });
  log.wait_for_sync();  // the winner is accepted, not durable
  std::atomic<bool> released{false};
  std::atomic<bool> early{false};
  std::thread reporter([&] {
    EXPECT_EQ(manager.commit(*loser).code(), StatusCode::kConstraint);
    if (!released.load()) early.store(true);
  });
  std::this_thread::sleep_for(std::chrono::milliseconds(100));
  released.store(true);
  log.release();
  winner.join();
  reporter.join();
  EXPECT_FALSE(early.load());
}

// A failed append or sync leaves the commit's outcome unknown, and nothing
// more is committed: the database is read-only until reopened.
TEST(CommitLogTest, ALogFailureStopsFurtherCommits) {
  for (const bool at_sync : {false, true}) {
    SCOPED_TRACE(at_sync ? "sync fails" : "append fails");
    ControlledLog log;
    (at_sync ? log.fail_sync : log.fail_append) = true;
    TransactionManager manager(&log);
    VersionedTable table;
    auto w = manager.begin();
    w->put(table, "k", "v");
    EXPECT_EQ(manager.commit(*w).code(), StatusCode::kCommitOutcomeUnknown);
    EXPECT_TRUE(manager.failed());
    EXPECT_EQ(manager.visible_ts(), kNoTimestamp);  // never published
    EXPECT_EQ(w->commit_timestamp(), kNoTimestamp);  // not reported as committed
    EXPECT_EQ(w->serialization_timestamp(), kNoTimestamp);
    auto next = manager.begin();
    next->put(table, "j", "v");
    EXPECT_EQ(manager.commit(*next).code(), StatusCode::kIoError);
    // Each begun transaction ends in one counter: both failed commits count.
    EXPECT_EQ(manager.metrics().get(Counter::kCommitsFailed), 2u);
    EXPECT_EQ(manager.metrics().get(Counter::kReadWriteCommits), 0u);
  }
}

// An autocommit statement that conflicts with a commit accepted but not yet
// durable waits until it is published before its one retry: the retry's
// snapshot then sees it, so the retry succeeds (without the wait it would
// conflict again and fail).
TEST(CommitLogTest, AnAutocommitRetryWaitsForTheConflictingCommit) {
  if (!test_points::enabled()) GTEST_SKIP() << "test points are compiled out";
  ControlledLog log;
  TransactionManager manager(&log);
  VersionedTable table;
  log.hold_sync = true;
  std::thread committer([&] {
    auto w = manager.begin();
    w->put(table, "k", "theirs");
    EXPECT_TRUE(manager.commit(*w).ok());
  });
  log.wait_for_sync();
  ConnectionOptions options;
  options.max_autocommit_retries = 1;
  options.timeout = std::chrono::seconds(30);
  Connection connection(manager, options);
  // Released when the first attempt has conflicted (the held commit cannot
  // finish before): the retry must wait for it, whatever the timing.
  std::atomic<bool> released{false};
  test_points::ScopedHandler release_after_conflict("transaction.transaction_manager.commit.finished", [&] {
    if (!released.exchange(true)) log.release();
  });
  int attempts = 0;
  const Status status = connection.execute([&](StatementContext& ctx) -> Status {
    ++attempts;
    const Result<Lookup> found = ctx.get(table, "k");
    if (!found.ok()) return found.status();
    return ctx.put(table, "k", found.value().found ? "after theirs" : "before theirs");
  });
  committer.join();
  EXPECT_TRUE(status.ok()) << status.to_string();
  EXPECT_EQ(attempts, 2);
  auto r = manager.begin();
  EXPECT_EQ(r->get(table, "k").value().value, "after theirs");
}

// The statement timeout bounds the wait for a commit to become durable: an
// insert of a key from a commit whose sync hangs gets BUSY_TIMEOUT, in an
// autocommit statement and in an explicit transaction.
TEST(CommitLogTest, TheStatementTimeoutBoundsWaitsForDurability) {
  ControlledLog log;
  TransactionManager manager(&log);
  VersionedTable table;
  log.hold_sync = true;
  std::thread committer([&] {
    auto w = manager.begin();
    w->put(table, "k", "theirs");
    EXPECT_TRUE(manager.commit(*w).ok());
  });
  log.wait_for_sync();
  ConnectionOptions options;
  options.timeout = std::chrono::milliseconds(50);
  Connection connection(manager, options);
  const auto insert_k = [&](StatementContext& ctx) { return ctx.insert(table, "k", "mine"); };
  const auto started = std::chrono::steady_clock::now();
  EXPECT_EQ(connection.execute(insert_k).code(), StatusCode::kBusyTimeout);
  EXPECT_TRUE(connection.begin().ok());
  EXPECT_EQ(connection.execute(insert_k).code(), StatusCode::kBusyTimeout);
  EXPECT_TRUE(connection.rollback().ok());
  // At COMMIT: a lost insert race with a commit not yet durable.
  EXPECT_TRUE(connection.begin().ok());
  EXPECT_TRUE(connection.execute([&](StatementContext& ctx) { return ctx.insert(table, "j", "mine"); }).ok());
  std::thread winner([&] {
    auto w = manager.begin();
    w->put(table, "j", "theirs");
    EXPECT_TRUE(manager.commit(*w).ok());
  });
  {
    std::unique_lock<std::mutex> guard(log.mutex);
    EXPECT_TRUE(log.changed.wait_for(guard, std::chrono::seconds(30), [&] { return log.syncs_started >= 2; }));
  }
  EXPECT_EQ(connection.commit().code(), StatusCode::kBusyTimeout);
  EXPECT_EQ(manager.metrics().get(Counter::kBusyTimeouts), 3u);  // the statements and the commit
  EXPECT_LT(std::chrono::steady_clock::now() - started, std::chrono::seconds(10));
  log.release();
  committer.join();
  winner.join();
}

// The wait ends with IO_ERROR when the log fails, not with a timeout.
TEST(CommitLogTest, AnAutocommitRetryStopsWhenTheLogFails) {
  ControlledLog log;
  TransactionManager manager(&log);
  VersionedTable table;
  log.hold_sync = true;
  log.fail_sync = true;
  std::thread committer([&] {
    auto w = manager.begin();
    w->put(table, "k", "theirs");
    EXPECT_EQ(manager.commit(*w).code(), StatusCode::kCommitOutcomeUnknown);
  });
  log.wait_for_sync();
  ConnectionOptions options;
  options.max_autocommit_retries = 5;
  options.timeout = std::chrono::seconds(30);
  Connection connection(manager, options);
  std::thread releaser([&] {
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    log.release();
  });
  const auto started = std::chrono::steady_clock::now();
  const Status status = connection.execute([&](StatementContext& ctx) -> Status {
    const Result<Lookup> found = ctx.get(table, "k");
    if (!found.ok()) return found.status();
    return ctx.put(table, "k", "mine");
  });
  committer.join();
  releaser.join();
  EXPECT_EQ(status.code(), StatusCode::kIoError);
  EXPECT_LT(std::chrono::steady_clock::now() - started, std::chrono::seconds(10));
}

// --- A database on MemoryVfs -----------------------------------------------------------

StorageOptions created(std::uint64_t autocheckpoint = 0) {
  StorageOptions o;
  o.create = true;
  o.new_page_size = 1024;
  o.pager.autocheckpoint_frames = autocheckpoint;
  return o;
}

std::unique_ptr<Database> open_db(Vfs& vfs, const std::string& path, StorageOptions options = StorageOptions()) {
  Result<std::unique_ptr<Database>> db = Database::open(vfs, path, options);
  if (!db.ok()) throw std::runtime_error("open: " + db.status().to_string());
  return std::move(db).value();
}

long long rows_of(Database& db, const std::string& name) {
  VersionedTable* t = db.table(name).value();
  auto txn = db.manager().begin();
  long long rows = 0;
  KeyRange range = KeyRange::all();
  for (;;) {
    const auto batch = txn->scan(*t, range, 100).value();
    rows += static_cast<long long>(batch.rows.size());
    if (!batch.more) break;
    range = range.resume_after(batch.resume_key);
  }
  db.manager().rollback(*txn);
  return rows;
}

// Every acknowledged commit survives a crash right after it (only what was
// synced survives), and the database reopens with them.
TEST(DatabaseTest, AcknowledgedCommitsSurviveACrash) {
  MemoryVfs vfs;
  {
    auto db = open_db(vfs, "/db/test.db", created());
    require_ok(db->create_table("t", "CREATE TABLE t(a INTEGER PRIMARY KEY, b TEXT)"), "create");
    VersionedTable* t = db->table("t").value();
    for (int c = 0; c < 10; ++c) {
      auto w = db->manager().begin();
      for (int i = 0; i < 20; ++i) w->put(*t, key(c * 20 + i + 1), record("v"));
      require_ok(db->manager().commit(*w), "commit");
    }
    vfs.crash(CrashMode::kLoseUnsynced);  // the database object is abandoned
  }
  auto db = open_db(vfs, "/db/test.db");
  EXPECT_EQ(rows_of(*db, "t"), 200);
}

// Closing checkpoints and deletes the WAL; reopening continues the row id
// counter after the largest row id; SQLite reads the closed file.
TEST(DatabaseTest, DataAndRowIdsSurviveARestart) {
  TempDir dir;
  const std::string path = dir.file("restart.db");
  OsVfs vfs;
  {
    auto db = open_db(vfs, path, created());
    require_ok(db->create_table("t", "CREATE TABLE t(a INTEGER PRIMARY KEY, b TEXT)"), "create");
    VersionedTable* t = db->table("t").value();
    auto w = db->manager().begin();
    for (int i = 0; i < 50; ++i) require_ok(w->insert_with_new_rowid(*t, record("first")).status(), "insert");
    require_ok(db->manager().commit(*w), "commit");
    require_ok(db->close(), "close");
  }
  EXPECT_FALSE(std::filesystem::exists(path + "-wal"));
  {
    auto db = open_db(vfs, path);
    VersionedTable* t = db->table("t").value();
    auto w = db->manager().begin();
    const Result<std::int64_t> rowid = w->insert_with_new_rowid(*t, record("second"));
    ASSERT_TRUE(rowid.ok());
    EXPECT_EQ(rowid.value(), 51);  // after the largest, never a reused one
    require_ok(db->manager().commit(*w), "commit");
    EXPECT_EQ(rows_of(*db, "t"), 51);
  }
  OracleDb sqlite(path);
  EXPECT_EQ(sqlite.integrity_check(), "ok");
  EXPECT_EQ(sqlite.query("SELECT count(*) FROM t").at(0).at(0), "51");
  EXPECT_EQ(sqlite.query("SELECT b FROM t WHERE a = 51").at(0).at(0), "second");
}

// The automatic checkpoint runs between commits and keeps the WAL bounded;
// every row stays readable by both engines.
TEST(DatabaseTest, TheAutomaticCheckpointBoundsTheWal) {
  TempDir dir;
  const std::string path = dir.file("auto.db");
  OsVfs vfs;
  {
    auto db = open_db(vfs, path, created(30));
    require_ok(db->create_table("t", "CREATE TABLE t(a INTEGER PRIMARY KEY, b TEXT)"), "create");
    VersionedTable* t = db->table("t").value();
    std::uint64_t largest = 0;
    for (int c = 0; c < 60; ++c) {
      auto w = db->manager().begin();
      for (int i = 0; i < 10; ++i) w->put(*t, key(c * 10 + i + 1), record(std::string(80, 'x')));
      require_ok(db->manager().commit(*w), "commit");
      largest = std::max<std::uint64_t>(largest, db->pager().wal_uncheckpointed_frames());
    }
    EXPECT_LT(largest, 60u);
    EXPECT_EQ(rows_of(*db, "t"), 600);
  }
  OracleDb sqlite(path);
  EXPECT_EQ(sqlite.integrity_check(), "ok");
  EXPECT_EQ(sqlite.query("SELECT count(*) FROM t").at(0).at(0), "600");
}

// Many threads commit disjoint rows of two durable tables at once while
// readers scan and a thread checkpoints all along: every commit succeeds
// and the final state has every row, also after a restart. (TSan in CI.)
TEST(DatabaseTest, ConcurrentWritersAndReadersOnDurableTables) {
  MemoryVfs vfs;
  auto db = open_db(vfs, "/db/test.db", created());
  require_ok(db->create_table("t", "CREATE TABLE t(a INTEGER PRIMARY KEY, b TEXT)"), "create");
  require_ok(db->create_table("u", "CREATE TABLE u(a INTEGER PRIMARY KEY, b TEXT)"), "create");
  VersionedTable* t = db->table("t").value();
  VersionedTable* u = db->table("u").value();
  constexpr int kWriters = 6;
  constexpr int kCommits = 25;
  std::atomic<int> failures{0};
  std::atomic<bool> stop{false};
  std::atomic<int> bad_reads{0};
  std::vector<std::thread> threads;
  std::atomic<int> checkpoints{0};
  threads.emplace_back([&] {  // checkpoints between commits, all along
    while (!stop.load()) {
      if (db->checkpoint(checkpoints.load() % 2 == 0 ? CheckpointMode::kPassive : CheckpointMode::kTruncate).ok()) {
        checkpoints.fetch_add(1);
      }
      std::this_thread::yield();
    }
  });
  for (int r = 0; r < 2; ++r) {
    threads.emplace_back([&] {
      while (!stop.load()) {
        auto txn = db->manager().begin();
        KeyRange range = KeyRange::all();
        long long last = std::numeric_limits<long long>::min();
        for (;;) {
          const auto batch = txn->scan(*t, range, 37);
          if (!batch.ok()) {
            bad_reads.fetch_add(1);
            break;
          }
          for (const auto& row : batch.value().rows) {
            const long long rowid = decode_rowid(row.key).value();
            if (rowid <= last) bad_reads.fetch_add(1);
            last = rowid;
          }
          if (!batch.value().more) break;
          range = range.resume_after(batch.value().resume_key);
        }
        db->manager().rollback(*txn);
      }
    });
  }
  for (int w = 0; w < kWriters; ++w) {
    threads.emplace_back([&, w] {
      for (int c = 0; c < kCommits; ++c) {
        auto txn = db->manager().begin();
        const std::int64_t base = (w * kCommits + c) * 4 + 1;
        for (int i = 0; i < 4; ++i) {
          txn->put(*t, key(base + i), record("t" + std::to_string(w)));
          txn->put(*u, key(base + i), record("u" + std::to_string(w)));
        }
        if (!db->manager().commit(*txn).ok()) failures.fetch_add(1);
      }
    });
  }
  for (std::size_t i = 3; i < threads.size(); ++i) threads[i].join();
  stop.store(true);
  for (std::size_t i = 0; i < 3; ++i) threads[i].join();
  EXPECT_GT(checkpoints.load(), 0);
  EXPECT_EQ(failures.load(), 0);
  EXPECT_EQ(bad_reads.load(), 0);
  EXPECT_EQ(rows_of(*db, "t"), kWriters * kCommits * 4);
  EXPECT_EQ(rows_of(*db, "u"), kWriters * kCommits * 4);

  require_ok(db->close(), "close");
  vfs.crash(CrashMode::kLoseUnsynced);
  auto reopened = open_db(vfs, "/db/test.db");
  EXPECT_EQ(rows_of(*reopened, "t"), kWriters * kCommits * 4);
}

// --- Races found by the M3-13 audit ----------------------------------------------------

// Runs `body` on a new thread and parks it at the first hit of `point` on
// that thread, until release() (or the destructor) lets it go on.
class ParkedReader {
 public:
  ParkedReader(const char* point, std::function<void()> body)
      : handler_(point, [this] {
          if (std::this_thread::get_id() != id_.load()) return;
          std::unique_lock<std::mutex> lock(mutex_);
          if (parked_) return;  // park once
          parked_ = true;
          changed_.notify_all();
          changed_.wait(lock, [this] { return released_; });
        }) {
    thread_ = std::thread([this, body] {
      {
        std::unique_lock<std::mutex> lock(mutex_);
        changed_.wait(lock, [this] { return started_; });
      }
      body();
    });
    id_.store(thread_.get_id());
    std::lock_guard<std::mutex> lock(mutex_);
    started_ = true;
    changed_.notify_all();
  }
  ~ParkedReader() { join(); }
  // Whether the thread parked within `timeout`.
  bool wait_parked(std::chrono::milliseconds timeout) {
    std::unique_lock<std::mutex> lock(mutex_);
    return changed_.wait_for(lock, timeout, [this] { return parked_; });
  }
  void release() {
    std::lock_guard<std::mutex> lock(mutex_);
    released_ = true;
    changed_.notify_all();
  }
  void join() {
    release();
    if (thread_.joinable()) thread_.join();
  }

 private:
  std::mutex mutex_;
  std::condition_variable changed_;
  bool started_ = false;
  bool parked_ = false;
  bool released_ = false;
  std::atomic<std::thread::id> id_{};
  test_points::ScopedHandler handler_;
  std::thread thread_;
};

// A commit that fails after writing one table's base drops its pages while
// no reader of that table is inside them: a reader that comes after the
// write either waits for the drop or (before the fix) is parked inside the
// new pages, which the drop takes away (a page beyond the database: CORRUPT).
TEST(DatabaseTest, AFailedCommitDropsItsPagesUnderNoReader) {
  if (!test_points::enabled()) GTEST_SKIP() << "test points are compiled out";
  MemoryVfs vfs;
  auto db = open_db(vfs, "/db/test.db", created());
  require_ok(db->create_table("t", "CREATE TABLE t(a INTEGER PRIMARY KEY, b TEXT)"), "create");
  require_ok(db->create_table("u", "CREATE TABLE u(a INTEGER PRIMARY KEY, b TEXT)"), "create");
  VersionedTable* t = db->table("t").value();  // opened first: the lower id, prepared first
  VersionedTable* u = db->table("u").value();
  {
    auto w = db->manager().begin();
    w->put(*t, key(1), record("committed"));
    require_ok(db->manager().commit(*w), "commit");
  }
  auto reader_txn = db->manager().begin();  // sees row 1 only
  Status read_status = Status::Ok();
  std::size_t rows_read = 0;
  std::unique_ptr<ParkedReader> reader;
  int prepares = 0;
  bool parked_inside = false;
  {
    test_points::ScopedHandler start_reader("storage.versioned_table.prepare_install.before_latch", [&] {
      if (++prepares != 2) return;  // t's base is written; u's write fails next
      reader = std::make_unique<ParkedReader>("storage.durable_table.scan.row", [&] {
        const auto batch = reader_txn->scan(*t, KeyRange::all(), 1000);
        read_status = batch.ok() ? batch.value().error : batch.status();
        if (batch.ok()) rows_read = batch.value().rows.size();
      });
      // Fixed: the reader waits for t's latch and does not park here.
      parked_inside = reader->wait_parked(std::chrono::milliseconds(300));
    });
    auto w = db->manager().begin();
    for (int i = 2; i <= 200; ++i) w->put(*t, key(i), record(std::string(100, 'x')));  // splits t
    w->put(*u, key(1), "not a record");
    EXPECT_EQ(db->manager().commit(*w).code(), StatusCode::kMisuse);
  }
  ASSERT_NE(reader, nullptr);
  reader->join();
  EXPECT_FALSE(parked_inside) << "a reader was inside the failed commit's pages";
  EXPECT_TRUE(read_status.ok()) << read_status.to_string();
  EXPECT_EQ(rows_read, 1u);
  db->manager().rollback(*reader_txn);
  EXPECT_EQ(rows_of(*db, "t"), 1);
}

// The same when the failing write is in the table itself, after earlier
// writes split it: the half-written tree is dropped under its latch.
TEST(DatabaseTest, AHalfWrittenBaseIsDroppedUnderNoReader) {
  if (!test_points::enabled()) GTEST_SKIP() << "test points are compiled out";
  MemoryVfs vfs;
  auto db = open_db(vfs, "/db/test.db", created());
  require_ok(db->create_table("t", "CREATE TABLE t(a INTEGER PRIMARY KEY, b TEXT)"), "create");
  VersionedTable* t = db->table("t").value();
  {
    auto w = db->manager().begin();
    w->put(*t, key(1), record("committed"));
    require_ok(db->manager().commit(*w), "commit");
  }
  auto reader_txn = db->manager().begin();
  Status read_status = Status::Ok();
  std::size_t rows_read = 0;
  std::unique_ptr<ParkedReader> reader;
  bool parked_inside = false;
  {
    test_points::ScopedHandler start_reader("transaction.transaction_manager.commit.prepare_failed", [&] {
      reader = std::make_unique<ParkedReader>("storage.durable_table.scan.row", [&] {
        const auto batch = reader_txn->scan(*t, KeyRange::all(), 1000);
        read_status = batch.ok() ? batch.value().error : batch.status();
        if (batch.ok()) rows_read = batch.value().rows.size();
      });
      parked_inside = reader->wait_parked(std::chrono::milliseconds(300));
    });
    auto w = db->manager().begin();
    for (int i = 2; i <= 200; ++i) w->put(*t, key(i), record(std::string(100, 'x')));  // splits t
    w->put(*t, key(201), "not a record");  // applied last (key order): fails after the splits
    EXPECT_EQ(db->manager().commit(*w).code(), StatusCode::kMisuse);
  }
  ASSERT_NE(reader, nullptr);
  reader->join();
  EXPECT_FALSE(parked_inside) << "a reader was inside the half-written tree";
  EXPECT_TRUE(read_status.ok()) << read_status.to_string();
  EXPECT_EQ(rows_read, 1u);
  db->manager().rollback(*reader_txn);
  EXPECT_EQ(rows_of(*db, "t"), 1);
}

// close() during a commit that is accepted but not yet synced waits for it
// (the commit syncs through the pager close() destroys); it then survives.
TEST(DatabaseTest, CloseWaitsForACommitInFlight) {
  if (!test_points::enabled()) GTEST_SKIP() << "test points are compiled out";
  MemoryVfs vfs;
  auto db = open_db(vfs, "/db/test.db", created());
  require_ok(db->create_table("t", "CREATE TABLE t(a INTEGER PRIMARY KEY, b TEXT)"), "create");
  VersionedTable* t = db->table("t").value();
  std::atomic<bool> closed{false};
  std::unique_ptr<std::thread> closer;
  {
    test_points::ScopedHandler close_now("transaction.transaction_manager.make_durable.before_sync", [&] {
      closer = std::make_unique<std::thread>([&] {
        EXPECT_TRUE(db->close().ok());
        closed = true;
      });
      std::this_thread::sleep_for(std::chrono::milliseconds(200));
      EXPECT_FALSE(closed.load()) << "closed under a commit in flight";
    });
    auto w = db->manager().begin();
    w->put(*t, key(1), record("in flight"));
    EXPECT_TRUE(db->manager().commit(*w).ok());
  }
  ASSERT_NE(closer, nullptr);
  closer->join();
  EXPECT_TRUE(closed.load());
  db.reset();
  vfs.crash(CrashMode::kLoseUnsynced);
  auto reopened = open_db(vfs, "/db/test.db");
  EXPECT_EQ(rows_of(*reopened, "t"), 1);
}

// close() returns only after an accepted commit's commit() returned (it
// still touches the manager after the sync: publishing, finishing the
// transaction, counters), so the database may be destroyed right after.
TEST(DatabaseTest, CloseReturnsOnlyAfterTheCommitCallReturned) {
  if (!test_points::enabled()) GTEST_SKIP() << "test points are compiled out";
  MemoryVfs vfs;
  auto db = open_db(vfs, "/db/test.db", created());
  require_ok(db->create_table("t", "CREATE TABLE t(a INTEGER PRIMARY KEY, b TEXT)"), "create");
  VersionedTable* t = db->table("t").value();
  std::mutex mutex;
  std::condition_variable changed;
  bool parked = false;
  bool released = false;
  std::atomic<std::thread::id> committer_id{};
  test_points::ScopedHandler park("transaction.transaction_manager.commit.finished", [&] {
    if (std::this_thread::get_id() != committer_id.load()) return;
    std::unique_lock<std::mutex> lock(mutex);
    parked = true;
    changed.notify_all();
    changed.wait_for(lock, std::chrono::seconds(30), [&] { return released; });
  });
  auto w = db->manager().begin();
  w->put(*t, key(1), record("x"));
  std::thread committer([&] {
    committer_id.store(std::this_thread::get_id());
    EXPECT_TRUE(db->manager().commit(*w).ok());
  });
  {
    std::unique_lock<std::mutex> lock(mutex);
    EXPECT_TRUE(changed.wait_for(lock, std::chrono::seconds(30), [&] { return parked; }));
  }
  std::atomic<bool> closed{false};
  std::thread closer([&] {
    EXPECT_TRUE(db->close().ok());
    closed = true;
  });
  std::this_thread::sleep_for(std::chrono::milliseconds(200));
  EXPECT_FALSE(closed.load()) << "close returned while commit() was still running";
  {
    std::lock_guard<std::mutex> lock(mutex);
    released = true;
    changed.notify_all();
  }
  committer.join();
  closer.join();
  EXPECT_TRUE(closed.load());
}

// table() that passed its closed check before close() ran finds the
// database closed (MISUSE) instead of a destroyed pager.
TEST(DatabaseTest, OpeningATableRacingCloseFindsItClosed) {
  if (!test_points::enabled()) GTEST_SKIP() << "test points are compiled out";
  MemoryVfs vfs;
  auto db = open_db(vfs, "/db/test.db", created());
  require_ok(db->create_table("t", "CREATE TABLE t(a INTEGER PRIMARY KEY, b TEXT)"), "create");
  test_points::ScopedHandler close_now("transaction.database.table.checked", [&] { EXPECT_TRUE(db->close().ok()); });
  EXPECT_EQ(db->table("t").status().code(), StatusCode::kMisuse);
}

// A WAL sync that throws fails the WAL like a failed sync: that commit's
// outcome is unknown, and the next commit fails at once instead of waiting
// for a sync that never ends.
TEST(DatabaseTest, AWalSyncThatThrowsFailsTheWal) {
  if (!test_points::enabled()) GTEST_SKIP() << "test points are compiled out";
  MemoryVfs vfs;
  auto db = open_db(vfs, "/db/test.db", created());
  require_ok(db->create_table("t", "CREATE TABLE t(a INTEGER PRIMARY KEY, b TEXT)"), "create");
  VersionedTable* t = db->table("t").value();
  {
    test_points::ScopedHandler throwing("storage.wal.sync.leading", [] { throw std::bad_alloc(); });
    auto w = db->manager().begin();
    w->put(*t, key(1), record("x"));
    EXPECT_EQ(db->manager().commit(*w).code(), StatusCode::kCommitOutcomeUnknown);
  }
  EXPECT_TRUE(db->manager().failed());
  auto done = std::make_shared<std::atomic<bool>>(false);
  Pager* pager = &db->pager();
  std::thread next([pager, done] {
    EXPECT_EQ(pager->sync().code(), StatusCode::kIoError);  // not stuck behind the throw
    done->store(true);
  });
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
  while (!done->load() && std::chrono::steady_clock::now() < deadline) std::this_thread::yield();
  if (done->load()) {
    next.join();
  } else {
    ADD_FAILURE() << "a sync waits for the one that threw";
    next.detach();
    db.release();  // the stuck thread still uses it
  }
}

// --- Gate M3: other processes and SQLite after a crash (M3-16) ----------------------------

// Run in a child process by the next test: opens the database named by
// SQLITE_MT_CHILD_OPEN ("busy:<path>" or "ok:<path>") and expects that.
TEST(DatabaseProcessTest, ChildOpensTheDatabase) {
  const std::string request = test_support::environment_value("SQLITE_MT_CHILD_OPEN");
  if (request.empty()) GTEST_SKIP() << "run by ASecondProcessIsRefusedWhileTheDatabaseIsOpen";
  const std::size_t colon = request.find(':');
  ASSERT_NE(colon, std::string::npos);
  const std::string expect = request.substr(0, colon);
  const std::string path = request.substr(colon + 1);
  OsVfs vfs;
  Result<std::unique_ptr<Database>> db = Database::open(vfs, path, StorageOptions());
  if (expect == "busy") {
    EXPECT_EQ(db.status().code(), StatusCode::kBusyTimeout) << db.status().to_string();
  } else {
    ASSERT_TRUE(db.ok()) << db.status().to_string();
    EXPECT_EQ(rows_of(*db.value(), "t"), 3);
    EXPECT_TRUE(db.value()->close().ok());
  }
  // Proves the child ran this test (gtest's 0 would also mean "skipped").
  test_support::exit_child(::testing::Test::HasFailure());
}

// A second sqlite-mt process cannot open a database another one has open
// (spec §11, Gate M3): it gets BUSY_TIMEOUT, and opens it once the first
// one closed it. The child is a new process of this test binary on every
// platform (not a fork), so only the operating system's lock can refuse it.
TEST(DatabaseProcessTest, ASecondProcessIsRefusedWhileTheDatabaseIsOpen) {
  TempDir dir;
  const std::string path = dir.file("shared.db");
  OsVfs vfs;
  auto db = open_db(vfs, path, created());
  require_ok(db->create_table("t", "CREATE TABLE t(a INTEGER PRIMARY KEY, b TEXT)"), "create");
  VersionedTable* t = db->table("t").value();
  {
    auto w = db->manager().begin();
    for (int i = 1; i <= 3; ++i) w->put(*t, key(i), record("v"));
    require_ok(db->manager().commit(*w), "commit");
  }
  const std::string child = "DatabaseProcessTest.ChildOpensTheDatabase";
  EXPECT_EQ(test_support::run_test_in_child(child, "SQLITE_MT_CHILD_OPEN", "busy:" + path), test_support::kChildPassed)
      << "the child opened a database this process holds";
  require_ok(db->close(), "close");
  EXPECT_EQ(test_support::run_test_in_child(child, "SQLITE_MT_CHILD_OPEN", "ok:" + path), test_support::kChildPassed)
      << "the child could not open the closed database";
}

// In one process, a second open of an open database gets BUSY_TIMEOUT too
// (through another OsVfs, or the same one), until the first is closed.
TEST(DatabaseTest, ASecondOpenInTheSameProcessGetsBusy) {
  TempDir dir;
  const std::string path = dir.file("twice.db");
  OsVfs first_vfs;
  auto db = open_db(first_vfs, path, created());
  require_ok(db->create_table("t", "CREATE TABLE t(a INTEGER PRIMARY KEY, b TEXT)"), "create");
  OsVfs other_vfs;
  EXPECT_EQ(Database::open(other_vfs, path, StorageOptions()).status().code(), StatusCode::kBusyTimeout);
  EXPECT_EQ(Database::open(first_vfs, path, StorageOptions()).status().code(), StatusCode::kBusyTimeout);
  StorageOptions read_only;
  read_only.read_only = true;
  EXPECT_EQ(Database::open(other_vfs, path, read_only).status().code(), StatusCode::kBusyTimeout);
  require_ok(db->close(), "close");
  auto again = open_db(other_vfs, path);
  EXPECT_TRUE(again->table("t").ok());
}
// The rows of t in a database, by rowid (the table must exist).
std::set<long long> rowids_of(Database& db) {
  std::set<long long> out;
  Result<VersionedTable*> t = db.table("t");
  if (!t.ok()) throw std::runtime_error("table t: " + t.status().to_string());
  auto r = db.manager().begin();
  KeyRange range = KeyRange::all();
  for (;;) {
    const auto batch = r->scan(*t.value(), range, 500).value();
    for (const auto& row : batch.rows) out.insert(decode_rowid(row.key).value());
    if (!batch.more) break;
    range = range.resume_after(batch.resume_key);
  }
  db.manager().rollback(*r);
  return out;
}

std::set<long long> sqlite_rowids(OracleDb& db) {
  std::set<long long> out;
  for (const auto& row : db.query("SELECT a FROM t")) out.insert(std::stoll(row.at(0)));
  return out;
}

// Crashes of the whole Database while four writers commit (each commit
// four rows), automatic checkpoints run every few frames and a thread
// checkpoints with TRUNCATE (WAL restarts). Each crash comes once a
// seed-chosen number of commits is acknowledged (a point in the run, not a
// time; the interleaving of the threads still varies from run to run).
// SQLite opens what the crash left (database file and WAL, recovering the
// WAL itself) and finds whole commits only, every acknowledged one and none
// never started; its integrity_check accepts the file. sqlite-mt recovers
// the same crashed files on its own (before SQLite checkpoints anything) and
// finds the same rows. In some crashes SQLite must find rows that only the
// WAL holds (the database file alone has fewer), so the WAL was really read.
TEST(DatabaseTest, SqliteRecoversTheWalOfACrashedDatabase) {
  TempDir dir;
  constexpr int kWriters = 4;
  constexpr int kCommits = 40;
  int recovered_commits = 0;
  int lost_unacknowledged = 0;  // started, not acknowledged, not recovered
  int cut_short = 0;            // crashes while a writer still had commits to make
  int from_the_wal = 0;         // crashes where the WAL held rows the file did not
  for (std::uint64_t seed = 1; seed <= 20; ++seed) {
    SCOPED_TRACE("seed " + std::to_string(seed));
    MemoryVfs vfs;
    std::vector<std::vector<int>> attempted(kWriters), acknowledged(kWriters);
    {
      auto db = open_db(vfs, "/db/test.db", created(5));
      require_ok(db->create_table("t", "CREATE TABLE t(a INTEGER PRIMARY KEY, b TEXT)"), "create");
      VersionedTable* t = db->table("t").value();
      std::atomic<bool> stop{false};
      std::atomic<int> acked{0};
      std::atomic<int> finished{0};  // writers done with all their commits
      std::vector<std::thread> threads;
      threads.emplace_back([&] {
        while (!stop.load()) {
          (void)db->checkpoint(CheckpointMode::kTruncate);
          std::this_thread::yield();
        }
      });
      for (int w = 0; w < kWriters; ++w) {
        threads.emplace_back([&, w] {
          for (int c = 0; c < kCommits && !stop.load(); ++c) {
            auto txn = db->manager().begin();
            const std::int64_t base = (w * kCommits + c) * 4 + 1;
            for (int i = 0; i < 4; ++i) txn->put(*t, key(base + i), record("w" + std::to_string(w)));
            attempted[static_cast<std::size_t>(w)].push_back(c);
            if (!db->manager().commit(*txn).ok()) return;  // after the crash: stale handles
            acknowledged[static_cast<std::size_t>(w)].push_back(c);
            acked.fetch_add(1);
          }
          finished.fetch_add(1);
        });
      }
      const int target = 1 + static_cast<int>((seed * 37) % (kWriters * kCommits * 3 / 4));
      const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
      while (acked.load() < target && finished.load() < kWriters && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::yield();
      }
      if (finished.load() < kWriters) ++cut_short;
      vfs.crash(CrashMode::kRandom, seed);  // power loss while they run
      stop = true;
      for (std::thread& thread : threads) thread.join();
      // The database object only fails from here: its handles are stale.
    }
    const std::string copy = dir.file("crashed" + std::to_string(seed) + ".db");
    test_support::copy_out(vfs, copy);
    const std::string alone = dir.file("alone" + std::to_string(seed) + ".db");
    std::filesystem::copy_file(copy, alone);  // the database file without its WAL
    // sqlite-mt recovers the crashed files first (SQLite checkpoints its
    // copy when it closes it).
    std::set<long long> by_us;
    {
      auto reopened = open_db(vfs, "/db/test.db");
      ASSERT_TRUE(reopened->table("t").ok()) << "the table, created and synced before the writers, is lost";
      by_us = rowids_of(*reopened);
    }
    std::set<long long> by_sqlite;
    {
      OracleDb sqlite(copy);  // recovers the WAL as SQLite does
      EXPECT_EQ(sqlite.integrity_check(), "ok");
      ASSERT_EQ(sqlite.query("SELECT count(*) FROM sqlite_schema WHERE name = 't'").at(0).at(0), "1");
      by_sqlite = sqlite_rowids(sqlite);
    }
    // The database file alone is only a lower bound: a crash in the middle
    // of a checkpoint leaves it with some pages new and some old, which is
    // consistent only together with the WAL (SQLite keeps the WAL until the
    // checkpoint is synced). Then SQLite may find it malformed, and it
    // counts as holding nothing.
    std::set<long long> without_wal;
    try {
      OracleDb sqlite(alone);
      if (sqlite.query("SELECT count(*) FROM sqlite_schema WHERE name = 't'").at(0).at(0) == "1") {
        without_wal = sqlite_rowids(sqlite);
      }
    } catch (const std::runtime_error&) {
      without_wal.clear();
    }
    if (by_sqlite.size() > without_wal.size()) ++from_the_wal;
    for (int w = 0; w < kWriters; ++w) {
      const auto& tried = attempted[static_cast<std::size_t>(w)];
      const auto& acks = acknowledged[static_cast<std::size_t>(w)];
      for (int c = 0; c < kCommits; ++c) {
        const std::int64_t base = (w * kCommits + c) * 4 + 1;
        int present = 0;
        for (int i = 0; i < 4; ++i) present += static_cast<int>(by_sqlite.count(base + i));
        EXPECT_TRUE(present == 0 || present == 4) << "commit " << w << "." << c << " is partly there";
        if (std::find(acks.begin(), acks.end(), c) != acks.end()) {
          EXPECT_EQ(present, 4) << "acknowledged commit " << w << "." << c << " lost";
        }
        const bool started = std::find(tried.begin(), tried.end(), c) != tried.end();
        if (!started) {
          EXPECT_EQ(present, 0) << "commit " << w << "." << c << " was never started";
        }
        if (present == 4) ++recovered_commits;
        if (present == 0 && started) ++lost_unacknowledged;
      }
    }
    EXPECT_EQ(by_us, by_sqlite) << "sqlite-mt and SQLite recover different rows";
    if (::testing::Test::HasFailure()) break;
  }
  std::cout << "[ crashes ] " << cut_short << " of 20 cut writers short, " << from_the_wal
            << " needed the WAL; " << recovered_commits << " commits recovered, " << lost_unacknowledged
            << " started but lost (none acknowledged)\n";
  EXPECT_GT(recovered_commits, 0) << "no commit reached the WAL before the crashes";
  EXPECT_GE(cut_short, 15) << "the crashes came after the writers were done";
  EXPECT_GT(from_the_wal, 0) << "no crash left rows that only the WAL held: the WAL was not tested";
}
// Group commit: while one sync runs, the commits appended meanwhile wait
// for it and the next sync covers them all. Three commits, the first sync
// held until the two others have appended: two syncs in all.
TEST(DatabaseTest, CommitsAppendedDuringASyncShareTheNext) {
  if (!test_points::enabled()) GTEST_SKIP() << "test points are compiled out";
  MemoryVfs vfs;
  auto db = open_db(vfs, "/db/test.db", created());
  require_ok(db->create_table("t", "CREATE TABLE t(a INTEGER PRIMARY KEY, b TEXT)"), "create");
  VersionedTable* t = db->table("t").value();
  const std::uint64_t frames_before = db->pager().wal_uncheckpointed_frames();
  std::atomic<int> leading{0};
  std::atomic<bool> others_appended{false};
  test_points::ScopedHandler hold("storage.wal.sync.leading", [&] {
    if (leading.fetch_add(1) != 0) return;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
    while (!others_appended.load() && std::chrono::steady_clock::now() < deadline) std::this_thread::yield();
  });
  const std::uint64_t syncs_before = vfs.operation_count(VfsOp::kSync);
  const auto commit_one = [&](int rowid) {
    auto txn = db->manager().begin();
    txn->put(*t, key(rowid), record("x"));
    EXPECT_TRUE(db->manager().commit(*txn).ok());
  };
  std::thread first([&] { commit_one(1); });
  const auto started = std::chrono::steady_clock::now() + std::chrono::seconds(30);
  while (leading.load() == 0 && std::chrono::steady_clock::now() < started) std::this_thread::yield();
  EXPECT_NE(leading.load(), 0) << "the first sync never ran";  // the first sync is running
  std::thread second([&] { commit_one(2); });
  std::thread third([&] { commit_one(3); });
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
  while (db->pager().wal_uncheckpointed_frames() < frames_before + 3 && std::chrono::steady_clock::now() < deadline) {
    std::this_thread::yield();
  }
  others_appended.store(true);
  first.join();
  second.join();
  third.join();
  EXPECT_EQ(vfs.operation_count(VfsOp::kSync) - syncs_before, 2u);
  EXPECT_EQ(rows_of(*db, "t"), 3);
}

// A WAL sync that fails through the real stack: that commit's outcome is
// unknown and every later one fails with IO_ERROR.
TEST(DatabaseTest, AFailedWalSyncStopsFurtherCommits) {
  MemoryVfs vfs;
  auto db = open_db(vfs, "/db/test.db", created());
  require_ok(db->create_table("t", "CREATE TABLE t(a INTEGER PRIMARY KEY, b TEXT)"), "create");
  VersionedTable* t = db->table("t").value();
  vfs.fail_operation(VfsOp::kSync, 1, Status(StatusCode::kIoError, "injected"));
  auto w = db->manager().begin();
  w->put(*t, key(1), record("x"));
  EXPECT_EQ(db->manager().commit(*w).code(), StatusCode::kCommitOutcomeUnknown);
  auto next = db->manager().begin();
  next->put(*t, key(2), record("y"));
  EXPECT_EQ(db->manager().commit(*next).code(), StatusCode::kIoError);
  EXPECT_EQ(db->create_table("u", "CREATE TABLE u(a)").code(), StatusCode::kIoError);
}

// A fault at every write of a run of commits through a Database (failed or
// torn), then a crash with random survival: the reopened database has every
// acknowledged commit and no partial one.
TEST(DatabaseTest, FaultsAtEveryWriteKeepAcknowledgedCommits) {
  std::uint64_t writes = 0;
  std::function<void()> crash = [] {};
  const auto run = [&crash](MemoryVfs& vfs, int* acknowledged) {
    *acknowledged = 0;
    auto db = Database::open(vfs, "/db/test.db", created());
    if (!db.ok()) return crash();
    if (!db.value()->create_table("t", "CREATE TABLE t(a INTEGER PRIMARY KEY, b TEXT)").ok()) return crash();
    Result<VersionedTable*> t = db.value()->table("t");
    if (!t.ok()) return crash();
    for (int c = 1; c <= 5; ++c) {
      auto txn = db.value()->manager().begin();
      for (int i = 0; i < 15; ++i) txn->put(*t.value(), key(c * 100 + i), record(std::string(c == 3 ? 900 : 40, 'x')));
      if (!db.value()->manager().commit(*txn).ok()) break;
      *acknowledged = c;
    }
    crash();  // with the database still open, not closed
  };
  {
    MemoryVfs vfs;
    int acknowledged = 0;
    crash = [] {};
    run(vfs, &acknowledged);
    ASSERT_EQ(acknowledged, 5);
    writes = vfs.operation_count(VfsOp::kWrite);
  }
  for (std::uint64_t k = 1; k <= writes; ++k) {
    for (const int fault : {0, 1, 2}) {  // write failed, write torn, sync failed
      SCOPED_TRACE("operation " + std::to_string(k) + " fault " + std::to_string(fault));
      MemoryVfs vfs;
      if (fault == 1) {
        vfs.tear_write(k, 600);
      } else {
        vfs.fail_operation(fault == 0 ? VfsOp::kWrite : VfsOp::kSync, k, Status(StatusCode::kIoError, "injected"));
      }
      int acknowledged = 0;
      crash = [&vfs, k, fault] { vfs.crash(CrashMode::kRandom, k * 3 + static_cast<std::uint64_t>(fault)); };
      run(vfs, &acknowledged);
      if (!vfs.exists("/db/test.db").value()) {
        EXPECT_EQ(acknowledged, 0);
        continue;
      }
      Result<std::unique_ptr<Database>> db = Database::open(vfs, "/db/test.db");
      ASSERT_TRUE(db.ok()) << db.status().to_string();
      Result<VersionedTable*> t = db.value()->table("t");
      if (!t.ok()) {
        EXPECT_EQ(acknowledged, 0);
        continue;
      }
      const long long rows = rows_of(*db.value(), "t");
      EXPECT_EQ(rows % 15, 0);  // whole commits only
      EXPECT_GE(rows, acknowledged * 15LL);
    }
  }
}

// Durable tables get fresh table ids, never derived from root pages (SQLite
// reuses a freed root page at once, so a dropped and a created table could
// share one within a transaction).
TEST(DatabaseTest, TableIdsAreNotRootPages) {
  MemoryVfs vfs;
  auto db = open_db(vfs, "/db/test.db", created());
  require_ok(db->create_table("t", "CREATE TABLE t(a INTEGER PRIMARY KEY, b TEXT)"), "create");
  require_ok(db->create_table("u", "CREATE TABLE u(a INTEGER PRIMARY KEY, b TEXT)"), "create");
  VersionedTable* t = db->table("t").value();
  VersionedTable* u = db->table("u").value();
  EXPECT_GE(t->id(), kFirstAutoTableId);
  EXPECT_GE(u->id(), kFirstAutoTableId);
  EXPECT_NE(t->id(), u->id());
  EXPECT_EQ(db->table("T").value(), t);  // the same object, by name without case
}

// Autocommit increments of one counter row from several connections: they
// conflict, retry after waiting until the commit they conflicted with is
// visible (which now follows its sync), and no increment is lost.
TEST(DatabaseTest, AutocommitRetriesWaitForVisibilityThroughConnections) {
  MemoryVfs vfs;
  auto db = open_db(vfs, "/db/test.db", created());
  require_ok(db->create_table("c", "CREATE TABLE c(a INTEGER PRIMARY KEY, b TEXT)"), "create");
  VersionedTable* c = db->table("c").value();
  {
    auto w = db->manager().begin();
    w->put(*c, key(1), record("0"));
    require_ok(db->manager().commit(*w), "seed");
  }
  constexpr int kThreads = 4;
  constexpr int kIncrements = 25;
  std::atomic<int> failures{0};
  std::vector<std::thread> threads;
  for (int i = 0; i < kThreads; ++i) {
    threads.emplace_back([&] {
      ConnectionOptions options;
      options.max_autocommit_retries = 1000;
      options.timeout = std::chrono::seconds(60);
      Connection connection(db->manager(), options);
      for (int n = 0; n < kIncrements; ++n) {
        const Status status = connection.execute([&](StatementContext& ctx) -> Status {
          const Result<Lookup> current = ctx.get(*c, key(1));
          if (!current.ok()) return current.status();
          const int value = std::stoi(text_of(current.value().value));
          return ctx.put(*c, key(1), record(std::to_string(value + 1)));
        });
        if (!status.ok()) failures.fetch_add(1);
      }
    });
  }
  for (std::thread& t : threads) t.join();
  EXPECT_EQ(failures.load(), 0);
  auto r = db->manager().begin();
  EXPECT_EQ(text_of(r->get(*c, key(1)).value().value), std::to_string(kThreads * kIncrements));
  EXPECT_GT(db->manager().metrics().get(Counter::kConflicts), 0u);  // they did conflict
}

// DDL whose WAL sync fails leaves the database as a failed commit does:
// every later commit gets IO_ERROR.
TEST(DatabaseTest, ADdlWhoseSyncFailsStopsFurtherCommits) {
  MemoryVfs vfs;
  auto db = open_db(vfs, "/db/test.db", created());
  require_ok(db->create_table("t", "CREATE TABLE t(a INTEGER PRIMARY KEY, b TEXT)"), "create");
  VersionedTable* t = db->table("t").value();
  vfs.fail_operation(VfsOp::kSync, 1, Status(StatusCode::kIoError, "injected"));  // the next DDL's sync
  EXPECT_FALSE(db->create_table("u", "CREATE TABLE u(a INTEGER PRIMARY KEY, b TEXT)").ok());
  EXPECT_TRUE(db->manager().failed());
  auto w = db->manager().begin();
  w->put(*t, key(1), record("x"));
  EXPECT_EQ(db->manager().commit(*w).code(), StatusCode::kIoError);
}

// A database opened read-only has nothing to commit to.
TEST(DatabaseTest, AReadOnlyDatabaseRefusesCommits) {
  TempDir dir;
  const std::string path = dir.file("ro.db");
  {
    OracleDb sqlite(path);
    sqlite.exec("CREATE TABLE t(a INTEGER PRIMARY KEY, b TEXT); INSERT INTO t VALUES (1, 'x');");
  }
  OsVfs vfs;
  StorageOptions read_only;
  read_only.read_only = true;
  auto db = open_db(vfs, path, read_only);
  EXPECT_EQ(rows_of(*db, "t"), 1);
  VersionedTable* t = db->table("t").value();
  auto w = db->manager().begin();
  w->put(*t, key(2), record("y"));
  EXPECT_EQ(db->manager().commit(*w).code(), StatusCode::kUnsupported);
  EXPECT_EQ(db->create_table("u", "CREATE TABLE u(a)").code(), StatusCode::kUnsupported);
}

}  // namespace
}  // namespace sqlite_mt
