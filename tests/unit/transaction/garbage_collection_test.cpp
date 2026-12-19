// Garbage collection and long-reader limits (roadmap M2-8; ADR-0001
// "Garbage collection" and "Long-running readers"; FR-TX-08, INV-05).

#include "transaction/transaction_manager.h"

#include "core/test_points.h"
#include "storage/versioned_table.h"

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstddef>
#include <memory>
#include <optional>
#include <string>
#include <thread>
#include <vector>

namespace sqlite_mt {
namespace {

using namespace std::chrono_literals;

StagedWrites put_one(const std::string& key, const std::string& value) {
  StagedWrites writes;
  writes.put(key, value);
  return writes;
}

StagedWrites erase_one(const std::string& key) {
  StagedWrites writes;
  writes.erase(key);
  return writes;
}

void seed(TransactionManager& manager, VersionedTable& table, const std::string& key,
          const std::string& value) {
  auto txn = manager.begin();
  txn->put(table, key, value);
  ASSERT_TRUE(manager.commit(*txn).ok());
}

std::string read_committed(TransactionManager& manager, VersionedTable& table,
                           const std::string& key) {
  auto txn = manager.begin();
  const Lookup lookup = txn->get(table, key).value();
  manager.rollback(*txn);
  return lookup.found ? lookup.value : "<absent>";
}

// Waits (bounded) for `flag`; returns whether it was set.
bool wait_for(const std::atomic<bool>& flag) {
  const auto deadline = std::chrono::steady_clock::now() + 3s;
  while (!flag.load() && std::chrono::steady_clock::now() < deadline) {
    std::this_thread::sleep_for(1ms);
  }
  return flag.load();
}

// Parks the thread that hits it (once) until released; for test points.
// `timed_out` records that the parked thread gave up waiting, i.e. that the
// interleaving the test meant to force did not happen.
struct Park {
  std::atomic<bool> parked{false};
  std::atomic<bool> released{false};
  std::atomic<bool> timed_out{false};
  std::atomic<int> hits{0};
  void operator()() {
    if (++hits != 1) return;
    parked = true;
    const auto deadline = std::chrono::steady_clock::now() + 10s;
    while (!released.load()) {
      if (std::chrono::steady_clock::now() >= deadline) {
        timed_out = true;
        return;
      }
      std::this_thread::yield();
    }
  }
};

// Releases the park and joins the thread however the test ends, so a
// failed ASSERT reports a failure instead of terminating the binary.
struct JoinGuard {
  Park& park;
  std::thread& thread;
  ~JoinGuard() {
    park.released = true;
    if (thread.joinable()) thread.join();
  }
};

// --- VersionedTable::collect --------------------------------------------------

TEST(VersionedTableCollectTest, KeepsTheNewestVersionAtOrBelowTheHorizonAndAllNewer) {
  VersionedTable table;
  table.install(put_one("k", "v1"), 1);
  table.install(put_one("k", "v2"), 2);
  table.install(put_one("k", "v3"), 3);
  ASSERT_EQ(table.version_count("k"), 3u);

  const VersionedTable::CollectBatch batch = table.collect(2, std::nullopt, 10);
  EXPECT_EQ(batch.versions_freed, 1u);  // v1
  EXPECT_FALSE(batch.more);
  EXPECT_EQ(table.version_count("k"), 2u);
  EXPECT_EQ(table.get("k", 2).value, "v2");
  EXPECT_EQ(table.get("k", 3).value, "v3");

  (void)table.collect(3, std::nullopt, 10);
  EXPECT_EQ(table.version_count("k"), 1u);
  EXPECT_EQ(table.get("k", 3).value, "v3");
  EXPECT_EQ(table.old_version_bytes(), 0u);
}

TEST(VersionedTableCollectTest, AHorizonBelowEveryVersionFreesNothing) {
  VersionedTable table;
  table.install(put_one("k", "v5"), 5);
  table.install(put_one("k", "v6"), 6);
  const VersionedTable::CollectBatch batch = table.collect(4, std::nullopt, 10);
  EXPECT_EQ(batch.versions_freed, 0u);
  EXPECT_EQ(table.version_count("k"), 2u);
}

// A tombstone at or below the horizon reads as "absent" for every snapshot
// that can still read, so the whole key goes; above the horizon it stays.
TEST(VersionedTableCollectTest, ATombstoneAtOrBelowTheHorizonRemovesTheKey) {
  VersionedTable table;
  table.install(put_one("k", "v1"), 1);
  table.install(erase_one("k"), 2);
  table.install(put_one("other", "x"), 3);

  (void)table.collect(1, std::nullopt, 10);
  EXPECT_EQ(table.version_count("k"), 2u);  // a snapshot at 1 still sees v1
  EXPECT_EQ(table.get("k", 1).value, "v1");

  const VersionedTable::CollectBatch batch = table.collect(2, std::nullopt, 10);
  EXPECT_EQ(batch.versions_freed, 2u);
  EXPECT_EQ(table.version_count("k"), 0u);
  EXPECT_EQ(table.key_count(), 1u);
  EXPECT_FALSE(table.get("k", 3).found);
  EXPECT_EQ(table.newest_accepted("k").state, VersionState::kAbsent);
  EXPECT_EQ(table.get("other", 3).value, "x");  // live keys stay
  EXPECT_EQ(table.old_version_bytes(), 0u);
}

// A key whose only version is a tombstone above the horizon (a blind
// delete of an absent key) stays: snapshots older than it still validate
// their writes against its CTS (step 3).
TEST(VersionedTableCollectTest, ATombstoneAboveTheHorizonStays) {
  VersionedTable table;
  table.install(erase_one("k"), 5);
  (void)table.collect(4, std::nullopt, 10);
  EXPECT_EQ(table.version_count("k"), 1u);
  EXPECT_EQ(table.newest_accepted("k").cts, 5u);
}

// A live single version is never removed, however old.
TEST(VersionedTableCollectTest, ALiveNewestVersionIsKept) {
  VersionedTable table;
  table.install(put_one("k", "v1"), 1);
  (void)table.collect(100, std::nullopt, 10);
  EXPECT_EQ(table.version_count("k"), 1u);
  EXPECT_EQ(table.get("k", 100).value, "v1");
}

TEST(VersionedTableCollectTest, BatchesVisitAtMostTheGivenNumberOfKeys) {
  VersionedTable table;
  for (const char* key : {"a", "b", "c", "d", "e"}) {
    table.install(put_one(key, "old"), table.key_count() * 2 + 1);
    table.install(put_one(key, "new"), table.key_count() * 2);
  }
  std::optional<std::string> resume;
  std::vector<std::size_t> visited;
  std::size_t freed = 0;
  for (;;) {
    const VersionedTable::CollectBatch batch = table.collect(100, resume, 2);
    visited.push_back(batch.keys_visited);
    freed += batch.versions_freed;
    if (!batch.more) break;
    resume = batch.resume_key;
  }
  EXPECT_EQ(visited, (std::vector<std::size_t>{2, 2, 1}));
  EXPECT_EQ(freed, 5u);
  for (const char* key : {"a", "b", "c", "d", "e"}) {
    EXPECT_EQ(table.version_count(key), 1u) << key;
    EXPECT_EQ(table.get(key, 100).value, "new") << key;
  }
}

// old_version_bytes counts each value that is no longer the newest of its
// key, plus a fixed overhead per version; the difference between two tables
// that differ only in an old value's size is that size.
TEST(VersionedTableCollectTest, OldVersionBytesCountValueSizes) {
  VersionedTable small;
  VersionedTable large;
  EXPECT_EQ(small.old_version_bytes(), 0u);
  small.install(put_one("k", ""), 1);
  large.install(put_one("k", std::string(10, 'x')), 1);
  EXPECT_EQ(small.old_version_bytes(), 0u);  // the newest version is not old
  small.install(put_one("k", "new"), 2);
  large.install(put_one("k", "new"), 2);
  EXPECT_GT(small.old_version_bytes(), 0u);
  EXPECT_EQ(large.old_version_bytes(), small.old_version_bytes() + 10);

  const VersionedTable::CollectBatch batch = large.collect(2, std::nullopt, 10);
  EXPECT_EQ(batch.bytes_freed, small.old_version_bytes() + 10);
  EXPECT_EQ(large.old_version_bytes(), 0u);
}

TEST(VersionedTableCollectTest, AnExpiredReaderGetsNoData) {
  VersionedTable table;
  table.install(put_one("k", "v1"), 1);
  StagedWrites own = put_one("mine", "x");
  std::atomic<bool> expired{false};
  EXPECT_TRUE(table.get("k", 1, &expired).found);
  expired = true;
  const Lookup lookup = table.get("k", 1, &expired);
  EXPECT_TRUE(lookup.expired);
  EXPECT_FALSE(lookup.found);
  EXPECT_TRUE(table.get("mine", 1, own, &expired).expired);  // own writes too
  const VersionedTable::ScanBatch batch = table.scan(KeyRange::all(), 1, 10, &expired);
  EXPECT_TRUE(batch.expired);
  EXPECT_TRUE(batch.rows.empty());
}

using VersionedTableCollectDeathTest = ::testing::Test;

TEST_F(VersionedTableCollectDeathTest, BatchSizeMustBePositive) {
  VersionedTable table;
  EXPECT_DEATH((void)table.collect(1, std::nullopt, 0), "collect batch size must be positive");
}

// --- TransactionManager::collect_garbage -----------------------------------------

// An old reader keeps seeing its snapshot while writers commit and GC runs;
// once it ends, the next run returns the memory.
TEST(GarbageCollectionTest, AnOldReaderKeepsItsSnapshotAndMemoryReturnsAfterItEnds) {
  TransactionManager manager;
  VersionedTable table;
  seed(manager, table, "k", "v1");
  seed(manager, table, "gone", "x");
  auto reader = manager.begin();  // snapshot 2
  seed(manager, table, "k", "v2");
  seed(manager, table, "k", "v3");
  {
    auto txn = manager.begin();
    txn->erase(table, "gone");
    ASSERT_TRUE(manager.commit(*txn).ok());
  }

  GcStats stats = manager.collect_garbage({&table});
  EXPECT_EQ(stats.horizon, 2u);
  EXPECT_EQ(stats.versions_freed, 0u);
  EXPECT_EQ(reader->get(table, "k").value().value, "v1");
  EXPECT_EQ(reader->get(table, "gone").value().value, "x");
  EXPECT_GT(stats.old_version_bytes, 0u);

  manager.rollback(*reader);
  stats = manager.collect_garbage({&table});
  EXPECT_EQ(stats.horizon, 5u);
  EXPECT_EQ(stats.versions_freed, 4u);  // v1, v2, and both versions of "gone"
  EXPECT_EQ(stats.old_version_bytes, 0u);
  EXPECT_EQ(table.old_version_bytes(), 0u);
  EXPECT_EQ(table.version_count("k"), 1u);
  EXPECT_EQ(table.key_count(), 1u);
  EXPECT_EQ(read_committed(manager, table, "k"), "v3");
  EXPECT_EQ(stats.registrations_expired, 0u);
}

// The lag limit expires a snapshot that is too many commits behind; its
// next read, scan or insert fails with SNAPSHOT_TOO_OLD and never returns
// rows, and its versions are reclaimed. A newer snapshot is unaffected.
TEST(GarbageCollectionTest, TheLagLimitExpiresAnOldSnapshot) {
  TransactionManager manager;
  VersionedTable table;
  seed(manager, table, "k", "v1");
  auto old_reader = manager.begin();  // 1
  seed(manager, table, "k", "v2");
  auto recent_reader = manager.begin();  // 2
  seed(manager, table, "k", "v3");
  seed(manager, table, "k", "v4");  // visible_ts 4: lags 3 and 2

  GcLimits limits;
  limits.max_snapshot_lag = 2;
  const GcStats stats = manager.collect_garbage({&table}, limits);
  EXPECT_EQ(stats.registrations_expired, 1u);
  EXPECT_EQ(stats.horizon, 2u);
  EXPECT_EQ(table.version_count("k"), 3u);  // v1 reclaimed

  EXPECT_TRUE(old_reader->expired());
  EXPECT_EQ(old_reader->get(table, "k").status().code(), StatusCode::kSnapshotTooOld);
  EXPECT_EQ(old_reader->scan(table, KeyRange::all(), 10).status().code(),
            StatusCode::kSnapshotTooOld);
  EXPECT_EQ(old_reader->insert(table, "new", "x").code(), StatusCode::kSnapshotTooOld);
  EXPECT_EQ(old_reader->insert_with_new_rowid(table, "x").status().code(),
            StatusCode::kSnapshotTooOld);
  EXPECT_TRUE(old_reader->active());  // the caller still has to end it

  EXPECT_FALSE(recent_reader->expired());
  EXPECT_EQ(recent_reader->get(table, "k").value().value, "v2");
  manager.rollback(*old_reader);
  manager.rollback(*recent_reader);
}

// GC never hides a write-write conflict: a concurrent blind delete of an
// absent key still makes a writer with an older snapshot conflict.
TEST(GarbageCollectionTest, ACollectedTableStillReportsWriteConflicts) {
  TransactionManager manager;
  VersionedTable table;
  seed(manager, table, "other", "x");
  auto writer = manager.begin();  // 1
  {
    auto txn = manager.begin();
    txn->erase(table, "k");  // k never existed: its only version is a tombstone
    ASSERT_TRUE(manager.commit(*txn).ok());
  }
  (void)manager.collect_garbage({&table});  // horizon 1 (the writer)
  writer->put(table, "k", "mine");
  EXPECT_EQ(manager.commit(*writer).code(), StatusCode::kConflict);
}

// A read-write transaction whose snapshot expired cannot commit: step 3
// would compare against versions GC may have reclaimed.
TEST(GarbageCollectionTest, AnExpiredReadWriteTransactionCannotCommit) {
  TransactionManager manager;
  VersionedTable table;
  seed(manager, table, "k", "v1");
  auto writer = manager.begin();
  writer->put(table, "mine", "x");
  seed(manager, table, "k", "v2");
  seed(manager, table, "k", "v3");

  GcLimits limits;
  limits.max_snapshot_lag = 1;
  ASSERT_EQ(manager.collect_garbage({&table}, limits).registrations_expired, 1u);
  ASSERT_TRUE(writer->expired());
  writer->put(table, "more", "y");  // writing reads nothing: allowed

  const Status status = manager.commit(*writer);
  EXPECT_EQ(status.code(), StatusCode::kSnapshotTooOld);
  EXPECT_FALSE(writer->active());
  manager.rollback(*writer);  // already rolled back: harmless
  EXPECT_EQ(read_committed(manager, table, "mine"), "<absent>");
  EXPECT_EQ(manager.visible_ts(), 3u);
}

// A read-only transaction whose reads all succeeded before expiry saw a
// consistent snapshot; its commit has nothing to install and succeeds.
TEST(GarbageCollectionTest, AnExpiredReadOnlyTransactionCommits) {
  TransactionManager manager;
  VersionedTable table;
  seed(manager, table, "k", "v1");
  auto reader = manager.begin();
  EXPECT_EQ(reader->get(table, "k").value().value, "v1");
  seed(manager, table, "k", "v2");
  seed(manager, table, "k", "v3");
  GcLimits limits;
  limits.max_snapshot_lag = 1;
  ASSERT_EQ(manager.collect_garbage({&table}, limits).registrations_expired, 1u);
  EXPECT_TRUE(manager.commit(*reader).ok());
}

// The memory limit expires the oldest snapshot, reclaims, and stops as soon
// as the old versions fit; it never expires a snapshot at visible_ts.
TEST(GarbageCollectionTest, TheMemoryLimitExpiresTheOldestSnapshotsUntilTheVersionsFit) {
  TransactionManager manager;
  VersionedTable table;
  seed(manager, table, "k", std::string(1000, 'a'));
  auto first = manager.begin();  // sees the 1000 a's
  seed(manager, table, "k", std::string(1000, 'b'));
  auto second = manager.begin();  // sees the 1000 b's
  seed(manager, table, "k", "c");
  auto current = manager.begin();  // at visible_ts

  GcStats stats = manager.collect_garbage({&table});
  const std::size_t both = stats.old_version_bytes;
  ASSERT_GT(both, 2000u);

  GcLimits limits;
  limits.max_old_version_bytes = both - 1;  // one expiry is enough
  stats = manager.collect_garbage({&table}, limits);
  EXPECT_EQ(stats.registrations_expired, 1u);
  EXPECT_TRUE(first->expired());
  EXPECT_FALSE(second->expired());
  EXPECT_LT(stats.old_version_bytes, both - 1000);
  EXPECT_EQ(second->get(table, "k").value().value, std::string(1000, 'b'));

  limits.max_old_version_bytes = 0;  // only `current` is left, at visible_ts
  stats = manager.collect_garbage({&table}, limits);
  EXPECT_EQ(stats.registrations_expired, 1u);
  EXPECT_TRUE(second->expired());
  EXPECT_FALSE(current->expired());
  EXPECT_EQ(stats.old_version_bytes, 0u);
  EXPECT_EQ(current->get(table, "k").value().value, "c");
  manager.rollback(*first);
  manager.rollback(*second);
  manager.rollback(*current);
}

// Every table passed in is collected and counted against the memory limit.
TEST(GarbageCollectionTest, CollectsEveryTablePassedIn) {
  TransactionManager manager;
  VersionedTable tables[2];
  for (VersionedTable& table : tables) {
    seed(manager, table, "k", "old");
    seed(manager, table, "k", "new");
  }
  const GcStats stats = manager.collect_garbage({&tables[0], &tables[1]});
  EXPECT_EQ(stats.versions_freed, 2u);
  EXPECT_EQ(stats.batches, 2u);
  for (VersionedTable& table : tables) EXPECT_EQ(table.version_count("k"), 1u);
}

// GC works in bounded batches and holds nothing between them: a commit
// started while GC is parked between batches completes.
TEST(GarbageCollectionTest, RunsInBoundedBatchesAndLetsCommitsThroughBetweenThem) {
  if (!test_points::enabled()) GTEST_SKIP() << "test points are compiled out";
  TransactionManager manager;
  VersionedTable table;
  for (const char* key : {"a", "b", "c", "d", "e"}) {
    seed(manager, table, key, "old");
    seed(manager, table, key, "new");
  }
  Park park;
  test_points::ScopedHandler handler(
      "transaction.transaction_manager.collect_garbage.between_batches", [&] { park(); });
  GcStats stats;
  std::thread gc([&] { stats = manager.collect_garbage({&table}, GcLimits(), 2); });
  {
    JoinGuard guard{park, gc};
    ASSERT_TRUE(wait_for(park.parked));
    seed(manager, table, "f", "during GC");  // needs the commit mutex
  }
  EXPECT_FALSE(park.timed_out.load());
  EXPECT_EQ(stats.batches, 3u);  // 2 + 2 + the rest
  EXPECT_EQ(stats.versions_freed, 5u);
  EXPECT_EQ(read_committed(manager, table, "f"), "during GC");
}

// INV-05: a snapshot taken while a GC pass is running (after it computed
// its horizon) keeps its versions, even if later commits supersede them
// before the pass reclaims.
TEST(GarbageCollectionTest, ASnapshotTakenDuringAPassKeepsItsVersions) {
  if (!test_points::enabled()) GTEST_SKIP() << "test points are compiled out";
  TransactionManager manager;
  VersionedTable table;
  seed(manager, table, "k", "v1");
  seed(manager, table, "k", "v2");  // visible_ts 2, no snapshot registered
  Park park;
  test_points::ScopedHandler handler("transaction.transaction_manager.collect_garbage.horizon",
                                     [&] { park(); });
  GcStats stats;
  std::unique_ptr<Transaction> reader;
  std::thread gc([&] { stats = manager.collect_garbage({&table}); });
  {
    JoinGuard guard{park, gc};
    ASSERT_TRUE(wait_for(park.parked));
    reader = manager.begin();  // snapshot 2, registered during the pass
    seed(manager, table, "k", "v3");  // supersedes v2 before GC reclaims
  }
  EXPECT_FALSE(park.timed_out.load());
  EXPECT_EQ(stats.horizon, 2u);
  EXPECT_EQ(reader->get(table, "k").value().value, "v2");
  EXPECT_EQ(table.version_count("k"), 2u);  // v2 and v3
  manager.rollback(*reader);
}

// The expiry flag is checked after the reader takes the table latch: a
// reader that passed every earlier check, then lost its versions to GC
// before taking the latch, still gets SNAPSHOT_TOO_OLD, not wrong rows.
TEST(GarbageCollectionTest, AReaderThatLosesItsVersionsBeforeTheLatchGetsSnapshotTooOld) {
  if (!test_points::enabled()) GTEST_SKIP() << "test points are compiled out";
  for (const bool scan : {false, true}) {
    SCOPED_TRACE(scan ? "scan" : "get");
    TransactionManager manager;
    VersionedTable table;
    seed(manager, table, "k", "v1");
    auto reader = manager.begin();  // 1
    seed(manager, table, "k", "v2");
    seed(manager, table, "k", "v3");

    Park park;
    std::atomic<bool> reading{false};
    test_points::ScopedHandler handler("storage.versioned_table.read.before_latch", [&] {
      if (reading.load()) park();
    });
    StatusCode code = StatusCode::kOk;
    std::size_t rows = 0;
    std::thread read([&] {
      reading = true;
      if (scan) {
        const auto batch = reader->scan(table, KeyRange::all(), 10);
        code = batch.status().code();
        if (batch.ok()) rows = batch.value().rows.size();
      } else {
        const auto lookup = reader->get(table, "k");
        code = lookup.status().code();
        if (lookup.ok()) rows = lookup.value().found ? 1 : 0;
      }
    });
    {
      JoinGuard guard{park, read};
      ASSERT_TRUE(wait_for(park.parked));
      reading = false;
      GcLimits limits;
      limits.max_snapshot_lag = 0;
      const GcStats stats = manager.collect_garbage({&table}, limits);
      EXPECT_EQ(stats.registrations_expired, 1u);
      EXPECT_EQ(table.version_count("k"), 1u);  // v1 is gone
    }
    EXPECT_FALSE(park.timed_out.load());
    EXPECT_EQ(code, StatusCode::kSnapshotTooOld);
    EXPECT_EQ(rows, 0u);
    manager.rollback(*reader);
  }
}

// The memory limit only expires snapshots older than visible_ts at the
// start of the run: a reader that begins during the run is never expired
// by it, even if commits land meanwhile, so the run ends under load.
TEST(GarbageCollectionTest, TheMemoryLimitDoesNotExpireReadersThatBeganDuringTheRun) {
  if (!test_points::enabled()) GTEST_SKIP() << "test points are compiled out";
  TransactionManager manager;
  VersionedTable table;
  seed(manager, table, "k", "v1");
  auto old_reader = manager.begin();  // 1
  seed(manager, table, "k", "v2");  // run starts at visible_ts 2
  Park park;
  test_points::ScopedHandler handler("transaction.transaction_manager.collect_garbage.horizon",
                                     [&] { park(); });
  std::unique_ptr<Transaction> fresh_reader;
  GcStats stats;
  GcLimits limits;
  limits.max_old_version_bytes = 0;
  std::thread gc([&] { stats = manager.collect_garbage({&table}, limits); });
  {
    JoinGuard guard{park, gc};
    ASSERT_TRUE(wait_for(park.parked));
    fresh_reader = manager.begin();   // 2, began during the run
    seed(manager, table, "k", "v3");  // pushes v2 down: the bytes stay over
  }
  EXPECT_FALSE(park.timed_out.load());
  EXPECT_EQ(stats.registrations_expired, 1u);
  EXPECT_TRUE(old_reader->expired());
  EXPECT_FALSE(fresh_reader->expired());
  EXPECT_GT(stats.old_version_bytes, 0u);  // v2, still needed by the fresh reader
  const Result<Lookup> seen = fresh_reader->get(table, "k");
  ASSERT_TRUE(seen.ok());
  EXPECT_EQ(seen.value().value, "v2");
  manager.rollback(*old_reader);
  manager.rollback(*fresh_reader);
}

// Expiry under load: tight limits expire readers and writers while GC
// reclaims concurrently. Every read returns the value of its snapshot or
// SNAPSHOT_TOO_OLD, never other data; an expired writer never commits, so
// the transfer total stays 0. TSan checks the flag against reclamation.
TEST(GarbageCollectionTest, ExpiryUnderLoadNeverReturnsWrongRows) {
  constexpr int kKeys = 6;
  constexpr int kWriters = 3;
  constexpr int kTransfersPerWriter = 150;
  TransactionManager manager;
  VersionedTable table;
  auto key = [](int i) { return "k" + std::to_string(i); };
  for (int i = 0; i < kKeys; ++i) seed(manager, table, key(i), "0");

  std::atomic<bool> stop{false};
  std::atomic<int> errors{0};
  std::atomic<int> too_old{0};
  std::atomic<int> consistent_reads{0};
  std::atomic<int> writers_expired{0};
  std::vector<std::thread> writers;
  for (int w = 0; w < kWriters; ++w) {
    writers.emplace_back([&, w] {
      unsigned state = static_cast<unsigned>(w) * 104729u + 7u;
      for (int done = 0; done < kTransfersPerWriter;) {
        state = state * 1103515245u + 12345u;
        const int from = static_cast<int>(state >> 16) % kKeys;
        const int to = (from + 1 + static_cast<int>(state >> 8) % (kKeys - 1)) % kKeys;
        auto txn = manager.begin();
        const auto a = txn->get(table, key(from));
        if (!a.ok()) {
          if (a.status().code() != StatusCode::kSnapshotTooOld) ++errors;
          ++writers_expired;
          manager.rollback(*txn);
          continue;
        }
        std::this_thread::yield();  // let the snapshot age a little
        const auto b = txn->get(table, key(to));
        if (!b.ok()) {
          if (b.status().code() != StatusCode::kSnapshotTooOld) ++errors;
          ++writers_expired;
          manager.rollback(*txn);
          continue;
        }
        txn->put(table, key(from), std::to_string(std::stoi(a.value().value) - 1));
        txn->put(table, key(to), std::to_string(std::stoi(b.value().value) + 1));
        const Status status = manager.commit(*txn);
        if (status.ok()) {
          ++done;
        } else if (status.code() == StatusCode::kSnapshotTooOld) {
          ++writers_expired;
        } else if (status.code() != StatusCode::kConflict) {
          ++errors;
        }
      }
    });
  }
  std::thread gc([&] {
    GcLimits limits;
    limits.max_snapshot_lag = 3;
    limits.max_old_version_bytes = 2000;
    while (!stop.load()) (void)manager.collect_garbage({&table}, limits, 2);
  });
  std::thread reader([&] {  // fast and slow readers: the total at each snapshot is 0
    for (unsigned round = 0; !stop.load(); ++round) {
      const bool slow = round % 2 == 1;
      auto txn = manager.begin();
      int total = 0;
      bool expired = false;
      for (int i = 0; i < kKeys && !expired; ++i) {
        const auto lookup = txn->get(table, key(i));
        if (!lookup.ok()) {
          if (lookup.status().code() != StatusCode::kSnapshotTooOld) ++errors;
          expired = true;
          break;
        }
        if (!lookup.value().found) ++errors;  // wrong rows: a key vanished
        total += lookup.value().found ? std::stoi(lookup.value().value) : 0;
        if (slow) std::this_thread::sleep_for(200us);  // falls behind, may expire
      }
      if (expired) {
        ++too_old;
      } else {
        if (total != 0) ++errors;
        ++consistent_reads;
      }
      manager.rollback(*txn);
    }
  });
  for (std::thread& t : writers) t.join();
  stop = true;
  gc.join();
  reader.join();
  EXPECT_EQ(errors.load(), 0);
  EXPECT_GT(consistent_reads.load(), 0);
  // How often readers expire depends on scheduling; it is printed, not
  // asserted, so the test cannot fail on a fast or slow machine.
  std::printf("[ expiry ] reader snapshots expired %d, consistent %d; writers expired %d\n",
              too_old.load(), consistent_reads.load(), writers_expired.load());

  int total = 0;
  for (int i = 0; i < kKeys; ++i) total += std::stoi(read_committed(manager, table, key(i)));
  EXPECT_EQ(total, 0);
  EXPECT_EQ(manager.visible_ts(),
            static_cast<Timestamp>(kKeys + kWriters * kTransfersPerWriter));
}

// Writers churn, a collector runs all the time and readers check their
// snapshots: an old reader always sees its initial state, every reader sees
// the transfer invariant (total 0), and after the readers end one more run
// leaves one version per key. TSan and ASan check this in CI.
TEST(GarbageCollectionTest, ReadersKeepTheirSnapshotsWhileWritersChurnAndGcRuns) {
  constexpr int kKeys = 8;
  constexpr int kWriters = 3;
  constexpr int kTransfersPerWriter = 150;
  TransactionManager manager;
  VersionedTable table;
  auto key = [](int i) { return "k" + std::to_string(i); };
  for (int i = 0; i < kKeys; ++i) seed(manager, table, key(i), "0");
  auto old_reader = manager.begin();

  std::atomic<bool> stop{false};
  std::atomic<int> errors{0};
  std::atomic<int> gc_runs{0};
  std::vector<std::thread> threads;
  for (int w = 0; w < kWriters; ++w) {
    threads.emplace_back([&, w] {
      unsigned state = static_cast<unsigned>(w) * 7919u + 1u;
      for (int done = 0; done < kTransfersPerWriter;) {
        state = state * 1103515245u + 12345u;
        const int from = static_cast<int>(state >> 16) % kKeys;
        const int to = (from + 1 + static_cast<int>(state >> 8) % (kKeys - 1)) % kKeys;
        auto txn = manager.begin();
        const auto a = txn->get(table, key(from));
        const auto b = txn->get(table, key(to));
        if (!a.ok() || !b.ok()) {
          ++errors;  // no limits are set: nothing may expire
          manager.rollback(*txn);
          continue;
        }
        txn->put(table, key(from), std::to_string(std::stoi(a.value().value) - 1));
        txn->put(table, key(to), std::to_string(std::stoi(b.value().value) + 1));
        if (manager.commit(*txn).ok()) ++done;
      }
    });
  }
  threads.emplace_back([&] {
    while (!stop.load()) {
      (void)manager.collect_garbage({&table}, GcLimits(), 3);
      ++gc_runs;
    }
  });
  threads.emplace_back([&] {  // fresh readers: the invariant at each snapshot
    while (!stop.load()) {
      auto txn = manager.begin();
      const auto batch = txn->scan(table, KeyRange::all(), 100);
      int total = 0;
      if (!batch.ok() || batch.value().rows.size() != kKeys) ++errors;
      if (batch.ok()) {
        for (const auto& row : batch.value().rows) total += std::stoi(row.value);
      }
      if (total != 0) ++errors;
      manager.rollback(*txn);
    }
  });
  std::thread old_reader_thread([&] {  // the old snapshot: all zeros, always
    while (!stop.load()) {
      for (int i = 0; i < kKeys; ++i) {
        const auto lookup = old_reader->get(table, key(i));
        if (!lookup.ok() || lookup.value().value != "0") ++errors;
      }
    }
  });

  for (int w = 0; w < kWriters; ++w) threads[static_cast<std::size_t>(w)].join();
  stop = true;
  for (std::size_t t = kWriters; t < threads.size(); ++t) threads[t].join();
  old_reader_thread.join();
  EXPECT_EQ(errors.load(), 0);
  EXPECT_GT(gc_runs.load(), 0);
  EXPECT_EQ(manager.visible_ts(),
            static_cast<Timestamp>(kKeys + kWriters * kTransfersPerWriter));

  manager.rollback(*old_reader);
  const GcStats stats = manager.collect_garbage({&table});
  EXPECT_EQ(stats.old_version_bytes, 0u);
  int total = 0;
  for (int i = 0; i < kKeys; ++i) {
    EXPECT_EQ(table.version_count(key(i)), 1u) << key(i);
    total += std::stoi(read_committed(manager, table, key(i)));
  }
  EXPECT_EQ(total, 0);
}

}  // namespace
}  // namespace sqlite_mt
