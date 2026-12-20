// Inserts, uniqueness and row ids (roadmap M2-5; ADR-0001 "Insert
// uniqueness at the statement", commit step 4, "Row ids"; FR-TX-02,
// FR-TX-04).

#include "transaction/transaction_manager.h"

#include "storage/key_range.h"
#include "storage/rowid.h"
#include "storage/versioned_table.h"
#include "support/interleaving.h"

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <limits>
#include <memory>
#include <set>
#include <stdexcept>
#include <string>
#include <thread>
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

void require(bool condition, const char* what) {
  if (!condition) throw std::runtime_error(what);
}

// --- Statement-time uniqueness -----------------------------------------------------

TEST(InsertTest, InsertOfACommittedKeyFailsAtTheStatement) {
  TransactionManager manager;
  VersionedTable table;
  commit_put(manager, table, "k", "v");
  auto txn = manager.begin();
  const Status status = txn->insert(table, "k", "again");
  EXPECT_EQ(status.code(), StatusCode::kConstraint);
  EXPECT_TRUE(txn->active());  // only the statement fails
  EXPECT_EQ(txn->get(table, "k").value().value, "v");
}

// A key committed after the snapshot is live in the newest accepted state:
// the statement fails at once instead of at commit (needed for savepoints
// and INSERT OR IGNORE later).
TEST(InsertTest, InsertOfAKeyCommittedAfterTheSnapshotAlsoFailsAtTheStatement) {
  TransactionManager manager;
  VersionedTable table;
  auto txn = manager.begin();
  commit_put(manager, table, "k", "theirs");
  EXPECT_EQ(txn->insert(table, "k", "mine").code(), StatusCode::kConstraint);
}

TEST(InsertTest, InsertOfAnOwnLiveKeyFailsAndAfterOwnDeleteSucceeds) {
  TransactionManager manager;
  VersionedTable table;
  auto txn = manager.begin();
  ASSERT_TRUE(txn->insert(table, "k", "1").ok());
  EXPECT_EQ(txn->insert(table, "k", "2").code(), StatusCode::kConstraint);
  txn->erase(table, "k");
  EXPECT_TRUE(txn->insert(table, "k", "3").ok());
  ASSERT_TRUE(manager.commit(*txn).ok());
  auto reader = manager.begin();
  EXPECT_EQ(reader->get(table, "k").value().value, "3");
}

TEST(InsertTest, InsertOfAKeyLiveAtTheSnapshotButDeletedSinceFailsAtTheStatement) {
  TransactionManager manager;
  VersionedTable table;
  commit_put(manager, table, "k", "v");
  auto txn = manager.begin();
  commit_erase(manager, table, "k");
  EXPECT_EQ(txn->insert(table, "k", "mine").code(), StatusCode::kConstraint);  // still in our view
}

// A staged delete of a key that was absent at the snapshot hides nothing of
// ours: the newest accepted version is still checked at the statement.
TEST(InsertTest, OwnBlindDeleteDoesNotHideAKeyCommittedAfterTheSnapshot) {
  TransactionManager manager;
  VersionedTable table;
  auto txn = manager.begin();
  txn->erase(table, "k");
  commit_put(manager, table, "k", "theirs");
  EXPECT_EQ(txn->insert(table, "k", "mine").code(), StatusCode::kConstraint);
}

// A failed insert tells the caller the key exists: that is a read. If the
// key is deleted before the commit, the history would not be serializable
// (write skew: U read y absent and deleted k; T saw k and wrote y).
TEST(InsertTest, AFailedInsertIsAReadValidatedAtCommit) {
  TransactionManager manager;
  VersionedTable table;
  commit_put(manager, table, "k", "v");
  auto t = manager.begin();
  auto u = manager.begin();
  EXPECT_FALSE(u->get(table, "y").value().found);
  u->erase(table, "k");
  ASSERT_TRUE(manager.commit(*u).ok());
  EXPECT_EQ(t->insert(table, "k", "dup").code(), StatusCode::kConstraint);  // live at T's snapshot
  t->put(table, "y", "dup");
  EXPECT_EQ(manager.commit(*t).code(), StatusCode::kConflict);
}

// The same when the insert failed on a key committed after the snapshot.
TEST(InsertTest, AFailedInsertOnANewerKeyIsAReadValidatedAtCommit) {
  TransactionManager manager;
  VersionedTable table;
  auto t = manager.begin();
  commit_put(manager, table, "k", "theirs");
  EXPECT_EQ(t->insert(table, "k", "dup").code(), StatusCode::kConstraint);
  commit_erase(manager, table, "k");
  t->put(table, "y", "dup");
  EXPECT_EQ(manager.commit(*t).code(), StatusCode::kConflict);
}

TEST(InsertTest, AFailedInsertWhoseKeyStaysLiveLetsTheTransactionCommit) {
  TransactionManager manager;
  VersionedTable table;
  commit_put(manager, table, "k", "v");
  auto t = manager.begin();
  EXPECT_EQ(t->insert(table, "k", "dup").code(), StatusCode::kConstraint);
  t->put(table, "y", "other");
  EXPECT_TRUE(manager.commit(*t).ok());
}

// A read-only transaction whose insert failed on a key committed after its
// snapshot has seen newer state: it cannot be serialized at its snapshot,
// so commit validates its reads (found by the M2-7 history checker).
TEST(InsertTest, AReadOnlyTransactionThatSawANewerKeyIsValidatedAtCommit) {
  TransactionManager manager;
  VersionedTable table;
  commit_put(manager, table, "x", "1");
  auto t = manager.begin();
  EXPECT_EQ(t->get(table, "x").value().value, "1");
  auto u = manager.begin();
  u->put(table, "x", "2");
  u->put(table, "k", "new");
  ASSERT_TRUE(manager.commit(*u).ok());
  EXPECT_EQ(t->insert(table, "k", "dup").code(), StatusCode::kConstraint);  // sees U's k
  EXPECT_EQ(manager.commit(*t).code(), StatusCode::kConflict);  // but U's x is newer than its read
}

TEST(InsertTest, AReadOnlyTransactionThatSawANewerKeyIsSerializedAtItsCommit) {
  TransactionManager manager;
  VersionedTable table;
  commit_put(manager, table, "x", "1");
  auto t = manager.begin();
  EXPECT_EQ(t->get(table, "x").value().value, "1");
  commit_put(manager, table, "k", "new");  // CTS 2
  EXPECT_EQ(t->insert(table, "k", "dup").code(), StatusCode::kConstraint);
  ASSERT_TRUE(manager.commit(*t).ok());
  EXPECT_EQ(t->commit_timestamp(), kNoTimestamp);   // no writes
  EXPECT_EQ(t->serialization_timestamp(), 2u);       // after the commit of k
}

// The validation of such a read-only commit includes its scans (step 2).
TEST(InsertTest, AReadOnlyTransactionThatSawANewerKeyHasItsScansValidated) {
  TransactionManager manager;
  VersionedTable table;
  auto t = manager.begin();
  EXPECT_TRUE(t->scan(table, KeyRange{"a", true, "c"}, 100).value().rows.empty());
  auto u = manager.begin();
  u->put(table, "b", "phantom");
  u->put(table, "k", "new");
  ASSERT_TRUE(manager.commit(*u).ok());
  EXPECT_EQ(t->insert(table, "k", "dup").code(), StatusCode::kConstraint);
  EXPECT_EQ(manager.commit(*t).code(), StatusCode::kConflict);
}

TEST(InsertTest, SerializationTimestampsOfPlainCommits) {
  TransactionManager manager;
  VersionedTable table;
  commit_put(manager, table, "x", "1");
  auto reader = manager.begin();
  (void)reader->get(table, "x");
  commit_put(manager, table, "x", "2");
  ASSERT_TRUE(manager.commit(*reader).ok());
  EXPECT_EQ(reader->serialization_timestamp(), 1u);  // its snapshot
  auto writer = manager.begin();
  writer->put(table, "y", "1");
  ASSERT_TRUE(manager.commit(*writer).ok());
  EXPECT_EQ(writer->commit_timestamp(), 3u);
  EXPECT_EQ(writer->serialization_timestamp(), 3u);
}

TEST(InsertTest, InsertAfterACommittedDeleteSucceeds) {
  TransactionManager manager;
  VersionedTable table;
  commit_put(manager, table, "k", "v");
  commit_erase(manager, table, "k");
  auto txn = manager.begin();
  EXPECT_TRUE(txn->insert(table, "k", "back").ok());
  EXPECT_TRUE(manager.commit(*txn).ok());
}

// --- Commit-time races (interleavings) ------------------------------------------------

// Two transactions insert the same new key: exactly one commits, the other
// gets CONSTRAINT (the key now exists), as a serial order would give.
TEST(InsertRaceTest, ConcurrentInsertsOfTheSameKeyOneCommitsTheOtherGetsConstraint) {
  TransactionManager manager;
  VersionedTable table;
  std::unique_ptr<Transaction> t1, t2;
  Status t1_insert, t2_insert, t1_commit, t2_commit;

  Interleaving schedule;
  const auto a = schedule.actor("T1");
  const auto b = schedule.actor("T2");
  schedule.step(a, "T1 inserts k", [&] { t1 = manager.begin(); t1_insert = t1->insert(table, "k", "t1"); });
  schedule.step(b, "T2 inserts k", [&] { t2 = manager.begin(); t2_insert = t2->insert(table, "k", "t2"); });
  schedule.step(a, "T1 commits", [&] { t1_commit = manager.commit(*t1); });
  schedule.step(b, "T2 commits", [&] { t2_commit = manager.commit(*t2); });
  ASSERT_EQ(schedule.run(5s), "");

  EXPECT_TRUE(t1_insert.ok());
  EXPECT_TRUE(t2_insert.ok());  // neither had committed at statement time
  EXPECT_TRUE(t1_commit.ok());
  EXPECT_EQ(t2_commit.code(), StatusCode::kConstraint);
  EXPECT_FALSE(t2->active());
}

// The get_or_create pattern: read k (absent), insert k. A racing insert
// fails both the absent read and the insert, all about the key T inserted,
// and the key is live: CONSTRAINT, so the caller can re-read it.
TEST(InsertRaceTest, GetOrCreateRaceReportsConstraint) {
  TransactionManager manager;
  VersionedTable table;
  std::unique_ptr<Transaction> t1;
  Status t1_commit;

  Interleaving schedule;
  const auto a = schedule.actor("T1");
  const auto b = schedule.actor("T2");
  schedule.step(a, "T1 gets k (absent) and inserts it", [&] {
    t1 = manager.begin();
    require(!t1->get(table, "k").value().found, "absent");
    require(t1->insert(table, "k", "t1").ok(), "insert");
  });
  schedule.step(b, "T2 inserts and commits k", [&] { commit_put(manager, table, "k", "t2"); });
  schedule.step(a, "T1 commits", [&] { t1_commit = manager.commit(*t1); });
  ASSERT_EQ(schedule.run(5s), "");
  EXPECT_EQ(t1_commit.code(), StatusCode::kConstraint);
}

// Insert, then another transaction inserts and deletes the same key: the
// key does not exist now, so this is a CONFLICT (retry), not CONSTRAINT.
TEST(InsertRaceTest, InsertThenConcurrentInsertAndDeleteReportsConflict) {
  TransactionManager manager;
  VersionedTable table;
  auto t1 = manager.begin();
  ASSERT_TRUE(t1->insert(table, "k", "t1").ok());
  commit_put(manager, table, "k", "t2");
  commit_erase(manager, table, "k");
  EXPECT_EQ(manager.commit(*t1).code(), StatusCode::kConflict);
}

// If anything else failed as well, the answer is CONFLICT: CONSTRAINT only
// when every failing check concerns a key the transaction inserted.
TEST(InsertRaceTest, AnInsertRaceTogetherWithAnotherConflictReportsConflict) {
  TransactionManager manager;
  VersionedTable table;
  commit_put(manager, table, "x", "1");
  auto t1 = manager.begin();
  (void)t1->get(table, "x");
  ASSERT_TRUE(t1->insert(table, "k", "t1").ok());
  commit_put(manager, table, "x", "2");  // unrelated read now stale
  commit_put(manager, table, "k", "t2"); // and the insert races
  EXPECT_EQ(manager.commit(*t1).code(), StatusCode::kConflict);
}

// Insert, delete and insert again is still an insert of a key that was
// absent: losing the race to another insert is CONSTRAINT.
TEST(InsertRaceTest, InsertDeleteReinsertThenARacingInsertReportsConstraint) {
  TransactionManager manager;
  VersionedTable table;
  auto t1 = manager.begin();
  ASSERT_TRUE(t1->insert(table, "k", "1").ok());
  t1->erase(table, "k");
  ASSERT_TRUE(t1->insert(table, "k", "2").ok());
  commit_put(manager, table, "k", "t2");
  EXPECT_EQ(manager.commit(*t1).code(), StatusCode::kConstraint);
}

TEST(InsertRaceTest, InsertThenUpdateThenARacingInsertReportsConstraint) {
  TransactionManager manager;
  VersionedTable table;
  auto t1 = manager.begin();
  ASSERT_TRUE(t1->insert(table, "k", "1").ok());
  t1->put(table, "k", "2");
  commit_put(manager, table, "k", "t2");
  EXPECT_EQ(manager.commit(*t1).code(), StatusCode::kConstraint);
}

// Step 2 leaves out keys this transaction wrote, so a scan of the range
// does not turn a lost insert race into CONFLICT ...
TEST(InsertRaceTest, ScanThenInsertThenARacingInsertOfTheSameKeyReportsConstraint) {
  TransactionManager manager;
  VersionedTable table;
  auto t1 = manager.begin();
  EXPECT_FALSE(t1->scan(table, KeyRange::all(), 100).value().more);
  ASSERT_TRUE(t1->insert(table, "k", "1").ok());
  commit_put(manager, table, "k", "t2");
  EXPECT_EQ(manager.commit(*t1).code(), StatusCode::kConstraint);
}

// ... but a phantom of another key in the scanned range is CONFLICT.
TEST(InsertRaceTest, ScanThenInsertThenARacingInsertOfAnotherKeyReportsConflict) {
  TransactionManager manager;
  VersionedTable table;
  auto t1 = manager.begin();
  EXPECT_FALSE(t1->scan(table, KeyRange::all(), 100).value().more);
  ASSERT_TRUE(t1->insert(table, "k", "1").ok());
  commit_put(manager, table, "m", "t2");
  EXPECT_EQ(manager.commit(*t1).code(), StatusCode::kConflict);
}

TEST(InsertRaceTest, InsertsOfDifferentKeysBothCommit) {
  TransactionManager manager;
  VersionedTable table;
  auto t1 = manager.begin();
  auto t2 = manager.begin();
  ASSERT_TRUE(t1->insert(table, "a", "1").ok());
  ASSERT_TRUE(t2->insert(table, "b", "2").ok());
  EXPECT_TRUE(manager.commit(*t1).ok());
  EXPECT_TRUE(manager.commit(*t2).ok());
}

// --- Row ids ------------------------------------------------------------------------

// Reports an error Result as a test failure instead of aborting the whole run.
std::int64_t rowid_or_fail(const Result<std::int64_t>& rowid) {
  EXPECT_TRUE(rowid.ok()) << rowid.status().to_string();
  return rowid.value_or(-1);
}

TEST(RowidTest, EncodingPreservesNumericOrder) {
  const std::int64_t values[] = {std::numeric_limits<std::int64_t>::min(), -1000, -1, 0, 1, 255, 256,
                                 std::numeric_limits<std::int64_t>::max()};
  for (std::size_t i = 0; i + 1 < sizeof(values) / sizeof(values[0]); ++i) {
    EXPECT_LT(encode_rowid(values[i]), encode_rowid(values[i + 1])) << values[i];
  }
  for (const std::int64_t v : values) EXPECT_EQ(decode_rowid(encode_rowid(v)).value(), v);
  EXPECT_EQ(decode_rowid("short").status().code(), StatusCode::kCorrupt);
}

TEST(RowidTest, ImplicitRowidsStartAtOneAndRollbackLeavesGaps) {
  TransactionManager manager;
  VersionedTable table;
  auto t1 = manager.begin();
  EXPECT_EQ(rowid_or_fail(t1->insert_with_new_rowid(table, "a")), 1);
  manager.rollback(*t1);
  auto t2 = manager.begin();
  EXPECT_EQ(rowid_or_fail(t2->insert_with_new_rowid(table, "b")), 2);  // 1 is not reused
  EXPECT_TRUE(manager.commit(*t2).ok());
}

TEST(RowidTest, AnExplicitRowidAheadOfTheCounterAdvancesIt) {
  TransactionManager manager;
  VersionedTable table;
  auto txn = manager.begin();
  ASSERT_TRUE(txn->insert_with_rowid(table, 100, "explicit").ok());
  EXPECT_EQ(table.rowids().next_value(), 101);  // moved past it, not onto it
  EXPECT_EQ(rowid_or_fail(txn->insert_with_new_rowid(table, "implicit")), 101);
  ASSERT_TRUE(manager.commit(*txn).ok());
  auto later = manager.begin();
  EXPECT_EQ(rowid_or_fail(later->insert_with_new_rowid(table, "next")), 102);
}

TEST(RowidTest, AnImplicitRowidThatIsAlreadyLiveIsSkipped) {
  TransactionManager manager;
  VersionedTable table;
  commit_put(manager, table, encode_rowid(1), "written without the counter");
  auto txn = manager.begin();
  EXPECT_EQ(rowid_or_fail(txn->insert_with_new_rowid(table, "x")), 2);
}

// Skipping a live id is not a read: the caller never saw it, so deleting
// that row concurrently does not fail the commit.
TEST(RowidTest, ASkippedLiveRowidIsNotARead) {
  TransactionManager manager;
  VersionedTable table;
  commit_put(manager, table, encode_rowid(1), "written without the counter");
  auto txn = manager.begin();
  EXPECT_EQ(rowid_or_fail(txn->insert_with_new_rowid(table, "x")), 2);
  commit_erase(manager, table, encode_rowid(1));
  EXPECT_TRUE(manager.commit(*txn).ok());
}

TEST(RowidTest, TheCounterSaturatesInsteadOfOverflowing) {
  TransactionManager manager;
  VersionedTable table;
  auto txn = manager.begin();
  ASSERT_TRUE(txn->insert_with_rowid(table, std::numeric_limits<std::int64_t>::max(), "last").ok());
  const auto next = txn->insert_with_new_rowid(table, "beyond");
  EXPECT_EQ(next.status().code(), StatusCode::kLimitExceeded);
  EXPECT_EQ(table.rowids().next_value(), std::numeric_limits<std::int64_t>::max());  // stays put
}

// Saturation under contention: the last 101 ids are each handed out once,
// INT64_MAX among them, and every later allocation fails.
TEST(RowidTest, TheCounterSaturatesOnceUnderContention) {
  RowidCounter counter;
  constexpr std::int64_t kMax = std::numeric_limits<std::int64_t>::max();
  counter.advance_past(kMax - 101);
  std::vector<std::vector<std::int64_t>> got(8);
  std::atomic<int> failures{0};
  std::vector<std::thread> threads;
  for (std::size_t t = 0; t < got.size(); ++t) {
    threads.emplace_back([&, t] {
      for (int i = 0; i < 40; ++i) {
        const Result<std::int64_t> id = counter.allocate();
        if (id.ok()) {
          got[t].push_back(id.value());
        } else {
          EXPECT_EQ(id.status().code(), StatusCode::kLimitExceeded);
          ++failures;
        }
      }
    });
  }
  for (std::thread& thread : threads) thread.join();
  std::set<std::int64_t> ids;
  std::size_t total = 0;
  for (const auto& list : got) {
    ids.insert(list.begin(), list.end());
    total += list.size();
  }
  EXPECT_EQ(total, 101u);
  EXPECT_EQ(ids.size(), 101u);  // no id twice
  EXPECT_EQ(*ids.begin(), kMax - 100);
  EXPECT_EQ(*ids.rbegin(), kMax);
  EXPECT_EQ(failures.load(), 8 * 40 - 101);
  EXPECT_EQ(counter.allocate().status().code(), StatusCode::kLimitExceeded);
}

TEST(RowidTest, NegativeExplicitRowidsDoNotMoveTheCounter) {
  TransactionManager manager;
  VersionedTable table;
  auto txn = manager.begin();
  ASSERT_TRUE(txn->insert_with_rowid(table, -5, "negative").ok());
  EXPECT_EQ(rowid_or_fail(txn->insert_with_new_rowid(table, "x")), 1);
}

// Concurrent implicit inserts never conflict with each other: rowids come
// from the counter outside validation (FR-TX-02). TSan checks the counter.
TEST(RowidConcurrencyTest, ConcurrentImplicitInsertsAllCommitWithDistinctRowids) {
  TransactionManager manager;
  VersionedTable table;
  std::vector<std::thread> threads;
  std::vector<std::vector<std::int64_t>> ids(4);
  std::atomic<int> failures{0};
  for (int t = 0; t < 4; ++t) {
    threads.emplace_back([&, t] {
      for (int i = 0; i < 100; ++i) {
        auto txn = manager.begin();
        const Result<std::int64_t> id = txn->insert_with_new_rowid(table, "row");
        if (!id.ok() || !manager.commit(*txn).ok()) {
          ++failures;
          continue;
        }
        ids[static_cast<std::size_t>(t)].push_back(id.value());
      }
    });
  }
  for (std::thread& thread : threads) thread.join();
  EXPECT_EQ(failures.load(), 0);
  std::set<std::int64_t> all;
  for (const auto& list : ids) all.insert(list.begin(), list.end());
  EXPECT_EQ(all.size(), 400u);
}

}  // namespace
}  // namespace sqlite_mt
