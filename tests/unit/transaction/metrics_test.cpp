// The engine's counters change as its transactions, garbage collection and
// connections do things (roadmap M2-11, NFR-OBS-01).

#include "core/metrics.h"
#include "storage/versioned_table.h"
#include "transaction/connection.h"
#include "transaction/transaction_manager.h"

#include <gtest/gtest.h>

#include <chrono>
#include <cstdint>
#include <memory>
#include <string>

namespace sqlite_mt {
namespace {

using namespace std::chrono_literals;

void seed(TransactionManager& manager, VersionedTable& table, const std::string& key,
          const std::string& value) {
  auto txn = manager.begin();
  txn->put(table, key, value);
  ASSERT_TRUE(manager.commit(*txn).ok());
}

std::uint64_t count(const TransactionManager& manager, Counter counter) {
  return manager.metrics().get(counter);
}

TEST(EngineMetricsTest, CommitsAndRollbacksAreCountedByOutcome) {
  TransactionManager manager;
  VersionedTable table;
  seed(manager, table, "x", "0");  // read-write commit

  auto reader = manager.begin();
  (void)reader->get(table, "x");
  ASSERT_TRUE(manager.commit(*reader).ok());  // read-only commit

  auto dropped = manager.begin();
  manager.rollback(*dropped);  // explicit rollback
  manager.rollback(*dropped);  // already rolled back: not counted again

  auto loser = manager.begin();
  (void)loser->get(table, "x");
  loser->put(table, "x", "1");
  seed(manager, table, "x", "2");
  EXPECT_EQ(manager.commit(*loser).code(), StatusCode::kConflict);
  manager.rollback(*loser);  // after a failed commit: not a rollback

  auto racer = manager.begin();
  ASSERT_TRUE(racer->insert(table, "k", "mine").ok());
  seed(manager, table, "k", "theirs");
  EXPECT_EQ(manager.commit(*racer).code(), StatusCode::kConstraint);

  EXPECT_EQ(count(manager, Counter::kTransactionsBegun), 7u);
  EXPECT_EQ(count(manager, Counter::kReadWriteCommits), 3u);
  EXPECT_EQ(count(manager, Counter::kReadOnlyCommits), 1u);
  EXPECT_EQ(count(manager, Counter::kRollbacks), 1u);
  EXPECT_EQ(count(manager, Counter::kConflicts), 1u);
  EXPECT_EQ(count(manager, Counter::kConstraintFailures), 1u);
}

// A read-only transaction validated at commit is still a read-only commit.
TEST(EngineMetricsTest, AValidatedReadOnlyCommitCountsAsReadOnly) {
  TransactionManager manager;
  VersionedTable table;
  auto txn = manager.begin();
  seed(manager, table, "k", "newer");
  EXPECT_EQ(txn->insert(table, "k", "mine").code(), StatusCode::kConstraint);  // observed
  ASSERT_TRUE(manager.commit(*txn).ok());
  EXPECT_EQ(count(manager, Counter::kReadOnlyCommits), 1u);
  EXPECT_EQ(count(manager, Counter::kReadWriteCommits), 1u);  // the seed
}

// Garbage collection, expiry and every SNAPSHOT_TOO_OLD handed out.
TEST(EngineMetricsTest, GarbageCollectionAndExpiryAreCounted) {
  TransactionManager manager;
  VersionedTable table;
  seed(manager, table, "k", "v1");
  auto writer = manager.begin();
  auto cursor_owner = manager.begin();
  std::unique_ptr<Cursor> cursor =
      std::move(cursor_owner->open_cursor(table, KeyRange::all())).value();
  writer->put(table, "mine", "x");
  seed(manager, table, "k", "v2");
  seed(manager, table, "k", "v3");

  GcLimits limits;
  limits.max_snapshot_lag = 1;
  const GcStats stats = manager.collect_garbage({&table}, limits);
  EXPECT_EQ(count(manager, Counter::kGcRuns), 1u);
  EXPECT_EQ(count(manager, Counter::kRegistrationsExpired), 3u);  // writer, owner, cursor
  EXPECT_EQ(count(manager, Counter::kVersionsReclaimed), stats.versions_freed);
  EXPECT_EQ(stats.versions_freed, 2u);

  EXPECT_EQ(writer->get(table, "k").status().code(), StatusCode::kSnapshotTooOld);   // 1
  EXPECT_EQ(cursor->next(10).status().code(), StatusCode::kSnapshotTooOld);         // 2
  cursor_owner->put(table, "more", "y");
  // Fails in the cursor extension: counted once, as the commit's outcome.
  EXPECT_EQ(manager.commit(*cursor_owner).code(), StatusCode::kSnapshotTooOld);     // 3
  EXPECT_EQ(manager.commit(*writer).code(), StatusCode::kSnapshotTooOld);           // 4
  EXPECT_EQ(count(manager, Counter::kReadsTooOld), 2u);
  EXPECT_EQ(count(manager, Counter::kCommitsTooOld), 2u);

  (void)manager.collect_garbage({&table});
  EXPECT_EQ(count(manager, Counter::kGcRuns), 2u);
}

// Connections count their retries, interrupts and timeouts.
TEST(EngineMetricsTest, ConnectionRetriesInterruptsAndTimeoutsAreCounted) {
  TransactionManager manager;
  VersionedTable table;
  seed(manager, table, "x", "0");
  auto increment_with_interference = [&](int interfere_until) {
    return [&, interfere_until](StatementContext& statement) -> Status {
      const Result<Lookup> read = statement.get(table, "x");
      if (!read.ok()) return read.status();
      if (statement.attempt() <= interfere_until) seed(manager, table, "x", "100");
      return statement.put(table, "x", std::to_string(std::stoi(read.value().value) + 1));
    };
  };
  {
    Connection connection(manager);
    ASSERT_TRUE(connection.execute(increment_with_interference(2)).ok());  // 2 retries
  }
  EXPECT_EQ(count(manager, Counter::kAutocommitRetries), 2u);
  EXPECT_EQ(count(manager, Counter::kConflicts), 2u);

  {
    ConnectionOptions options;
    options.timeout = std::chrono::milliseconds(0);
    Connection connection(manager, options);
    EXPECT_EQ(connection.execute(increment_with_interference(1)).code(),
              StatusCode::kBusyTimeout);
  }
  EXPECT_EQ(count(manager, Counter::kBusyTimeouts), 1u);

  {
    Connection connection(manager);
    EXPECT_EQ(connection
                  .execute([&](StatementContext& statement) -> Status {
                    connection.interrupt();
                    return statement.put(table, "y", "1");
                  })
                  .code(),
              StatusCode::kInterrupted);
  }
  EXPECT_EQ(count(manager, Counter::kInterrupts), 1u);
}

// Every transaction begun ends as exactly one counted outcome.
std::uint64_t outcomes(const TransactionManager& manager) {
  return count(manager, Counter::kReadWriteCommits) + count(manager, Counter::kReadOnlyCommits) +
         count(manager, Counter::kRollbacks) + count(manager, Counter::kConflicts) +
         count(manager, Counter::kConstraintFailures) +
         count(manager, Counter::kCommitsOutOfMemory) + count(manager, Counter::kCommitsTooOld);
}

// The remaining SNAPSHOT_TOO_OLD paths, implicit rollbacks, and the
// accounting identity.
TEST(EngineMetricsTest, EveryReadFailureAndEveryOutcomeIsCountedOnce) {
  TransactionManager manager;
  VersionedTable table;
  seed(manager, table, "k", "v1");
  auto reader = manager.begin();        // read-only, with a cursor
  auto inserter = manager.begin();
  auto committed = manager.begin();     // commits with a cursor left open
  std::unique_ptr<Cursor> open_cursor =
      std::move(reader->open_cursor(table, KeyRange::all())).value();
  std::unique_ptr<Cursor> detached =
      std::move(committed->open_cursor(table, KeyRange::all())).value();
  committed->put(table, "mine", "x");
  ASSERT_TRUE(manager.commit(*committed).ok());  // detached cursor at snapshot 1
  seed(manager, table, "k", "v2");
  seed(manager, table, "k", "v3");
  EXPECT_EQ(manager.oldest_snapshot_lag(), 3u);  // snapshot 1, visible 4

  GcLimits limits;
  limits.max_snapshot_lag = 1;
  (void)manager.collect_garbage({&table}, limits);
  EXPECT_EQ(manager.oldest_snapshot_lag(), 0u);  // nothing left registered

  const std::uint64_t before = count(manager, Counter::kReadsTooOld);
  EXPECT_EQ(inserter->insert(table, "n", "1").code(), StatusCode::kSnapshotTooOld);
  EXPECT_EQ(inserter->insert_with_new_rowid(table, "1").status().code(),
            StatusCode::kSnapshotTooOld);
  EXPECT_EQ(inserter->open_cursor(table, KeyRange::all()).status().code(),
            StatusCode::kSnapshotTooOld);
  EXPECT_EQ(detached->next(10).status().code(), StatusCode::kSnapshotTooOld);
  EXPECT_EQ(detached->next(10).status().code(), StatusCode::kSnapshotTooOld);  // ended
  EXPECT_EQ(count(manager, Counter::kReadsTooOld), before + 5);

  // A read-only transaction still commits after expiry, and that is not a
  // failure; its cursor fails on its next read.
  ASSERT_TRUE(manager.commit(*reader).ok());
  EXPECT_EQ(count(manager, Counter::kReadsTooOld), before + 5);
  EXPECT_EQ(open_cursor->next(10).status().code(), StatusCode::kSnapshotTooOld);
  EXPECT_EQ(count(manager, Counter::kReadsTooOld), before + 6);

  inserter.reset();  // destroyed while active: an implicit rollback
  EXPECT_EQ(count(manager, Counter::kRollbacks), 1u);
  EXPECT_EQ(count(manager, Counter::kTransactionsBegun), outcomes(manager));
}

TEST(EngineMetricsTest, ConnectionRollbacksAreCounted) {
  TransactionManager manager;
  VersionedTable table;
  seed(manager, table, "k", "v");
  {
    Connection connection(manager);
    EXPECT_EQ(connection
                  .execute([&](StatementContext& statement) {
                    return statement.insert(table, "k", "again");  // fails: rolled back
                  })
                  .code(),
              StatusCode::kConstraint);
    ASSERT_TRUE(connection.begin().ok());
  }  // closing with a transaction open rolls it back
  EXPECT_EQ(count(manager, Counter::kRollbacks), 2u);
  EXPECT_EQ(count(manager, Counter::kTransactionsBegun), outcomes(manager));
}

// Validation work and the time spent in the commit critical section.
TEST(EngineMetricsTest, ValidationWorkAndCriticalSectionTimeAreCounted) {
  TransactionManager manager;
  VersionedTable table;
  for (int i = 0; i < 50; ++i) {
    auto txn = manager.begin();
    (void)txn->get(table, "a");
    (void)txn->get(table, "b");
    (void)txn->scan(table, KeyRange::all(), 10);
    txn->put(table, "k" + std::to_string(i), "v");
    ASSERT_TRUE(manager.commit(*txn).ok());
  }
  EXPECT_EQ(count(manager, Counter::kReadSetEntriesValidated), 100u);
  EXPECT_EQ(count(manager, Counter::kScanSetEntriesValidated), 50u);
  EXPECT_GT(count(manager, Counter::kCommitCriticalSectionNanos), 0u);
}

}  // namespace
}  // namespace sqlite_mt
