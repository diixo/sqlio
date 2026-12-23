// Cursors that outlive their transaction's commit (roadmap M2-8b; ADR-0001
// "Statements and cursors"; FR-TX-08).

#include "transaction/transaction_manager.h"

#include "core/test_points.h"
#include "storage/versioned_table.h"

#include <gtest/gtest.h>

#include <memory>
#include <new>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace sqlite_mt {
namespace {

void seed(TransactionManager& manager, VersionedTable& table, const std::string& key,
          const std::string& value) {
  auto txn = manager.begin();
  txn->put(table, key, value);
  ASSERT_TRUE(manager.commit(*txn).ok());
}

std::unique_ptr<Cursor> open(Transaction& txn, VersionedTable& table,
                             KeyRange range = KeyRange::all()) {
  Result<std::unique_ptr<Cursor>> cursor = txn.open_cursor(table, std::move(range));
  // Thrown, so a failed open fails the test instead of crashing it.
  if (!cursor.ok()) throw std::runtime_error("open_cursor: " + cursor.status().to_string());
  return std::move(cursor).value();
}

// "key=value" for every row of one batch.
std::vector<std::string> rows_of(const Result<VersionedTable::ScanBatch>& batch) {
  std::vector<std::string> rows;
  if (!batch.ok()) {
    rows.push_back("<" + batch.status().to_string() + ">");
    return rows;
  }
  for (const auto& row : batch.value().rows) rows.push_back(row.key + "=" + row.value);
  return rows;
}

// All remaining rows, in batches of `batch_size`.
std::vector<std::string> drain(Cursor& cursor, std::size_t batch_size = 100) {
  std::vector<std::string> rows;
  for (int guard = 0; guard < 10000; ++guard) {
    const Result<VersionedTable::ScanBatch> batch = cursor.next(batch_size);
    const std::vector<std::string> part = rows_of(batch);
    rows.insert(rows.end(), part.begin(), part.end());
    if (!batch.ok() || !batch.value().more) break;
  }
  return rows;
}

using Rows = std::vector<std::string>;

// M4.5-6b, ADR-0001, FR-TX-03/04/07. The unread part of a descending
// cursor is below its last key. After commit it includes the frozen writes.
TEST(CursorTest, ReverseCursorKeepsItsLowerRangeAfterCommit) {
  TransactionManager manager;
  VersionedTable table;
  for (const char* key : {"a", "b", "c", "d", "e", "f"}) seed(manager, table, key, key);
  auto txn = manager.begin();
  KeyRange range = KeyRange::between("b", "f");
  range.reverse = true;
  auto cursor = open(*txn, table, range);
  EXPECT_EQ(rows_of(cursor->next(1)), (Rows{"e=e"}));
  txn->put(table, "cc", "insert");
  txn->put(table, "c", "own");
  txn->erase(table, "d");
  seed(manager, table, "a", "outside");
  ASSERT_TRUE(manager.commit(*txn).ok());
  seed(manager, table, "b", "later");
  EXPECT_EQ(drain(*cursor, 1), (Rows{"cc=insert", "c=own", "b=b"}));
  EXPECT_TRUE(cursor->exhausted());
}

// A newly created table can have all of its rows in the private write
// set. LIMIT must not materialize them all in the first batch.
TEST(CursorTest, ReverseCursorBatchesPrivateInserts) {
  TransactionManager manager;
  VersionedTable table;
  auto txn = manager.begin();
  for (const char* key : {"a", "b", "c", "d", "e", "f"}) txn->put(table, key, key);
  KeyRange range = KeyRange::between("b", "f");
  range.reverse = true;
  auto cursor = open(*txn, table, range);
  EXPECT_EQ(rows_of(cursor->next(1)), (Rows{"e=e"}));
  ASSERT_TRUE(manager.commit(*txn).ok());
  EXPECT_EQ(rows_of(cursor->next(1)), (Rows{"d=d"}));
  EXPECT_EQ(drain(*cursor, 1), (Rows{"c=c", "b=b"}));
  EXPECT_TRUE(cursor->exhausted());
}

// A batch cut short by the transaction's own inserts (more of them than the
// batch holds) covers the suffix down to the last own key it took: a
// concurrent commit inside it conflicts; one below it only while the
// cursor stays open (its remainder is validated then).
TEST(CursorTest, AReverseBatchCutByOwnInsertsCoversItsSuffix) {
  for (const bool close : {false, true}) {
    for (const char* changed : {"ea", "cb"}) {
      SCOPED_TRACE(changed);
      SCOPED_TRACE(close);
      TransactionManager manager;
      VersionedTable table;
      seed(manager, table, "a", "1");
      auto txn = manager.begin();
      for (const char* key : {"c", "d", "e"}) txn->put(table, key, key);
      KeyRange range = KeyRange::between("b", "f");
      range.reverse = true;
      auto cursor = open(*txn, table, range);
      EXPECT_EQ(rows_of(cursor->next(1)), (Rows{"e=e"}));
      if (close) cursor->close();
      seed(manager, table, changed, "changed");
      const bool conflict = std::string(changed) == "ea" || !close;
      EXPECT_EQ(manager.commit(*txn).code(), conflict ? StatusCode::kConflict : StatusCode::kOk);
    }
  }
}

TEST(CursorTest, ReverseScanValidatesTheCoveredSuffixAndAnyOpenRemainder) {
  for (const bool close : {false, true}) {
    for (const char* changed : {"a", "b", "c", "d", "e", "f"}) {
      SCOPED_TRACE(changed);
      SCOPED_TRACE(close);
      TransactionManager manager;
      VersionedTable table;
      seed(manager, table, "b", "2");
      seed(manager, table, "d", "4");
      auto txn = manager.begin();
      KeyRange range = KeyRange::between("b", "f");
      range.reverse = true;
      auto cursor = open(*txn, table, range);
      EXPECT_EQ(rows_of(cursor->next(1)), (Rows{"d=4"}));
      if (close) cursor->close();
      txn->put(table, "z", "own");
      seed(manager, table, changed, "changed");
      const bool conflict = *changed >= (close ? 'd' : 'b') && *changed < 'f';
      EXPECT_EQ(manager.commit(*txn).code(), conflict ? StatusCode::kConflict : StatusCode::kOk);
    }
  }
}

// The ADR's case: the rest of the result after commit is the state at the
// transaction's commit point, its own writes included (as in SQLite).
TEST(CursorTest, ReadsTheRestAfterCommitAsTheStateAtTheCommitPoint) {
  TransactionManager manager;
  VersionedTable table;
  seed(manager, table, "a", "1");
  seed(manager, table, "c", "3");
  seed(manager, table, "e", "5");
  auto txn = manager.begin();
  auto cursor = open(*txn, table);
  ASSERT_NE(cursor, nullptr);
  EXPECT_EQ(rows_of(cursor->next(1)), (Rows{"a=1"}));
  ASSERT_TRUE(txn->insert(table, "b", "own").ok());
  txn->put(table, "c", "changed");
  txn->erase(table, "e");
  ASSERT_TRUE(manager.commit(*txn).ok());
  EXPECT_EQ(drain(*cursor), (Rows{"b=own", "c=changed"}));
  EXPECT_TRUE(cursor->exhausted());
}

TEST(CursorTest, ACursorOpenedAfterAnOwnInsertReturnsThatRowAfterCommit) {
  TransactionManager manager;
  VersionedTable table;
  auto txn = manager.begin();
  ASSERT_TRUE(txn->insert(table, "k", "v").ok());
  auto cursor = open(*txn, table);
  ASSERT_TRUE(manager.commit(*txn).ok());
  EXPECT_EQ(drain(*cursor), (Rows{"k=v"}));
}

// Before commit the cursor reads through its transaction: own writes made
// after it was opened show up in later batches.
TEST(CursorTest, BeforeCommitACursorSeesOwnWritesAsItGoes) {
  TransactionManager manager;
  VersionedTable table;
  seed(manager, table, "a", "1");
  seed(manager, table, "c", "3");
  auto txn = manager.begin();
  auto cursor = open(*txn, table);
  EXPECT_EQ(rows_of(cursor->next(1)), (Rows{"a=1"}));
  txn->put(table, "b", "own");
  EXPECT_EQ(drain(*cursor), (Rows{"b=own", "c=3"}));
  EXPECT_TRUE(manager.commit(*txn).ok());
}

// A concurrent commit changing a row the open cursor has not read yet makes
// the commit conflict: the rest of the result could not be the state at
// the commit point otherwise.
TEST(CursorTest, AChangeInTheUnreadRangeMakesTheCommitConflict) {
  TransactionManager manager;
  VersionedTable table;
  seed(manager, table, "a", "1");
  seed(manager, table, "c", "3");
  auto txn = manager.begin();
  auto cursor = open(*txn, table);
  EXPECT_EQ(rows_of(cursor->next(1)), (Rows{"a=1"}));
  txn->put(table, "x", "own");
  seed(manager, table, "c", "concurrent");
  EXPECT_EQ(manager.commit(*txn).code(), StatusCode::kConflict);
  EXPECT_EQ(cursor->next(10).status().code(), StatusCode::kMisuse);  // rolled back
}

TEST(CursorTest, APhantomInTheUnreadRangeMakesTheCommitConflict) {
  TransactionManager manager;
  VersionedTable table;
  seed(manager, table, "a", "1");
  auto txn = manager.begin();
  auto cursor = open(*txn, table);
  EXPECT_EQ(rows_of(cursor->next(1)), (Rows{"a=1"}));
  txn->put(table, "x", "own");
  seed(manager, table, "b", "phantom");
  EXPECT_EQ(manager.commit(*txn).code(), StatusCode::kConflict);
}

// Only the cursor's own range is extended: a change outside it is not a
// conflict, and the transaction's own write in the range is read back.
TEST(CursorTest, ChangesOutsideTheCursorRangeDoNotConflict) {
  TransactionManager manager;
  VersionedTable table;
  seed(manager, table, "a", "1");
  seed(manager, table, "m", "2");
  seed(manager, table, "z", "3");
  auto txn = manager.begin();
  auto cursor = open(*txn, table, KeyRange::between("a", "n"));
  EXPECT_EQ(rows_of(cursor->next(1)), (Rows{"a=1"}));
  txn->put(table, "m", "own");
  seed(manager, table, "z", "concurrent");
  ASSERT_TRUE(manager.commit(*txn).ok());
  EXPECT_EQ(drain(*cursor), (Rows{"m=own"}));
}

// A key the transaction writes in the unread range is left out of the
// scan check (step 2) but a concurrent change to it fails step 3.
TEST(CursorTest, AConcurrentChangeToAnOwnKeyInTheUnreadRangeConflicts) {
  TransactionManager manager;
  VersionedTable table;
  seed(manager, table, "a", "1");
  seed(manager, table, "m", "2");
  auto txn = manager.begin();
  auto cursor = open(*txn, table);
  EXPECT_EQ(rows_of(cursor->next(1)), (Rows{"a=1"}));
  txn->put(table, "m", "own");
  seed(manager, table, "m", "concurrent");
  EXPECT_EQ(manager.commit(*txn).code(), StatusCode::kConflict);
}

// Commits after ours do not show up in the rest of the result.
TEST(CursorTest, LaterCommitsAreInvisibleToACursorAfterCommit) {
  TransactionManager manager;
  VersionedTable table;
  seed(manager, table, "a", "1");
  seed(manager, table, "b", "2");
  auto txn = manager.begin();
  auto cursor = open(*txn, table);
  txn->put(table, "x", "own");
  ASSERT_TRUE(manager.commit(*txn).ok());
  seed(manager, table, "b", "later");
  seed(manager, table, "c", "later");
  EXPECT_EQ(drain(*cursor), (Rows{"a=1", "b=2", "x=own"}));
}

// A read-only transaction is serialized at its snapshot: its cursor keeps
// reading the snapshot, and a concurrent change does not fail the commit.
TEST(CursorTest, AReadOnlyTransactionsCursorKeepsItsSnapshot) {
  TransactionManager manager;
  VersionedTable table;
  seed(manager, table, "a", "1");
  seed(manager, table, "b", "2");
  auto txn = manager.begin();
  auto cursor = open(*txn, table);
  EXPECT_EQ(rows_of(cursor->next(1)), (Rows{"a=1"}));
  seed(manager, table, "b", "concurrent");
  ASSERT_TRUE(manager.commit(*txn).ok());
  EXPECT_EQ(drain(*cursor), (Rows{"b=2"}));
}

// A read-only transaction that observed newer state is validated and
// serialized at its commit point, so its open cursor's unread range is
// validated too.
TEST(CursorTest, AValidatedReadOnlyTransactionsCursorRangeIsValidated) {
  TransactionManager manager;
  VersionedTable table;
  seed(manager, table, "a", "1");
  seed(manager, table, "b", "2");
  auto txn = manager.begin();
  auto cursor = open(*txn, table, KeyRange::between("a", "c"));
  EXPECT_EQ(rows_of(cursor->next(1)), (Rows{"a=1"}));
  seed(manager, table, "k", "newer");
  EXPECT_EQ(txn->insert(table, "k", "mine").code(), StatusCode::kConstraint);  // observed
  seed(manager, table, "b", "concurrent");
  EXPECT_EQ(manager.commit(*txn).code(), StatusCode::kConflict);
}

// The same transaction without the concurrent change commits, and its
// cursor then reads the state at the commit point.
TEST(CursorTest, AValidatedReadOnlyTransactionsCursorReadsAfterCommit) {
  TransactionManager manager;
  VersionedTable table;
  seed(manager, table, "a", "1");
  seed(manager, table, "b", "2");
  auto txn = manager.begin();
  auto cursor = open(*txn, table, KeyRange::between("a", "c"));
  EXPECT_EQ(rows_of(cursor->next(1)), (Rows{"a=1"}));
  seed(manager, table, "k", "newer");
  EXPECT_EQ(txn->insert(table, "k", "mine").code(), StatusCode::kConstraint);  // observed
  ASSERT_TRUE(manager.commit(*txn).ok());
  EXPECT_EQ(txn->serialization_timestamp(), 3u);
  seed(manager, table, "b", "later");
  EXPECT_EQ(drain(*cursor), (Rows{"b=2"}));
}

// A transaction without writes still commits after its snapshot expired,
// open cursor or not; the expired cursor ends instead.
TEST(CursorTest, AnExpiredCursorDoesNotFailAValidatedReadOnlyCommit) {
  TransactionManager manager;
  VersionedTable table;
  seed(manager, table, "a", "1");
  auto txn = manager.begin();
  auto cursor = open(*txn, table);
  seed(manager, table, "k", "newer");
  EXPECT_EQ(txn->insert(table, "k", "mine").code(), StatusCode::kConstraint);  // observed
  seed(manager, table, "b", "2");
  GcLimits limits;
  limits.max_snapshot_lag = 1;
  ASSERT_EQ(manager.collect_garbage({&table}, limits).registrations_expired, 2u);
  EXPECT_TRUE(manager.commit(*txn).ok());
  EXPECT_EQ(cursor->next(10).status().code(), StatusCode::kSnapshotTooOld);
  EXPECT_EQ(manager.snapshots().active_count(), 0u);
}

// Running out of memory while extending the cursors rolls the transaction
// back (kNoMemory) and its cursors with it.
TEST(CursorTest, OutOfMemoryWhileExtendingRollsBack) {
  if (!test_points::enabled()) GTEST_SKIP() << "test points are compiled out";
  TransactionManager manager;
  VersionedTable table;
  seed(manager, table, "a", "1");
  auto txn = manager.begin();
  auto cursor = open(*txn, table);
  txn->put(table, "x", "own");
  {
    test_points::ScopedHandler fail("transaction.transaction.extend_open_cursors",
                                    [] { throw std::bad_alloc(); });
    EXPECT_EQ(manager.commit(*txn).code(), StatusCode::kNoMemory);
  }
  EXPECT_FALSE(txn->active());
  EXPECT_EQ(cursor->next(10).status().code(), StatusCode::kMisuse);
  EXPECT_EQ(manager.visible_ts(), 1u);
  EXPECT_EQ(manager.snapshots().active_count(), 0u);
}

// The extension reads the whole unread range in several internal batches.
TEST(CursorTest, ALongUnreadRangeIsExtendedAndReadCorrectly) {
  TransactionManager manager;
  VersionedTable table;
  {
    auto txn = manager.begin();
    for (int i = 0; i < 700; ++i) txn->put(table, "k" + std::to_string(1000 + i), "v");
    ASSERT_TRUE(manager.commit(*txn).ok());
  }
  auto txn = manager.begin();
  auto cursor = open(*txn, table);
  EXPECT_EQ(cursor->next(1).value().rows.size(), 1u);
  txn->put(table, "k1650", "own");
  ASSERT_TRUE(manager.commit(*txn).ok());
  const Rows rest = drain(*cursor, 50);
  ASSERT_EQ(rest.size(), 699u);
  EXPECT_EQ(rest.front(), "k1001=v");
  EXPECT_EQ(rest[649], "k1650=own");
  EXPECT_EQ(rest.back(), "k1699=v");

  // And a change near the end of a long unread range is still found.
  auto second = manager.begin();
  auto other = open(*second, table);
  EXPECT_EQ(other->next(1).value().rows.size(), 1u);
  second->put(table, "zzz", "own");
  seed(manager, table, "k1698", "concurrent");
  EXPECT_EQ(manager.commit(*second).code(), StatusCode::kConflict);
}

// The cursor holds its own registration: it pins its snapshot after the
// transaction commits, until it is exhausted or closed.
TEST(CursorTest, ACursorHoldsItsOwnRegistrationUntilExhaustedOrClosed) {
  TransactionManager manager;
  VersionedTable table;
  seed(manager, table, "a", "1");
  seed(manager, table, "b", "2");
  auto txn = manager.begin();
  auto exhausted = open(*txn, table);
  auto closed = open(*txn, table);
  EXPECT_EQ(manager.snapshots().active_count(), 3u);
  txn->put(table, "x", "own");
  ASSERT_TRUE(manager.commit(*txn).ok());
  EXPECT_EQ(manager.snapshots().active_count(), 2u);  // the transaction's is released
  EXPECT_EQ(manager.snapshots().horizon(), 2u);

  EXPECT_EQ(drain(*exhausted).size(), 3u);
  EXPECT_TRUE(exhausted->exhausted());
  EXPECT_EQ(manager.snapshots().active_count(), 1u);
  const Result<VersionedTable::ScanBatch> after = exhausted->next(10);  // empty, done
  ASSERT_TRUE(after.ok());
  EXPECT_TRUE(after.value().rows.empty());
  EXPECT_FALSE(after.value().more);

  closed->close();
  EXPECT_EQ(manager.snapshots().active_count(), 0u);
  EXPECT_EQ(closed->next(10).status().code(), StatusCode::kMisuse);
  closed->close();  // harmless
}

// A leaked cursor pins its snapshot only until a long-reader limit expires
// it; then its versions are reclaimed and its next read fails.
TEST(CursorTest, ALeakedCursorStopsPinningMemoryOnceExpired) {
  TransactionManager manager;
  VersionedTable table;
  seed(manager, table, "k", "v1");
  auto txn = manager.begin();
  auto leaked = open(*txn, table);
  txn->put(table, "x", "own");
  ASSERT_TRUE(manager.commit(*txn).ok());  // CTS 2; the cursor keeps snapshot 1
  txn.reset();
  seed(manager, table, "k", "v2");
  seed(manager, table, "k", "v3");

  EXPECT_EQ(manager.collect_garbage({&table}).versions_freed, 0u);  // pinned
  GcLimits limits;
  limits.max_snapshot_lag = 1;
  const GcStats stats = manager.collect_garbage({&table}, limits);
  EXPECT_EQ(stats.registrations_expired, 1u);
  EXPECT_EQ(table.version_count("k"), 1u);
  EXPECT_EQ(leaked->next(10).status().code(), StatusCode::kSnapshotTooOld);
  EXPECT_EQ(leaked->next(10).status().code(), StatusCode::kSnapshotTooOld);  // ended, stays so
}

TEST(CursorTest, ACursorOfARolledBackTransactionFailsWithMisuse) {
  TransactionManager manager;
  VersionedTable table;
  seed(manager, table, "a", "1");
  auto txn = manager.begin();
  auto cursor = open(*txn, table);
  manager.rollback(*txn);
  EXPECT_EQ(cursor->next(10).status().code(), StatusCode::kMisuse);
  EXPECT_EQ(manager.snapshots().active_count(), 0u);
}

TEST(CursorTest, ACursorOfADestroyedActiveTransactionFailsWithMisuse) {
  TransactionManager manager;
  VersionedTable table;
  seed(manager, table, "a", "1");
  auto txn = manager.begin();
  auto cursor = open(*txn, table);
  txn.reset();  // never committed
  EXPECT_EQ(cursor->next(10).status().code(), StatusCode::kMisuse);
}

// A cursor closed or destroyed before commit is not extended.
TEST(CursorTest, ACursorClosedBeforeCommitDoesNotTakePartInValidation) {
  TransactionManager manager;
  VersionedTable table;
  seed(manager, table, "a", "1");
  seed(manager, table, "c", "3");
  auto txn = manager.begin();
  auto closed = open(*txn, table);
  auto destroyed = open(*txn, table);
  EXPECT_EQ(rows_of(closed->next(1)), (Rows{"a=1"}));
  EXPECT_EQ(rows_of(destroyed->next(1)), (Rows{"a=1"}));
  closed->close();
  destroyed.reset();
  txn->put(table, "x", "own");
  seed(manager, table, "c", "concurrent");  // in neither cursor's read part
  EXPECT_TRUE(manager.commit(*txn).ok());
}

// Cursors on several tables are each extended and frozen with their table's
// writes.
TEST(CursorTest, CursorsOnSeveralTablesEachSeeTheirTablesState) {
  TransactionManager manager;
  VersionedTable first;
  VersionedTable second;
  seed(manager, first, "a", "1");
  seed(manager, second, "a", "2");
  auto txn = manager.begin();
  auto c1 = open(*txn, first);
  auto c2 = open(*txn, second);
  txn->put(first, "b", "first-own");
  txn->put(second, "c", "second-own");
  ASSERT_TRUE(manager.commit(*txn).ok());
  EXPECT_EQ(drain(*c1), (Rows{"a=1", "b=first-own"}));
  EXPECT_EQ(drain(*c2), (Rows{"a=2", "c=second-own"}));
}

// An expired snapshot fails the extension at commit: the read-write
// transaction gets SNAPSHOT_TOO_OLD and its cursor is rolled back with it.
TEST(CursorTest, AnExpiredCursorFailsTheCommitOfItsReadWriteTransaction) {
  TransactionManager manager;
  VersionedTable table;
  seed(manager, table, "a", "1");
  auto txn = manager.begin();
  auto cursor = open(*txn, table);
  txn->put(table, "x", "own");
  seed(manager, table, "b", "2");
  seed(manager, table, "c", "3");
  GcLimits limits;
  limits.max_snapshot_lag = 1;
  ASSERT_EQ(manager.collect_garbage({&table}, limits).registrations_expired, 2u);
  EXPECT_EQ(manager.commit(*txn).code(), StatusCode::kSnapshotTooOld);
  EXPECT_EQ(cursor->next(10).status().code(), StatusCode::kMisuse);
}

TEST(CursorTest, OpeningACursorOnAnExpiredSnapshotFails) {
  TransactionManager manager;
  VersionedTable table;
  auto txn = manager.begin();
  seed(manager, table, "a", "1");
  seed(manager, table, "b", "2");
  GcLimits limits;
  limits.max_snapshot_lag = 1;
  ASSERT_EQ(manager.collect_garbage({&table}, limits).registrations_expired, 1u);
  EXPECT_EQ(txn->open_cursor(table, KeyRange::all()).status().code(),
            StatusCode::kSnapshotTooOld);
}

}  // namespace
}  // namespace sqlite_mt
