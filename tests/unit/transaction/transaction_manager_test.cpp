// Transaction manager: MVCC with optimistic validation at a serialized
// commit point (roadmap M2-3; ADR-0001; FR-TX-01, FR-TX-04, FR-TX-05,
// INV-02, INV-03). Anomaly scenarios run through the deterministic
// interleaving harness, each transaction on its own thread.

#include "transaction/transaction_manager.h"

#include "core/test_points.h"
#include "storage/versioned_table.h"
#include "support/interleaving.h"

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <memory>
#include <new>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

namespace sqlite_mt {
namespace {

using namespace std::chrono_literals;
using test_support::Interleaving;

// Commits a transaction that sets `key` = `value` and expects success.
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
  EXPECT_TRUE(manager.commit(*txn).ok());
  return lookup.found ? lookup.value : "<absent>";
}

void require(bool condition, const char* what) {
  if (!condition) throw std::runtime_error(what);
}

// --- Basic lifecycle ------------------------------------------------------------

TEST(TransactionManagerTest, CommittedWritesAreSeenByTheNextTransaction) {
  TransactionManager manager;
  VersionedTable table;
  auto txn = manager.begin();
  EXPECT_EQ(txn->snapshot(), 0u);
  txn->put(table, "k", "v1");
  ASSERT_TRUE(manager.commit(*txn).ok());
  EXPECT_EQ(manager.visible_ts(), 1u);  // acknowledged only once visible

  auto next = manager.begin();
  EXPECT_EQ(next->snapshot(), 1u);
  EXPECT_EQ(next->get(table, "k").value().value, "v1");
}

TEST(TransactionManagerTest, ReadYourOwnWritesInsideATransaction) {
  TransactionManager manager;
  VersionedTable table;
  seed(manager, table, "k", "old");
  auto txn = manager.begin();
  txn->put(table, "k", "mine");
  EXPECT_EQ(txn->get(table, "k").value().value, "mine");
  txn->erase(table, "k");
  EXPECT_FALSE(txn->get(table, "k").value().found);
  EXPECT_EQ(read_committed(manager, table, "k"), "old");  // others: unchanged
  ASSERT_TRUE(manager.commit(*txn).ok());
  EXPECT_EQ(read_committed(manager, table, "k"), "<absent>");
}

// A statement's rollback (M4-7) takes back exactly its writes: puts over
// earlier writes and over nothing, deletes, inserts and their insert flags;
// the earlier writes and the transaction stay.
TEST(TransactionManagerTest, AStatementRollbackTakesBackOnlyItsWrites) {
  TransactionManager manager;
  VersionedTable table;
  seed(manager, table, "committed", "c");
  auto txn = manager.begin();
  txn->put(table, "earlier", "e1");
  ASSERT_TRUE(txn->insert(table, "inserted", "i").ok());
  txn->begin_statement();
  txn->put(table, "earlier", "e2");
  txn->put(table, "new", "n");
  txn->erase(table, "committed");
  txn->erase(table, "inserted");
  ASSERT_TRUE(txn->insert(table, "fresh", "f").ok());
  txn->put(table, "fresh", "f2");
  txn->rollback_statement();
  EXPECT_EQ(txn->get(table, "earlier").value().value, "e1");
  EXPECT_FALSE(txn->get(table, "new").value().found);
  EXPECT_EQ(txn->get(table, "committed").value().value, "c");
  EXPECT_EQ(txn->get(table, "inserted").value().value, "i");
  EXPECT_FALSE(txn->get(table, "fresh").value().found);
  EXPECT_EQ(txn->insert(table, "inserted", "again").code(), StatusCode::kConstraint) << "still inserted";
  ASSERT_TRUE(txn->insert(table, "fresh", "f3").ok()) << "no longer there";
  txn->begin_statement();  // a statement that succeeds keeps its writes
  txn->put(table, "kept", "k");
  txn->end_statement();
  ASSERT_TRUE(manager.commit(*txn).ok());
  EXPECT_EQ(read_committed(manager, table, "earlier"), "e1");
  EXPECT_EQ(read_committed(manager, table, "new"), "<absent>");
  EXPECT_EQ(read_committed(manager, table, "committed"), "c");
  EXPECT_EQ(read_committed(manager, table, "fresh"), "f3");
  EXPECT_EQ(read_committed(manager, table, "kept"), "k");
}

// The insert flag comes back too: an insert a statement deleted and then
// lost by rolling back still loses the race as an insert (CONSTRAINT).
TEST(TransactionManagerTest, AStatementRollbackKeepsAnInsertAnInsert) {
  TransactionManager manager;
  VersionedTable table;
  auto txn = manager.begin();
  ASSERT_TRUE(txn->insert(table, "k", "mine").ok());
  txn->begin_statement();
  txn->erase(table, "k");
  txn->rollback_statement();
  auto other = manager.begin();
  ASSERT_TRUE(other->insert(table, "k", "theirs").ok());
  ASSERT_TRUE(manager.commit(*other).ok());
  EXPECT_EQ(manager.commit(*txn).code(), StatusCode::kConstraint);
}

TEST(TransactionManagerTest, RollbackDiscardsWritesAndReleasesTheSnapshot) {
  TransactionManager manager;
  VersionedTable table;
  auto txn = manager.begin();
  EXPECT_EQ(manager.snapshots().active_count(), 1u);
  txn->put(table, "k", "never");
  manager.rollback(*txn);
  EXPECT_EQ(manager.snapshots().active_count(), 0u);
  EXPECT_EQ(manager.visible_ts(), 0u);
  EXPECT_EQ(read_committed(manager, table, "k"), "<absent>");
}

// INV-03: commit timestamps and visible_ts only increase; read-only commits
// take no timestamp.
TEST(TransactionManagerTest, OnlyWritingCommitsTakeACommitTimestamp) {
  TransactionManager manager;
  VersionedTable table;
  seed(manager, table, "a", "1");
  EXPECT_EQ(manager.visible_ts(), 1u);
  (void)read_committed(manager, table, "a");
  EXPECT_EQ(manager.visible_ts(), 1u);
  seed(manager, table, "b", "2");
  EXPECT_EQ(manager.visible_ts(), 2u);
}

TEST(TransactionManagerTest, WritesToSeveralTablesBecomeVisibleTogether) {
  TransactionManager manager;
  VersionedTable accounts, audit;
  auto txn = manager.begin();
  txn->put(accounts, "alice", "100");
  txn->put(audit, "log-1", "credit alice");
  ASSERT_TRUE(manager.commit(*txn).ok());
  auto reader = manager.begin();
  EXPECT_EQ(reader->get(accounts, "alice").value().cts, reader->get(audit, "log-1").value().cts);
}

TEST(TransactionManagerTest, AfterAConflictTheTransactionIsRolledBack) {
  TransactionManager manager;
  VersionedTable table;
  seed(manager, table, "k", "v0");
  auto t1 = manager.begin();
  (void)t1->get(table, "k");
  t1->put(table, "k", "t1");
  seed(manager, table, "k", "other");
  EXPECT_EQ(manager.snapshots().active_count(), 1u);
  const Status status = manager.commit(*t1);
  EXPECT_EQ(status.code(), StatusCode::kConflict);
  EXPECT_STREQ(status.message(), "serialization conflict; transaction rolled back");
  EXPECT_FALSE(t1->active());
  EXPECT_EQ(manager.snapshots().active_count(), 0u);  // released at once
  manager.rollback(*t1);  // the usual `if (!commit) rollback` pattern is harmless
}

TEST(TransactionManagerTest, RollbackAfterReadsReleasesTheSnapshot) {
  TransactionManager manager;
  VersionedTable table;
  seed(manager, table, "k", "v");
  auto txn = manager.begin();
  (void)txn->get(table, "k");
  manager.rollback(*txn);
  EXPECT_FALSE(txn->active());
  EXPECT_EQ(manager.snapshots().active_count(), 0u);
}

// A commit that runs out of memory while preparing its install leaves
// nothing behind: no version of it is ever visible, and later commits work.
TEST(TransactionManagerTest, OutOfMemoryWhilePreparingLeavesNothingBehind) {
  if (!test_points::enabled()) GTEST_SKIP() << "built without test points";
  TransactionManager manager;
  VersionedTable first, second;
  std::atomic<int> calls{0};
  {
    test_points::ScopedHandler fail_second("storage.versioned_table.prepare_install.before_latch",
                                           [&] {
                                             if (++calls == 2) throw std::bad_alloc();
                                           });
    auto txn = manager.begin();
    txn->put(first, "a", "x");
    txn->put(second, "b", "y");
    EXPECT_EQ(manager.commit(*txn).code(), StatusCode::kNoMemory);
    EXPECT_FALSE(txn->active());
  }
  seed(manager, first, "other", "1");  // publishes the next CTS
  EXPECT_EQ(read_committed(manager, first, "a"), "<absent>");
  EXPECT_EQ(read_committed(manager, second, "b"), "<absent>");
  EXPECT_EQ(first.version_count("a"), 0u);
  EXPECT_EQ(manager.snapshots().active_count(), 0u);
}

// --- Anomalies (interleavings) -----------------------------------------------------

// INV-02: a reader that begins while a commit is half-installed (one table
// done, the next one not yet) sees none of the commit, because visible_ts
// advances only after every table is installed.
TEST(TransactionAnomalyTest, ACommitBecomesVisibleOnlyAfterEveryTableIsInstalled) {
  if (!test_points::enabled()) GTEST_SKIP() << "built without test points";
  TransactionManager manager;
  VersionedTable first, second;
  seed(manager, first, "a", "old");
  seed(manager, second, "b", "old");

  std::atomic<int> installs{0};
  std::atomic<bool> parked{false};
  std::atomic<bool> release{false};
  test_points::ScopedHandler park("storage.versioned_table.install.before_latch", [&] {
    if (++installs != 2) return;  // park before the second table's install
    parked = true;
    const auto deadline = std::chrono::steady_clock::now() + 3s;
    while (!release.load() && std::chrono::steady_clock::now() < deadline) std::this_thread::yield();
  });

  Status commit_status;
  Interleaving schedule;
  const auto committer = schedule.actor("committer");
  const auto reader = schedule.actor("reader");
  const auto commit = schedule.step_async(committer, "commit a and b", [&] {
    auto txn = manager.begin();
    txn->put(first, "a", "new");
    txn->put(second, "b", "new");
    commit_status = manager.commit(*txn);
  });
  schedule.step(reader, "a new reader sees neither write", [&] {
    const auto deadline = std::chrono::steady_clock::now() + 2s;
    while (!parked.load() && std::chrono::steady_clock::now() < deadline) {
      std::this_thread::sleep_for(1ms);
    }
    require(parked.load(), "committer never parked between the two installs");
    auto txn = manager.begin();
    require(txn->get(first, "a").value().value == "old", "first table already visible");
    require(txn->get(second, "b").value().value == "old", "second table already visible");
    manager.rollback(*txn);
  });
  schedule.step(reader, "release the committer", [&] { release = true; });
  schedule.await_async(commit, "commit finishes");
  ASSERT_EQ(schedule.run(5s), "");
  EXPECT_TRUE(commit_status.ok());
  EXPECT_EQ(read_committed(manager, first, "a"), "new");
  EXPECT_EQ(read_committed(manager, second, "b"), "new");
}

// Commit order is by table id, never by address (roadmap M3-1): tables
// whose addresses run the other way are still validated and installed in
// ascending id order.
TEST(TableOrderTest, TablesAreOrderedByIdNotByAddress) {
  TransactionManager manager;
  VersionedTable tables[3] = {VersionedTable(30), VersionedTable(10), VersionedTable(20)};
  ASSERT_LT(&tables[0], &tables[1]);  // addresses ascend, ids do not
  auto txn = manager.begin();
  for (VersionedTable& table : tables) txn->put(table, "k", "v");
  const std::vector<const VersionedTable*> order = txn->written_tables();
  ASSERT_EQ(order.size(), 3u);
  EXPECT_EQ(order[0]->id(), 10u);
  EXPECT_EQ(order[1]->id(), 20u);
  EXPECT_EQ(order[2]->id(), 30u);

  // At each install, look at which tables already hold the new version:
  // that is the real install order, whatever container produced it.
  std::vector<std::vector<TableId>> installed_before;
  test_points::ScopedHandler record("storage.versioned_table.install.before_latch", [&] {
    std::vector<TableId> done;
    for (const VersionedTable& table : tables) {
      if (table.version_count("k") == 1) done.push_back(table.id());
    }
    installed_before.push_back(done);
  });
  ASSERT_TRUE(manager.commit(*txn).ok());
  if (test_points::enabled()) {
    ASSERT_EQ(installed_before.size(), 3u);
    EXPECT_EQ(installed_before[0], (std::vector<TableId>{}));
    EXPECT_EQ(installed_before[1], (std::vector<TableId>{10}));
    EXPECT_EQ(installed_before[2], (std::vector<TableId>{10, 20}));
  }
}

TEST(TableOrderTest, AutomaticIdsAreUniqueAndAbovePageNumbers) {
  VersionedTable a;
  VersionedTable b;
  EXPECT_NE(a.id(), b.id());
  EXPECT_GE(a.id(), kFirstAutoTableId);
  EXPECT_GE(b.id(), kFirstAutoTableId);
  EXPECT_EQ(VersionedTable(7).id(), 7u);
}

using TableOrderDeathTest = ::testing::Test;

// Ids must be unique among the tables one transaction uses: two tables with
// the same id would otherwise share one write set.
TEST_F(TableOrderDeathTest, TwoTablesWithTheSameIdInOneTransactionAbort) {
  EXPECT_DEATH(
      {
        TransactionManager manager;
        VersionedTable first(5);
        VersionedTable second(5);
        auto txn = manager.begin();
        txn->put(first, "a", "1");
        txn->put(second, "b", "2");
      },
      "two tables with the same id in one transaction");
}

// Any operation registers its table, so the order of calls does not matter:
// a table read or scanned first, then another with its id written, aborts
// at the statement (not later, inside commit).
TEST_F(TableOrderDeathTest, ACollisionIsFoundWhicheverTableComesFirst) {
  EXPECT_DEATH(
      {
        TransactionManager manager;
        VersionedTable first(5);
        VersionedTable second(5);
        auto txn = manager.begin();
        (void)txn->get(second, "k");
        (void)txn->insert(first, "k", "v");
      },
      "two tables with the same id in one transaction");
  EXPECT_DEATH(
      {
        TransactionManager manager;
        VersionedTable first(5);
        VersionedTable second(5);
        auto txn = manager.begin();
        (void)txn->scan(second, KeyRange::all(), 10);
        txn->put(first, "k", "v");
      },
      "two tables with the same id in one transaction");
}

TEST_F(TableOrderDeathTest, ExplicitIdsMustBeBelowTheAutomaticRange) {
  EXPECT_DEATH({ VersionedTable table(0); }, "explicit table id out of range");
  EXPECT_DEATH({ VersionedTable table(kFirstAutoTableId); }, "explicit table id out of range");
}

// A table only read, sharing its id with a written one, does not borrow the
// written table's own writes or insert flags.
TEST_F(TableOrderDeathTest, ReadingATableWhoseIdIsTakenAborts) {
  EXPECT_DEATH(
      {
        TransactionManager manager;
        VersionedTable first(5);
        VersionedTable second(5);
        auto txn = manager.begin();
        txn->put(first, "a", "1");
        (void)txn->get(second, "a");
      },
      "two tables with the same id in one transaction");
}

// Validation covers every table a transaction wrote, not only the first one
// it checks. Tables are ordered by id, so the conflict is placed on each
// table in turn.
TEST(TransactionAnomalyTest, AConflictOnAnyWrittenTableIsDetected) {
  for (const int changed : {0, 1}) {
    SCOPED_TRACE(changed == 0 ? "conflict on the first table" : "conflict on the second table");
    TransactionManager manager;
    VersionedTable tables[2];
    seed(manager, tables[0], "a", "0");
    seed(manager, tables[1], "b", "0");
    auto txn = manager.begin();
    txn->put(tables[0], "a", "1");
    txn->put(tables[1], "b", "1");
    seed(manager, tables[changed], changed == 0 ? "a" : "b", "concurrent");
    EXPECT_EQ(manager.commit(*txn).code(), StatusCode::kConflict);
    EXPECT_EQ(read_committed(manager, tables[1 - changed], changed == 0 ? "b" : "a"), "0");
  }
}

// Lost update: both read x, both write x; the second committer must abort.
TEST(TransactionAnomalyTest, LostUpdateAbortsTheSecondCommitter) {
  TransactionManager manager;
  VersionedTable table;
  seed(manager, table, "x", "10");
  std::unique_ptr<Transaction> t1, t2;
  Status t1_commit, t2_commit;

  Interleaving schedule;
  const auto a = schedule.actor("T1");
  const auto b = schedule.actor("T2");
  schedule.step(a, "T1 begins and reads x", [&] {
    t1 = manager.begin();
    require(t1->get(table, "x").value().value == "10", "T1 read");
  });
  schedule.step(b, "T2 begins and reads x", [&] {
    t2 = manager.begin();
    require(t2->get(table, "x").value().value == "10", "T2 read");
  });
  schedule.step(a, "T1 writes x=11", [&] { t1->put(table, "x", "11"); });
  schedule.step(b, "T2 writes x=12", [&] { t2->put(table, "x", "12"); });
  schedule.step(a, "T1 commits", [&] { t1_commit = manager.commit(*t1); });
  schedule.step(b, "T2 commits", [&] { t2_commit = manager.commit(*t2); });
  ASSERT_EQ(schedule.run(5s), "");

  EXPECT_TRUE(t1_commit.ok());
  EXPECT_EQ(t2_commit.code(), StatusCode::kConflict);
  EXPECT_EQ(read_committed(manager, table, "x"), "11");
}

// Write skew through point reads: on-call doctors x and y; each transaction
// checks that the other is on call and takes itself off. Serially one of
// them must see the other's change, so the second committer aborts.
TEST(TransactionAnomalyTest, WriteSkewThroughPointReadsAbortsTheSecondCommitter) {
  TransactionManager manager;
  VersionedTable table;
  seed(manager, table, "x", "on");
  seed(manager, table, "y", "on");
  std::unique_ptr<Transaction> t1, t2;
  Status t1_commit, t2_commit;

  Interleaving schedule;
  const auto a = schedule.actor("T1");
  const auto b = schedule.actor("T2");
  schedule.step(a, "T1 reads x and y", [&] {
    t1 = manager.begin();
    require(t1->get(table, "x").value().value == "on" && t1->get(table, "y").value().value == "on", "T1 read");
  });
  schedule.step(b, "T2 reads x and y", [&] {
    t2 = manager.begin();
    require(t2->get(table, "x").value().value == "on" && t2->get(table, "y").value().value == "on", "T2 read");
  });
  schedule.step(a, "T1 takes x off", [&] { t1->put(table, "x", "off"); });
  schedule.step(b, "T2 takes y off", [&] { t2->put(table, "y", "off"); });
  schedule.step(a, "T1 commits", [&] { t1_commit = manager.commit(*t1); });
  schedule.step(b, "T2 commits", [&] { t2_commit = manager.commit(*t2); });
  ASSERT_EQ(schedule.run(5s), "");

  EXPECT_TRUE(t1_commit.ok());
  EXPECT_EQ(t2_commit.code(), StatusCode::kConflict);
  EXPECT_EQ(read_committed(manager, table, "y"), "on");  // somebody stays on call
}

// Disjoint read-modify-write transactions on different rows of the same
// table both commit (FR-TX-02 in miniature; M2-6 proves real overlap).
TEST(TransactionAnomalyTest, DisjointUpdatesBothCommit) {
  TransactionManager manager;
  VersionedTable table;
  seed(manager, table, "a", "1");
  seed(manager, table, "b", "1");
  std::unique_ptr<Transaction> t1, t2;
  Status t1_commit, t2_commit;

  Interleaving schedule;
  const auto a = schedule.actor("T1");
  const auto b = schedule.actor("T2");
  schedule.step(a, "T1 reads a", [&] { t1 = manager.begin(); (void)t1->get(table, "a"); });
  schedule.step(b, "T2 reads b", [&] { t2 = manager.begin(); (void)t2->get(table, "b"); });
  schedule.step(a, "T1 writes a", [&] { t1->put(table, "a", "2"); });
  schedule.step(b, "T2 writes b", [&] { t2->put(table, "b", "2"); });
  schedule.step(b, "T2 commits first", [&] { t2_commit = manager.commit(*t2); });
  schedule.step(a, "T1 commits", [&] { t1_commit = manager.commit(*t1); });
  ASSERT_EQ(schedule.run(5s), "");

  EXPECT_TRUE(t1_commit.ok());
  EXPECT_TRUE(t2_commit.ok());
  EXPECT_EQ(read_committed(manager, table, "a"), "2");
  EXPECT_EQ(read_committed(manager, table, "b"), "2");
}

// Reads see the snapshot (INV-01); a read-only transaction commits even
// though what it read changed (it is serialized at its snapshot).
TEST(TransactionAnomalyTest, ReadOnlyTransactionKeepsItsSnapshotAndCommits) {
  TransactionManager manager;
  VersionedTable table;
  seed(manager, table, "x", "old");
  std::unique_ptr<Transaction> reader;
  Status reader_commit;

  Interleaving schedule;
  const auto r = schedule.actor("reader");
  const auto w = schedule.actor("writer");
  schedule.step(r, "reader begins and reads x", [&] {
    reader = manager.begin();
    require(reader->get(table, "x").value().value == "old", "first read");
  });
  schedule.step(w, "writer commits x=new", [&] { seed(manager, table, "x", "new"); });
  schedule.step(r, "reader still sees old", [&] {
    require(reader->get(table, "x").value().value == "old", "snapshot read");
  });
  schedule.step(r, "reader commits", [&] { reader_commit = manager.commit(*reader); });
  ASSERT_EQ(schedule.run(5s), "");
  EXPECT_TRUE(reader_commit.ok());
}

// "Still absent" validation: an absent key that another transaction inserts
// is a conflict; one that it inserts and deletes again is not.
TEST(TransactionAnomalyTest, AbsentReadConflictsOnlyIfTheKeyNowExists) {
  for (const bool reinsert_and_delete : {false, true}) {
    SCOPED_TRACE(reinsert_and_delete ? "insert then delete" : "insert");
    TransactionManager manager;
    VersionedTable table;
    std::unique_ptr<Transaction> t1;
    Status t1_commit;

    Interleaving schedule;
    const auto a = schedule.actor("T1");
    const auto b = schedule.actor("T2");
    schedule.step(a, "T1 sees k absent", [&] {
      t1 = manager.begin();
      require(!t1->get(table, "k").value().found, "absent");
      t1->put(table, "other", "1");  // make T1 a writing transaction
    });
    schedule.step(b, "T2 changes k", [&] {
      seed(manager, table, "k", "x");
      if (reinsert_and_delete) {
        auto del = manager.begin();
        del->erase(table, "k");
        require(manager.commit(*del).ok(), "delete commit");
      }
    });
    schedule.step(a, "T1 commits", [&] { t1_commit = manager.commit(*t1); });
    ASSERT_EQ(schedule.run(5s), "");
    if (reinsert_and_delete) {
      EXPECT_TRUE(t1_commit.ok());
    } else {
      EXPECT_EQ(t1_commit.code(), StatusCode::kConflict);
    }
  }
}

// A blind write over a newer committed version loses (first committer wins),
// and a read of one's own write does not create a read-set entry.
TEST(TransactionAnomalyTest, BlindWriteAfterAConcurrentCommitConflicts) {
  TransactionManager manager;
  VersionedTable table;
  seed(manager, table, "k", "v0");
  auto t1 = manager.begin();
  t1->put(table, "k", "t1");
  EXPECT_EQ(t1->get(table, "k").value().value, "t1");  // own write, not a read of shared state
  seed(manager, table, "k", "t2");             // commits after T1's snapshot
  EXPECT_EQ(manager.commit(*t1).code(), StatusCode::kConflict);
  EXPECT_EQ(read_committed(manager, table, "k"), "t2");
}

TEST(TransactionAnomalyTest, DeleteThenReadOwnDeleteCommitsWithoutConflict) {
  TransactionManager manager;
  VersionedTable table;
  seed(manager, table, "k", "v");
  auto txn = manager.begin();
  txn->erase(table, "k");
  EXPECT_FALSE(txn->get(table, "k").value().found);  // from own writes: no (k, absent) entry
  EXPECT_TRUE(manager.commit(*txn).ok());
}

// --- Concurrency (TSan in CI) -----------------------------------------------------

// Concurrent increments with retry on conflict: no update is lost, so the
// final counter values equal the number of successful commits.
TEST(TransactionConcurrencyTest, IncrementsWithRetryLoseNoUpdates) {
  TransactionManager manager;
  VersionedTable table;
  for (const char* key : {"c0", "c1"}) seed(manager, table, key, "0");
  std::atomic<int> successes{0};
  std::vector<std::thread> threads;
  for (int t = 0; t < 4; ++t) {
    threads.emplace_back([&, t] {
      const std::string key = t % 2 == 0 ? "c0" : "c1";
      for (int i = 0; i < 200; ++i) {
        for (int attempt = 0; attempt < 1000; ++attempt) {
          auto txn = manager.begin();
          const int value = std::stoi(txn->get(table, key).value().value);
          txn->put(table, key, std::to_string(value + 1));
          const Status status = manager.commit(*txn);
          if (status.ok()) {
            ++successes;
            break;
          }
          if (status.code() != StatusCode::kConflict) {
            ADD_FAILURE() << "unexpected commit status " << status.to_string();
            return;
          }
          if (attempt == 999) ADD_FAILURE() << "increment gave up after 1000 conflicts";
        }
      }
    });
  }
  for (std::thread& thread : threads) thread.join();
  const int total = std::stoi(read_committed(manager, table, "c0")) +
                    std::stoi(read_committed(manager, table, "c1"));
  EXPECT_EQ(successes.load(), 800);
  EXPECT_EQ(total, 800);
  EXPECT_EQ(manager.snapshots().active_count(), 0u);
}

using TransactionManagerDeathTest = ::testing::Test;

TEST_F(TransactionManagerDeathTest, UsingAFinishedTransactionAborts) {
  EXPECT_DEATH(
      {
        TransactionManager manager;
        VersionedTable table;
        auto txn = manager.begin();
        (void)manager.commit(*txn);
        txn->put(table, "k", "v");
      },
      "transaction is not active");
  EXPECT_DEATH(
      {
        TransactionManager manager;
        auto txn = manager.begin();
        manager.rollback(*txn);
        (void)manager.commit(*txn);
      },
      "transaction is not active");
  EXPECT_DEATH(
      {
        TransactionManager manager;
        auto txn = manager.begin();
        (void)manager.commit(*txn);
        manager.rollback(*txn);
      },
      "rollback after commit");
}

}  // namespace
}  // namespace sqlite_mt
