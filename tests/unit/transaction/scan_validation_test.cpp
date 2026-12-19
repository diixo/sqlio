// Range scans in transactions: scan sets and commit-time range
// re-validation (roadmap M2-4; ADR-0001 "Execution" and commit step 2;
// FR-TX-04, FR-TX-07).

#include "transaction/transaction_manager.h"

#include "core/test_points.h"
#include "storage/versioned_table.h"
#include "support/interleaving.h"

#include <gtest/gtest.h>

#include <chrono>
#include <memory>
#include <new>
#include <stdexcept>
#include <string>
#include <vector>

namespace sqlite_mt {
namespace {

using namespace std::chrono_literals;
using test_support::Interleaving;

void commit_put(TransactionManager& manager, VersionedTable& table, const std::string& key,
                const std::string& value) {
  auto txn = manager.begin();
  txn->put(table, key, value);
  ASSERT_TRUE(manager.commit(*txn).ok());
}

void commit_erase(TransactionManager& manager, VersionedTable& table, const std::string& key) {
  auto txn = manager.begin();
  txn->erase(table, key);
  ASSERT_TRUE(manager.commit(*txn).ok());
}

// Scans the whole range in batches; returns "key=value" strings.
std::vector<std::string> scan_all(Transaction& txn, VersionedTable& table, KeyRange range,
                                  std::size_t batch_size = 2) {
  std::vector<std::string> rows;
  for (int guard = 0; guard < 10000; ++guard) {
    const VersionedTable::ScanBatch batch = txn.scan(table, range, batch_size).value();
    for (const auto& row : batch.rows) rows.push_back(row.key + "=" + row.value);
    if (!batch.more) return rows;
    range = range.resume_after(batch.resume_key);
  }
  ADD_FAILURE() << "scan did not terminate";
  return rows;
}

void require(bool condition, const char* what) {
  if (!condition) throw std::runtime_error(what);
}

// --- Own writes in scans (FR-TX-07) --------------------------------------------

TEST(TransactionScanTest, ScansShowOwnInsertsUpdatesAndDeletes) {
  TransactionManager manager;
  VersionedTable table;
  for (const char* key : {"b", "d", "f"}) commit_put(manager, table, key, "committed");
  auto txn = manager.begin();
  txn->put(table, "a", "mine");    // own insert before the first committed key
  txn->put(table, "d", "changed"); // own update
  txn->erase(table, "f");          // own delete
  txn->put(table, "e", "mine");    // own insert between committed keys
  txn->put(table, "z", "outside"); // outside the scanned range
  EXPECT_EQ(scan_all(*txn, table, KeyRange::before("y")),
            (std::vector<std::string>{"a=mine", "b=committed", "d=changed", "e=mine"}));
  EXPECT_TRUE(manager.commit(*txn).ok());
}

// --- Single-threaded: no self-conflicts -------------------------------------------

TEST(TransactionScanTest, WriteThenScanAndDeleteThenScanCommit) {
  TransactionManager manager;
  VersionedTable table;
  for (const char* key : {"a", "b", "c"}) commit_put(manager, table, key, "1");
  auto txn = manager.begin();
  txn->put(table, "b", "2");
  txn->erase(table, "c");
  txn->put(table, "d", "new");
  (void)scan_all(*txn, table, KeyRange::all());
  EXPECT_TRUE(manager.commit(*txn).ok());
}

TEST(TransactionScanTest, LimitScanThenWriteCommits) {
  TransactionManager manager;
  VersionedTable table;
  for (const char* key : {"a", "b", "c", "d"}) commit_put(manager, table, key, "1");
  auto txn = manager.begin();
  const auto first = txn->scan(table, KeyRange::all(), 1).value();  // LIMIT 1: one batch only
  ASSERT_EQ(first.rows.size(), 1u);
  EXPECT_TRUE(first.more);
  txn->put(table, "a", "2");
  EXPECT_TRUE(manager.commit(*txn).ok());
}

// --- Anomalies through scans (interleavings) ----------------------------------------

// Write skew through a scan with value-only updates ("doctors on call"): each
// transaction counts the doctors on call by scanning, then takes one off.
// The scanned keys never change, only values and CTS, so validating key sets
// alone would let both commit (ADR-0001, review finding of M0).
TEST(TransactionScanAnomalyTest, WriteSkewThroughAScanWithValueOnlyUpdatesIsCaught) {
  TransactionManager manager;
  VersionedTable doctors;
  commit_put(manager, doctors, "alice", "on");
  commit_put(manager, doctors, "bob", "on");
  std::unique_ptr<Transaction> t1, t2;
  Status t1_commit, t2_commit;

  auto count_on_call = [&](Transaction& txn) {
    int on = 0;
    for (const std::string& row : scan_all(txn, doctors, KeyRange::all())) {
      if (row.size() > 3 && row.compare(row.size() - 3, 3, "=on") == 0) ++on;
    }
    return on;
  };

  Interleaving schedule;
  const auto a = schedule.actor("T1");
  const auto b = schedule.actor("T2");
  schedule.step(a, "T1 counts 2 on call", [&] {
    t1 = manager.begin();
    require(count_on_call(*t1) == 2, "T1 count");
  });
  schedule.step(b, "T2 counts 2 on call", [&] {
    t2 = manager.begin();
    require(count_on_call(*t2) == 2, "T2 count");
  });
  schedule.step(a, "T1 takes alice off", [&] { t1->put(doctors, "alice", "off"); });
  schedule.step(b, "T2 takes bob off", [&] { t2->put(doctors, "bob", "off"); });
  schedule.step(a, "T1 commits", [&] { t1_commit = manager.commit(*t1); });
  schedule.step(b, "T2 commits", [&] { t2_commit = manager.commit(*t2); });
  ASSERT_EQ(schedule.run(5s), "");
  EXPECT_TRUE(t1_commit.ok());
  EXPECT_EQ(t2_commit.code(), StatusCode::kConflict);
}

// One scenario per kind of concurrent change inside the scanned range.
struct RangeChange {
  const char* name;
  void (*apply)(TransactionManager&, VersionedTable&);
  bool conflicts;
};

const RangeChange kChanges[] = {
    {"phantom insert inside the range",
     [](TransactionManager& m, VersionedTable& t) { commit_put(m, t, "c", "new"); }, true},
    {"phantom delete inside the range",
     [](TransactionManager& m, VersionedTable& t) { commit_erase(m, t, "b"); }, true},
    {"delete plus insert inside the range",
     [](TransactionManager& m, VersionedTable& t) {
       commit_erase(m, t, "b");
       commit_put(m, t, "c", "new");
     },
     true},
    {"value update inside the range",
     [](TransactionManager& m, VersionedTable& t) { commit_put(m, t, "d", "changed"); }, true},
    {"insert outside the range",
     [](TransactionManager& m, VersionedTable& t) { commit_put(m, t, "x", "new"); }, false},
    {"update outside the range",
     [](TransactionManager& m, VersionedTable& t) { commit_put(m, t, "z", "changed"); }, false},
};

TEST(TransactionScanAnomalyTest, ConcurrentChangesConflictOnlyInsideTheScannedRange) {
  for (const RangeChange& change : kChanges) {
    SCOPED_TRACE(change.name);
    TransactionManager manager;
    VersionedTable table, other;
    for (const char* key : {"b", "d", "z"}) commit_put(manager, table, key, "1");
    std::unique_ptr<Transaction> t1;
    Status t1_commit;

    Interleaving schedule;
    const auto a = schedule.actor("T1");
    const auto b = schedule.actor("T2");
    schedule.step(a, "T1 scans [a, m) and writes elsewhere", [&] {
      t1 = manager.begin();
      (void)scan_all(*t1, table, KeyRange::between("a", "m"));
      t1->put(other, "log", "scanned");  // makes T1 a writing transaction
    });
    schedule.step(b, "T2 changes the table", [&] { change.apply(manager, table); });
    schedule.step(a, "T1 commits", [&] { t1_commit = manager.commit(*t1); });
    ASSERT_EQ(schedule.run(5s), "");
    if (change.conflicts) {
      EXPECT_EQ(t1_commit.code(), StatusCode::kConflict);
    } else {
      EXPECT_TRUE(t1_commit.ok());
    }
  }
}

// A scan stopped early (LIMIT) covers only what it looked at: an insert
// beyond the last key examined does not conflict, one inside does.
TEST(TransactionScanAnomalyTest, AnEarlyStoppedScanCoversOnlyWhatItExamined) {
  for (const bool inside : {true, false}) {
    SCOPED_TRACE(inside ? "insert inside the covered part" : "insert beyond it");
    TransactionManager manager;
    VersionedTable table, other;
    for (const char* key : {"b", "d", "f", "h"}) commit_put(manager, table, key, "1");
    auto t1 = manager.begin();
    const auto batch = t1->scan(table, KeyRange::all(), 2).value();  // b, d
    ASSERT_EQ(batch.rows.size(), 2u);
    ASSERT_TRUE(batch.more);
    t1->put(other, "log", "x");
    commit_put(manager, table, inside ? "c" : "e", "new");  // c < d < e
    const Status status = manager.commit(*t1);
    if (inside) {
      EXPECT_EQ(status.code(), StatusCode::kConflict);
    } else {
      EXPECT_TRUE(status.ok());
    }
  }
}

// A change in a later batch of a multi-batch scan is caught too: every
// batch records its own covered range, including resumed ones.
TEST(TransactionScanAnomalyTest, AChangeInALaterBatchIsCaught) {
  for (const bool inside : {true, false}) {
    SCOPED_TRACE(inside ? "insert g, inside the second batch" : "insert x, outside the range");
    TransactionManager manager;
    VersionedTable table, other;
    for (const char* key : {"b", "d", "f", "h"}) commit_put(manager, table, key, "1");
    auto t1 = manager.begin();
    EXPECT_EQ(scan_all(*t1, table, KeyRange::between("a", "m"), 2).size(), 4u);  // two batches
    t1->put(other, "log", "x");
    commit_put(manager, table, inside ? "g" : "x", "new");
    const Status status = manager.commit(*t1);
    if (inside) {
      EXPECT_EQ(status.code(), StatusCode::kConflict);
    } else {
      EXPECT_TRUE(status.ok());
    }
  }
}

// A batch cut short by the visit limit covers every key it examined, even
// tombstones after its last row: an insert among them conflicts, one after
// the examined part does not.
TEST(TransactionScanAnomalyTest, AVisitLimitedBatchCoversTheTombstonesItExamined) {
  for (const bool inside : {true, false}) {
    SCOPED_TRACE(inside ? "insert among the examined tombstones" : "insert after them");
    TransactionManager manager;
    VersionedTable table, other;
    {
      auto txn = manager.begin();
      txn->put(table, "a", "live");
      for (int i = 0; i < 600; ++i) txn->put(table, "k" + std::to_string(1000 + i), "v");
      ASSERT_TRUE(manager.commit(*txn).ok());
    }
    {
      auto txn = manager.begin();
      for (int i = 0; i < 600; ++i) txn->erase(table, "k" + std::to_string(1000 + i));
      ASSERT_TRUE(manager.commit(*txn).ok());
    }
    auto t1 = manager.begin();
    const auto batch = t1->scan(table, KeyRange::all(), 1).value();
    ASSERT_EQ(batch.rows.size(), 1u);  // "a"
    ASSERT_TRUE(batch.more);
    ASSERT_GT(batch.resume_key, "k1100");  // the visit limit stopped it among the tombstones
    ASSERT_LT(batch.resume_key, "k1599");
    t1->put(other, "log", "x");
    commit_put(manager, table, inside ? "k1100x" : "k1599x", "new");
    const Status status = manager.commit(*t1);
    if (inside) {
      EXPECT_EQ(status.code(), StatusCode::kConflict);
    } else {
      EXPECT_TRUE(status.ok());
    }
  }
}

// Running out of memory while re-validating scans rolls back cleanly.
TEST(TransactionScanTest, OutOfMemoryDuringScanValidationRollsBack) {
  if (!test_points::enabled()) GTEST_SKIP() << "built without test points";
  TransactionManager manager;
  VersionedTable table, other;
  commit_put(manager, table, "a", "1");
  auto t1 = manager.begin();
  (void)scan_all(*t1, table, KeyRange::all());
  t1->put(other, "log", "x");
  {
    test_points::ScopedHandler fail("transaction.transaction_manager.scan_still_current",
                                    [] { throw std::bad_alloc(); });
    EXPECT_EQ(manager.commit(*t1).code(), StatusCode::kNoMemory);
  }
  EXPECT_FALSE(t1->active());
  EXPECT_EQ(manager.snapshots().active_count(), 0u);
}

// Own writes are excluded from both sides of the comparison: a concurrent
// change to a key the transaction itself wrote is caught by write
// validation (step 3), not reported twice or missed.
TEST(TransactionScanAnomalyTest, ConcurrentChangeToAnOwnWrittenKeyIsCaughtByWriteValidation) {
  TransactionManager manager;
  VersionedTable table;
  for (const char* key : {"a", "b"}) commit_put(manager, table, key, "1");
  auto t1 = manager.begin();
  t1->put(table, "b", "mine");
  (void)scan_all(*t1, table, KeyRange::all());
  commit_put(manager, table, "b", "theirs");
  EXPECT_EQ(manager.commit(*t1).code(), StatusCode::kConflict);
}

// Many tombstones: scan batches may be empty while more is true; the covered
// range still advances and re-validation succeeds without changes.
TEST(TransactionScanTest, ScansOverManyTombstonesValidateCorrectly) {
  TransactionManager manager;
  VersionedTable table, other;
  {
    auto txn = manager.begin();
    for (int i = 0; i < 600; ++i) txn->put(table, "k" + std::to_string(1000 + i), "v");
    txn->put(table, "zz", "live");
    ASSERT_TRUE(manager.commit(*txn).ok());
  }
  {
    auto txn = manager.begin();
    for (int i = 0; i < 600; ++i) txn->erase(table, "k" + std::to_string(1000 + i));
    ASSERT_TRUE(manager.commit(*txn).ok());
  }
  auto t1 = manager.begin();
  EXPECT_EQ(scan_all(*t1, table, KeyRange::all(), 4), (std::vector<std::string>{"zz=live"}));
  t1->put(other, "log", "x");
  EXPECT_TRUE(manager.commit(*t1).ok());
}

}  // namespace
}  // namespace sqlite_mt
