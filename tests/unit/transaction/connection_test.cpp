// Connections: one transaction each, misuse detection, interrupt, autocommit
// retry rules (roadmap M2-9; ADR-0001 "Conflicts in autocommit statements";
// FR-TX-01, FR-TX-06).

#include "transaction/connection.h"

#include "storage/versioned_table.h"
#include "transaction/transaction_manager.h"

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <stdexcept>
#include <string>
#include <thread>

namespace sqlite_mt {
namespace {

using namespace std::chrono_literals;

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

bool wait_for(const std::atomic<bool>& flag) {
  const auto deadline = std::chrono::steady_clock::now() + 5s;
  while (!flag.load() && std::chrono::steady_clock::now() < deadline) {
    std::this_thread::sleep_for(1ms);
  }
  return flag.load();
}

// Reads `key`, adds one, writes it back. `between` runs after the read and
// before the write (to let another transaction interfere).
Connection::Body increment(VersionedTable& table, const std::string& key,
                           const std::function<void(StatementContext&)>& between = {}) {
  return [&table, key, between](StatementContext& statement) -> Status {
    const Result<Lookup> read = statement.get(table, key);
    if (!read.ok()) return read.status();
    if (between) between(statement);
    return statement.put(table, key, std::to_string(std::stoi(read.value().value) + 1));
  };
}

TEST(ConnectionTest, AnAutocommitStatementCommitsOnItsOwn) {
  TransactionManager manager;
  VersionedTable table;
  Connection connection(manager);
  EXPECT_FALSE(connection.in_transaction());
  EXPECT_TRUE(connection
                  .execute([&](StatementContext& statement) {
                    return statement.put(table, "k", "v");
                  })
                  .ok());
  EXPECT_FALSE(connection.in_transaction());
  EXPECT_EQ(read_committed(manager, table, "k"), "v");
}

TEST(ConnectionTest, AnExplicitTransactionCommitsOnlyAtCommit) {
  TransactionManager manager;
  VersionedTable table;
  Connection connection(manager);
  ASSERT_TRUE(connection.begin().ok());
  EXPECT_TRUE(connection.in_transaction());
  ASSERT_TRUE(connection
                  .execute([&](StatementContext& statement) {
                    return statement.put(table, "k", "v");
                  })
                  .ok());
  EXPECT_EQ(read_committed(manager, table, "k"), "<absent>");
  ASSERT_TRUE(connection.commit().ok());
  EXPECT_FALSE(connection.in_transaction());
  EXPECT_EQ(read_committed(manager, table, "k"), "v");

  ASSERT_TRUE(connection.begin().ok());
  ASSERT_TRUE(connection
                  .execute([&](StatementContext& statement) {
                    return statement.put(table, "k", "discarded");
                  })
                  .ok());
  ASSERT_TRUE(connection.rollback().ok());
  EXPECT_EQ(read_committed(manager, table, "k"), "v");
}

// One transaction per connection (FR-TX-01): wrong call order is MISUSE.
TEST(ConnectionTest, TransactionCallsOutOfOrderAreMisuse) {
  TransactionManager manager;
  Connection connection(manager);
  EXPECT_EQ(connection.commit().code(), StatusCode::kMisuse);
  EXPECT_EQ(connection.rollback().code(), StatusCode::kMisuse);
  ASSERT_TRUE(connection.begin().ok());
  EXPECT_EQ(connection.begin().code(), StatusCode::kMisuse);
  EXPECT_TRUE(connection.in_transaction());  // the first one stays open
  EXPECT_TRUE(connection.rollback().ok());
}

// A statement error other than INTERRUPTED leaves the explicit transaction
// open (statement-level failure, as in SQLite).
TEST(ConnectionTest, AStatementErrorKeepsTheExplicitTransaction) {
  TransactionManager manager;
  VersionedTable table;
  seed(manager, table, "k", "v");
  Connection connection(manager);
  ASSERT_TRUE(connection.begin().ok());
  EXPECT_EQ(connection
                .execute([&](StatementContext& statement) {
                  return statement.insert(table, "k", "again");
                })
                .code(),
            StatusCode::kConstraint);
  EXPECT_TRUE(connection.in_transaction());
  EXPECT_TRUE(connection.commit().ok());
}

TEST(ConnectionTest, DestroyingAConnectionRollsBackItsTransaction) {
  TransactionManager manager;
  VersionedTable table;
  {
    Connection connection(manager);
    ASSERT_TRUE(connection.begin().ok());
    ASSERT_TRUE(connection
                    .execute([&](StatementContext& statement) {
                      return statement.put(table, "k", "v");
                    })
                    .ok());
    EXPECT_EQ(manager.snapshots().active_count(), 1u);
  }
  EXPECT_EQ(manager.snapshots().active_count(), 0u);
  EXPECT_EQ(read_committed(manager, table, "k"), "<absent>");
}

// Concurrent use of one connection returns MISUSE: a second thread entering
// while a statement runs is refused, whatever it calls; interrupt() is the
// only call allowed from another thread.
TEST(ConnectionTest, ConcurrentUseOfOneConnectionIsMisuse) {
  TransactionManager manager;
  VersionedTable table;
  Connection connection(manager);
  std::atomic<bool> inside{false};
  std::atomic<bool> release{false};
  Status first;
  std::thread user([&] {
    first = connection.execute([&](StatementContext& statement) {
      inside = true;
      const auto deadline = std::chrono::steady_clock::now() + 5s;
      while (!release.load() && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::yield();
      }
      return statement.put(table, "k", "first");
    });
  });
  const bool entered = wait_for(inside);
  if (entered) {
    EXPECT_EQ(connection
                  .execute([&](StatementContext& statement) {
                    return statement.put(table, "k", "second");
                  })
                  .code(),
              StatusCode::kMisuse);
    EXPECT_EQ(connection.begin().code(), StatusCode::kMisuse);
    EXPECT_EQ(connection.commit().code(), StatusCode::kMisuse);
    EXPECT_EQ(connection.rollback().code(), StatusCode::kMisuse);
  }
  release = true;
  user.join();  // joined before any ASSERT, so a failure cannot terminate
  ASSERT_TRUE(entered);
  EXPECT_TRUE(first.ok());
  EXPECT_EQ(read_committed(manager, table, "k"), "first");
  // Free again once the first call has returned.
  EXPECT_TRUE(connection.begin().ok());
  EXPECT_TRUE(connection.rollback().ok());
}

// interrupt() from another thread stops a long scan between batches; the
// transaction is rolled back and the connection works afterwards.
TEST(ConnectionTest, InterruptAbortsALongScan) {
  TransactionManager manager;
  VersionedTable table;
  {
    auto txn = manager.begin();
    for (int i = 0; i < 1000; ++i) txn->put(table, "k" + std::to_string(1000 + i), "v");
    ASSERT_TRUE(manager.commit(*txn).ok());
  }
  Connection connection(manager);
  ASSERT_TRUE(connection.begin().ok());
  ASSERT_TRUE(connection
                  .execute([&](StatementContext& statement) {
                    return statement.put(table, "mine", "x");
                  })
                  .ok());
  std::atomic<bool> first_batch{false};
  std::atomic<bool> interrupted{false};
  int batches = 0;
  std::thread other([&] {
    if (wait_for(first_batch)) connection.interrupt();
    interrupted = true;
  });
  const Status status = connection.execute([&](StatementContext& statement) -> Status {
    KeyRange range = KeyRange::all();
    for (;;) {
      const Result<VersionedTable::ScanBatch> batch = statement.scan(table, range, 10);
      if (!batch.ok()) return batch.status();
      ++batches;
      if (batches == 1) {
        first_batch = true;
        wait_for(interrupted);  // the next batch must see the flag
      }
      if (!batch.value().more) return Status::Ok();
      range = range.resume_after(batch.value().resume_key);
    }
  });
  other.join();
  EXPECT_EQ(status.code(), StatusCode::kInterrupted);
  EXPECT_EQ(batches, 1);
  EXPECT_FALSE(connection.in_transaction());  // rolled back
  EXPECT_EQ(read_committed(manager, table, "mine"), "<absent>");
  EXPECT_EQ(manager.snapshots().active_count(), 0u);

  // The flag only affects the statement that was running.
  EXPECT_TRUE(connection
                  .execute([&](StatementContext& statement) {
                    return statement.put(table, "after", "ok");
                  })
                  .ok());
  EXPECT_EQ(read_committed(manager, table, "after"), "ok");
}

TEST(ConnectionTest, AnInterruptedAutocommitStatementIsRolledBack) {
  TransactionManager manager;
  VersionedTable table;
  Connection connection(manager);
  const Status status = connection.execute([&](StatementContext& statement) -> Status {
    const Status put = statement.put(table, "k", "v");
    if (!put.ok()) return put;
    connection.interrupt();  // as if from another thread, mid-statement
    return statement.put(table, "k2", "v");
  });
  EXPECT_EQ(status.code(), StatusCode::kInterrupted);
  EXPECT_EQ(read_committed(manager, table, "k"), "<absent>");
  EXPECT_EQ(manager.snapshots().active_count(), 0u);
}

// An interrupt while no statement runs does not affect the next one.
TEST(ConnectionTest, AnInterruptBetweenStatementsIsForgotten) {
  TransactionManager manager;
  VersionedTable table;
  Connection connection(manager);
  connection.interrupt();
  EXPECT_TRUE(connection
                  .execute([&](StatementContext& statement) {
                    return statement.put(table, "k", "v");
                  })
                  .ok());
}

// An autocommit statement that lost a conflict and delivered nothing is
// retried with a new snapshot, and the retry sees the conflicting commit.
TEST(ConnectionTest, AnAutocommitStatementIsRetriedAfterAConflict) {
  TransactionManager manager;
  VersionedTable table;
  seed(manager, table, "x", "0");
  Connection connection(manager);
  int attempts = 0;
  const Status status =
      connection.execute(increment(table, "x", [&](StatementContext& statement) {
        attempts = statement.attempt();
        if (statement.attempt() == 1) seed(manager, table, "x", "10");  // interferes once
      }));
  EXPECT_TRUE(status.ok()) << status.to_string();
  EXPECT_EQ(attempts, 2);
  EXPECT_EQ(read_committed(manager, table, "x"), "11");  // not a lost update
}

// Once something reached the caller, a retry could repeat it: CONFLICT.
TEST(ConnectionTest, AStatementThatDeliveredSomethingIsNotRetried) {
  TransactionManager manager;
  VersionedTable table;
  seed(manager, table, "x", "0");
  Connection connection(manager);
  int attempts = 0;
  const Status status =
      connection.execute(increment(table, "x", [&](StatementContext& statement) {
        attempts = statement.attempt();
        statement.delivered();  // e.g. a RETURNING row was handed out
        seed(manager, table, "x", "10");
      }));
  EXPECT_EQ(status.code(), StatusCode::kConflict);
  EXPECT_EQ(attempts, 1);
  EXPECT_EQ(read_committed(manager, table, "x"), "10");
}

TEST(ConnectionTest, AnExplicitTransactionIsNeverRetried) {
  TransactionManager manager;
  VersionedTable table;
  seed(manager, table, "x", "0");
  Connection connection(manager);
  ASSERT_TRUE(connection.begin().ok());
  int attempts = 0;
  ASSERT_TRUE(connection
                  .execute(increment(table, "x", [&](StatementContext& statement) {
                    attempts = statement.attempt();
                    seed(manager, table, "x", "10");
                  }))
                  .ok());
  EXPECT_EQ(connection.commit().code(), StatusCode::kConflict);
  EXPECT_EQ(attempts, 1);
  EXPECT_FALSE(connection.in_transaction());
}

// Retries are bounded: a statement that conflicts every time gets CONFLICT
// after max_autocommit_retries retries.
TEST(ConnectionTest, RetriesAreBounded) {
  TransactionManager manager;
  VersionedTable table;
  seed(manager, table, "x", "0");
  ConnectionOptions options;
  options.max_autocommit_retries = 3;
  options.backoff = 1us;
  Connection connection(manager, options);
  int attempts = 0;
  const Status status =
      connection.execute(increment(table, "x", [&](StatementContext& statement) {
        attempts = statement.attempt();
        seed(manager, table, "x", "100");  // conflicts every time
      }));
  EXPECT_EQ(status.code(), StatusCode::kConflict);
  EXPECT_EQ(attempts, 4);
}

// The retries and their waits count against the statement timeout: when it
// runs out, the statement fails with BUSY_TIMEOUT instead of retrying on.
TEST(ConnectionTest, RetryingEndsOnTheStatementTimeout) {
  TransactionManager manager;
  VersionedTable table;
  seed(manager, table, "x", "0");
  ConnectionOptions options;
  options.timeout = 50ms;
  options.max_autocommit_retries = 1000000;
  options.backoff = 1ms;
  options.max_backoff = 5ms;
  Connection connection(manager, options);
  int attempts = 0;
  const auto started = std::chrono::steady_clock::now();
  const Status status =
      connection.execute(increment(table, "x", [&](StatementContext& statement) {
        attempts = statement.attempt();
        seed(manager, table, "x", "100");
      }));
  const auto elapsed = std::chrono::steady_clock::now() - started;
  EXPECT_EQ(status.code(), StatusCode::kBusyTimeout);
  EXPECT_GT(attempts, 1);
  EXPECT_LT(elapsed, 5s);
}

// Errors other than CONFLICT are returned at once, without retrying.
TEST(ConnectionTest, AConstraintFailureAtCommitIsNotRetried) {
  TransactionManager manager;
  VersionedTable table;
  Connection connection(manager);
  int attempts = 0;
  const Status status = connection.execute([&](StatementContext& statement) -> Status {
    attempts = statement.attempt();
    const Status insert = statement.insert(table, "k", "mine");
    if (!insert.ok()) return insert;
    seed(manager, table, "k", "theirs");  // wins the insert race
    return Status::Ok();
  });
  EXPECT_EQ(status.code(), StatusCode::kConstraint);
  EXPECT_EQ(attempts, 1);
}

TEST(ConnectionTest, AnExceptionInAnExplicitTransactionKeepsItOpen) {
  TransactionManager manager;
  VersionedTable table;
  Connection connection(manager);
  ASSERT_TRUE(connection.begin().ok());
  ASSERT_TRUE(connection
                  .execute([&](StatementContext& statement) {
                    return statement.put(table, "a", "1");
                  })
                  .ok());
  EXPECT_THROW((void)connection.execute([&](StatementContext&) -> Status {
                 throw std::runtime_error("callback failed");
               }),
               std::runtime_error);
  EXPECT_TRUE(connection.in_transaction());
  EXPECT_TRUE(connection.commit().ok());
  EXPECT_EQ(read_committed(manager, table, "a"), "1");
}

// Timeouts at the extremes: "no limit" does not overflow into an instant
// timeout, and zero means no waiting, so a retryable conflict gives
// BUSY_TIMEOUT at once (D23).
TEST(ConnectionTest, TimeoutsAtTheExtremes) {
  for (const bool unlimited : {true, false}) {
    SCOPED_TRACE(unlimited ? "max" : "zero");
    TransactionManager manager;
    VersionedTable table;
    seed(manager, table, "x", "0");
    ConnectionOptions options;
    options.timeout = unlimited ? std::chrono::milliseconds::max() : std::chrono::milliseconds(0);
    options.backoff = 1us;
    Connection connection(manager, options);
    int attempts = 0;
    const Status status =
        connection.execute(increment(table, "x", [&](StatementContext& statement) {
          attempts = statement.attempt();
          if (statement.attempt() == 1) seed(manager, table, "x", "10");
        }));
    if (unlimited) {
      EXPECT_TRUE(status.ok()) << status.to_string();
      EXPECT_EQ(attempts, 2);
    } else {
      EXPECT_EQ(status.code(), StatusCode::kBusyTimeout);
      EXPECT_EQ(attempts, 1);
    }
  }
}

TEST(ConnectionTest, AnExceptionFromTheBodyLeavesTheConnectionUsable) {
  TransactionManager manager;
  VersionedTable table;
  Connection connection(manager);
  EXPECT_THROW((void)connection.execute([&](StatementContext& statement) -> Status {
                 (void)statement.put(table, "k", "v");
                 throw std::runtime_error("callback failed");
               }),
               std::runtime_error);
  EXPECT_EQ(manager.snapshots().active_count(), 0u);
  EXPECT_EQ(read_committed(manager, table, "k"), "<absent>");
  EXPECT_TRUE(connection.begin().ok());
  EXPECT_TRUE(connection.rollback().ok());
}

// --- The pieces the retry relies on ---------------------------------------------

// A failed commit reports a CTS at or after the commit it conflicted with.
TEST(ConflictTimestampTest, AFailedCommitReportsTheCommitItConflictedWith) {
  TransactionManager manager;
  VersionedTable table;
  seed(manager, table, "x", "0");  // 1
  auto txn = manager.begin();
  (void)txn->get(table, "x");
  txn->put(table, "x", "mine");
  seed(manager, table, "x", "theirs");  // 2
  EXPECT_EQ(txn->conflict_timestamp(), kNoTimestamp);
  EXPECT_EQ(manager.commit(*txn).code(), StatusCode::kConflict);
  EXPECT_EQ(txn->conflict_timestamp(), 2u);

  auto ok = manager.begin();
  ok->put(table, "y", "1");
  ASSERT_TRUE(manager.commit(*ok).ok());
  EXPECT_EQ(ok->conflict_timestamp(), kNoTimestamp);
}

TEST(ConflictTimestampTest, ALostInsertRaceReportsItToo) {
  TransactionManager manager;
  VersionedTable table;
  auto txn = manager.begin();
  ASSERT_TRUE(txn->insert(table, "k", "mine").ok());
  seed(manager, table, "k", "theirs");  // 1
  EXPECT_EQ(manager.commit(*txn).code(), StatusCode::kConstraint);
  EXPECT_EQ(txn->conflict_timestamp(), 1u);
}

TEST(WaitVisibleTest, EndsOnTheDeadlineIfTheCommitNeverBecomesVisible) {
  SnapshotRegistry registry;
  registry.publish(1);
  const auto started = std::chrono::steady_clock::now();
  EXPECT_FALSE(registry.wait_visible(2, started + 30ms));
  EXPECT_GE(std::chrono::steady_clock::now() - started, 30ms);
  EXPECT_TRUE(registry.wait_visible(1, started));  // already visible: no wait
}

TEST(WaitVisibleTest, WakesUpWhenTheCommitIsPublished) {
  SnapshotRegistry registry;
  std::atomic<bool> waiting{false};
  bool result = false;
  std::chrono::steady_clock::duration waited{};
  std::thread waiter([&] {
    waiting = true;
    const auto started = std::chrono::steady_clock::now();
    result = registry.wait_visible(3, started + 30s);
    waited = std::chrono::steady_clock::now() - started;
  });
  const bool started = wait_for(waiting);
  std::this_thread::sleep_for(50ms);  // let it block in wait_visible
  registry.publish(2);
  std::this_thread::sleep_for(5ms);
  registry.publish(3);
  waiter.join();
  ASSERT_TRUE(started);
  EXPECT_TRUE(result);
  EXPECT_LT(waited, 10s);  // woken by publish, not by the deadline
}

}  // namespace
}  // namespace sqlite_mt
