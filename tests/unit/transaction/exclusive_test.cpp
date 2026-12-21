// Exclusive transactions (roadmap M4-9; ADR-0008 option B, its Verification
// section): the exclusive-writer token, the waits around it, and what an
// exclusive transaction may rely on.

#include "transaction/transaction_manager.h"

#include "core/test_points.h"
#include "storage/versioned_table.h"
#include "transaction/connection.h"

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace sqlite_mt {
namespace {

using std::chrono::milliseconds;
using Clock = std::chrono::steady_clock;

void seed(TransactionManager& manager, VersionedTable& table, const std::string& key, const std::string& value) {
  auto txn = manager.begin();
  txn->put(table, key, value);
  ASSERT_TRUE(manager.commit(*txn).ok());
}

std::string read(TransactionManager& manager, VersionedTable& table, const std::string& key) {
  auto txn = manager.begin();
  const Lookup found = txn->get(table, key).value();
  manager.rollback(*txn);
  return found.found ? found.value : "<absent>";
}

// A commit log whose sync waits until the test lets it go.
class HeldLog final : public CommitLog {
 public:
  Status append() override {
    ++appends;
    return Status::Ok();
  }
  Status sync() override {
    std::unique_lock<std::mutex> lock(mutex);
    ++syncs;
    changed.notify_all();
    changed.wait_for(lock, std::chrono::seconds(30), [&] { return !hold; });
    return fail ? Status(StatusCode::kIoError, "injected") : Status::Ok();
  }
  bool checkpoint_due() override { return false; }
  Status checkpoint() override { return Status::Ok(); }
  void release() {
    std::lock_guard<std::mutex> lock(mutex);
    hold = false;
    changed.notify_all();
  }
  void wait_for_syncs(int n) {
    std::unique_lock<std::mutex> lock(mutex);
    ASSERT_TRUE(changed.wait_for(lock, std::chrono::seconds(30), [&] { return syncs >= n; }));
  }
  std::mutex mutex;
  std::condition_variable changed;
  bool hold = false;
  bool fail = false;
  int syncs = 0;
  std::atomic<int> appends{0};
};

// Counts BEGINs that joined the token's queue (a test point under the
// commit mutex), so tests wait for "queued" instead of sleeping.
class Queued {
 public:
  Queued() : handler_("transaction.transaction_manager.begin_exclusive.queued", [this] { ++count_; }) {}
  void wait_for(int n) const {
    const auto until = Clock::now() + std::chrono::seconds(30);
    while (count_.load() < n && Clock::now() < until) std::this_thread::yield();
    ASSERT_GE(count_.load(), n) << "no BEGIN queued";
  }

 private:
  std::atomic<int> count_{0};
  test_points::ScopedHandler handler_;
};

// An exclusive transaction commits while a plain one writes the same row:
// the plain commit waits for the token, then conflicts; the exclusive one
// never does.
TEST(ExclusiveTest, AnExclusiveTransactionNeverConflicts) {
  TransactionManager manager;
  VersionedTable table;
  seed(manager, table, "k", "0");
  auto exclusive = std::move(manager.begin_exclusive()).value();
  EXPECT_TRUE(exclusive->exclusive());
  EXPECT_EQ(exclusive->get(table, "k").value().value, "0");
  auto plain = manager.begin();
  plain->put(table, "k", "plain");
  std::atomic<bool> plain_done{false};
  Status plain_outcome;
  std::thread committer([&] {
    plain_outcome = manager.commit(*plain);
    plain_done = true;
  });
  std::this_thread::sleep_for(milliseconds(50));
  EXPECT_FALSE(plain_done.load()) << "it waits for the token";
  exclusive->put(table, "k", "exclusive");
  EXPECT_TRUE(manager.commit(*exclusive).ok());
  committer.join();
  EXPECT_EQ(plain_outcome.code(), StatusCode::kConflict) << "first committer wins";
  EXPECT_EQ(read(manager, table, "k"), "exclusive");
}

// A second exclusive BEGIN waits, and ends with BUSY_TIMEOUT at its
// deadline; once the first ends, it gets the token.
TEST(ExclusiveTest, ASecondExclusiveBeginWaitsAndTimesOut) {
  TransactionManager manager;
  auto first = std::move(manager.begin_exclusive()).value();
  const auto started = Clock::now();
  const Result<std::unique_ptr<Transaction>> second = manager.begin_exclusive(Clock::now() + milliseconds(100));
  EXPECT_EQ(second.status().code(), StatusCode::kBusyTimeout);
  EXPECT_GE(Clock::now() - started, milliseconds(90));
  manager.rollback(*first);
  EXPECT_TRUE(manager.begin_exclusive(Clock::now() + milliseconds(100)).ok()) << "the token is free again";
}

// Readers are never blocked: reads and read-only commits go on while an
// exclusive transaction holds the token.
TEST(ExclusiveTest, ReadersAreNeverBlocked) {
  TransactionManager manager;
  VersionedTable table;
  seed(manager, table, "k", "v");
  auto exclusive = std::move(manager.begin_exclusive()).value();
  exclusive->put(table, "k", "new");
  auto reader = manager.begin();
  reader->set_wait_deadline(Clock::now() + milliseconds(50));
  EXPECT_EQ(reader->get(table, "k").value().value, "v");
  EXPECT_TRUE(manager.commit(*reader).ok()) << "a read-only commit does not wait";
  EXPECT_TRUE(manager.commit(*exclusive).ok());
}

// A plain commit that times out waiting for the token stays active, and a
// retried COMMIT succeeds once the token is released.
TEST(ExclusiveTest, ATimedOutCommitStaysActiveAndCommitsLater) {
  TransactionManager manager;
  VersionedTable table;
  auto exclusive = std::move(manager.begin_exclusive()).value();
  auto plain = manager.begin();
  plain->put(table, "other", "p");
  plain->set_wait_deadline(Clock::now() + milliseconds(50));
  EXPECT_EQ(manager.commit(*plain).code(), StatusCode::kBusyTimeout);
  EXPECT_TRUE(plain->active()) << "nothing changed: COMMIT may run again";
  EXPECT_TRUE(manager.commit(*exclusive).ok());
  plain->set_wait_deadline(Clock::now() + milliseconds(1000));
  EXPECT_TRUE(manager.commit(*plain).ok());
  EXPECT_EQ(read(manager, table, "other"), "p");
}

// A waiting BEGIN goes ahead of commits with writes that have not entered
// their critical section, so a stream of commits cannot starve it.
TEST(ExclusiveTest, AWaitingBeginGoesAheadOfWaitingCommits) {
  if (!test_points::enabled()) GTEST_SKIP() << "test points are compiled out";
  for (int round = 0; round < 20; ++round) {
    SCOPED_TRACE("round " + std::to_string(round));
    TransactionManager manager;
    VersionedTable table;
    Queued queued;
    auto first = std::move(manager.begin_exclusive()).value();
    std::unique_ptr<Transaction> second;
    std::thread begin_thread([&] { second = std::move(manager.begin_exclusive()).value(); });
    queued.wait_for(2);  // the second BEGIN waits behind the first
    auto plain = manager.begin();
    plain->put(table, "p", "1");
    std::atomic<bool> plain_done{false};
    std::thread commit_thread([&] {
      EXPECT_TRUE(manager.commit(*plain).ok());
      plain_done = true;
    });
    EXPECT_TRUE(manager.commit(*first).ok());
    begin_thread.join();  // the waiting BEGIN got the token...
    const bool overtaken = plain_done.load();
    EXPECT_TRUE(manager.commit(*second).ok());
    commit_thread.join();
    EXPECT_FALSE(overtaken) << "...before the waiting commit";
    if (overtaken) return;
  }
}

// Waiting BEGINs take the token in arrival order.
TEST(ExclusiveTest, WaitingBeginsTakeTheTokenInArrivalOrder) {
  if (!test_points::enabled()) GTEST_SKIP() << "test points are compiled out";
  for (int round = 0; round < 20; ++round) {
    SCOPED_TRACE("round " + std::to_string(round));
    TransactionManager manager;
    Queued queued;
    auto holder = std::move(manager.begin_exclusive()).value();
    std::mutex mutex;
    std::vector<int> order;
    std::vector<std::thread> waiters;
    for (int w = 0; w < 3; ++w) {
      waiters.emplace_back([&, w] {
        auto txn = std::move(manager.begin_exclusive()).value();
        {
          std::lock_guard<std::mutex> lock(mutex);
          order.push_back(w);
        }
        EXPECT_TRUE(manager.commit(*txn).ok());
      });
      queued.wait_for(w + 2);  // queued in this order
    }
    EXPECT_TRUE(manager.commit(*holder).ok());
    for (std::thread& t : waiters) t.join();
    EXPECT_EQ(order, (std::vector<int>{0, 1, 2}));
    if (order != std::vector<int>{0, 1, 2}) return;
  }
}

// A queued BEGIN that times out leaves the queue and wakes the commits it
// held back.
TEST(ExclusiveTest, AQueuedBeginThatTimesOutWakesTheCommitsItHeldBack) {
  if (!test_points::enabled()) GTEST_SKIP() << "test points are compiled out";
  TransactionManager manager;
  VersionedTable table;
  Queued queued;
  auto holder = std::move(manager.begin_exclusive()).value();
  std::thread waiter([&] {
    EXPECT_EQ(manager.begin_exclusive(Clock::now() + milliseconds(100)).status().code(), StatusCode::kBusyTimeout);
  });
  queued.wait_for(2);
  auto plain = manager.begin();
  plain->put(table, "p", "1");
  std::atomic<bool> plain_done{false};
  std::thread committer([&] {
    EXPECT_TRUE(manager.commit(*plain).ok());  // no deadline: only a wakeup ends its wait
    plain_done = true;
  });
  waiter.join();
  EXPECT_TRUE(manager.commit(*holder).ok());
  committer.join();
  EXPECT_TRUE(plain_done.load());
}

// A BEGIN that times out waiting for visibility, or meets a failed log,
// gives the token back.
TEST(ExclusiveTest, ABeginThatFailsAfterTakingTheTokenGivesItBack) {
  for (const bool fail : {false, true}) {
    SCOPED_TRACE(fail ? "the log fails" : "visibility times out");
    HeldLog log;
    TransactionManager manager(&log);
    VersionedTable table;
    log.hold = true;
    log.fail = fail;
    std::thread writer([&] {
      auto txn = manager.begin();
      txn->put(table, "k", "v");
      (void)manager.commit(*txn);
    });
    log.wait_for_syncs(1);
    if (fail) {
      log.release();
      writer.join();
      EXPECT_EQ(manager.begin_exclusive(Clock::now() + milliseconds(200)).status().code(), StatusCode::kIoError);
    } else {
      EXPECT_EQ(manager.begin_exclusive(Clock::now() + milliseconds(100)).status().code(), StatusCode::kBusyTimeout);
      log.release();
      writer.join();
    }
    // The token is free: another exclusive BEGIN gets it at once (and, after
    // a failed log, fails the same way, not by waiting for the token).
    const auto started = Clock::now();
    const Result<std::unique_ptr<Transaction>> again = manager.begin_exclusive(Clock::now() + milliseconds(500));
    EXPECT_LT(Clock::now() - started, milliseconds(400));
    EXPECT_EQ(again.status().code(), fail ? StatusCode::kIoError : StatusCode::kOk);
  }
}

// The older Connection keeps a transaction whose COMMIT timed out waiting
// for the token, and commits it later.
TEST(ExclusiveTest, AConnectionKeepsATransactionWhoseCommitTimedOut) {
  TransactionManager manager;
  VersionedTable table;
  ConnectionOptions options;
  options.timeout = milliseconds(50);
  Connection connection(manager, options);
  ASSERT_TRUE(connection.begin().ok());
  ASSERT_TRUE(connection.execute([&](StatementContext& c) { return c.put(table, "k", "v"); }).ok());
  auto exclusive = std::move(manager.begin_exclusive()).value();
  EXPECT_EQ(connection.commit().code(), StatusCode::kBusyTimeout);
  EXPECT_TRUE(connection.in_transaction()) << "the transaction stays";
  ASSERT_TRUE(manager.commit(*exclusive).ok());
  EXPECT_TRUE(connection.commit().ok());
  EXPECT_EQ(read(manager, table, "k"), "v");
}

// An exclusive BEGIN waits until every commit accepted before it is
// durable, and its snapshot holds them: a writer accepted just before the
// token was taken cannot install a write the exclusive transaction misses.
TEST(ExclusiveTest, AnExclusiveBeginSeesEveryAcceptedCommit) {
  HeldLog log;
  TransactionManager manager(&log);
  VersionedTable table;
  log.hold = true;
  std::thread writer([&] {
    auto txn = manager.begin();
    txn->put(table, "k", "accepted");
    EXPECT_TRUE(manager.commit(*txn).ok());
  });
  log.wait_for_syncs(1);  // accepted, not yet durable
  std::atomic<bool> begun{false};
  std::unique_ptr<Transaction> exclusive;
  std::thread begin_thread([&] {
    exclusive = std::move(manager.begin_exclusive()).value();
    begun = true;
  });
  std::this_thread::sleep_for(milliseconds(50));
  EXPECT_FALSE(begun.load()) << "it waits for the accepted commit";
  log.release();
  writer.join();
  begin_thread.join();
  EXPECT_EQ(exclusive->get(table, "k").value().value, "accepted");
  exclusive->put(table, "k", "exclusive");
  EXPECT_TRUE(manager.commit(*exclusive).ok());
}

// An exclusive BEGIN right after another exclusive commit, while that one
// is not yet durable, waits for it and does not conflict.
TEST(ExclusiveTest, AnExclusiveBeginAfterAnExclusiveCommitThatIsNotDurable) {
  HeldLog log;
  TransactionManager manager(&log);
  VersionedTable table;
  auto first = std::move(manager.begin_exclusive()).value();
  first->put(table, "k", "first");
  log.hold = true;
  std::thread committer([&] { EXPECT_TRUE(manager.commit(*first).ok()); });
  log.wait_for_syncs(1);
  std::unique_ptr<Transaction> second;
  std::atomic<bool> begun{false};
  std::thread begin_thread([&] {
    second = std::move(manager.begin_exclusive()).value();  // the token is free: accepted
    begun = true;
  });
  std::this_thread::sleep_for(milliseconds(50));
  EXPECT_FALSE(begun.load()) << "it waits for the first commit to be durable";
  log.release();
  committer.join();
  begin_thread.join();
  EXPECT_EQ(second->get(table, "k").value().value, "first");
  second->put(table, "k", "second");
  EXPECT_TRUE(manager.commit(*second).ok());
}

// The token goes once the exclusive commit is accepted, before its sync:
// another writer's commit is accepted meanwhile and shares the sync
// (group commit), instead of waiting for it.
TEST(ExclusiveTest, TheTokenGoesWhenTheCommitIsAcceptedBeforeItsSync) {
  HeldLog log;
  TransactionManager manager(&log);
  VersionedTable table;
  auto exclusive = std::move(manager.begin_exclusive()).value();
  exclusive->put(table, "a", "1");
  log.hold = true;
  std::thread exclusive_commit([&] { EXPECT_TRUE(manager.commit(*exclusive).ok()); });
  log.wait_for_syncs(1);  // accepted (appended), syncing
  auto plain = manager.begin();
  plain->put(table, "b", "2");
  std::thread plain_commit([&] { EXPECT_TRUE(manager.commit(*plain).ok()); });
  const auto until = Clock::now() + std::chrono::seconds(10);
  while (log.appends.load() < 2 && Clock::now() < until) std::this_thread::yield();
  EXPECT_EQ(log.appends.load(), 2) << "accepted while the exclusive commit syncs";
  log.release();
  exclusive_commit.join();
  plain_commit.join();
}

// An exclusive transaction destroyed while active gives the token back.
TEST(ExclusiveTest, ADroppedExclusiveTransactionGivesTheTokenBack) {
  TransactionManager manager;
  { auto dropped = std::move(manager.begin_exclusive()).value(); }
  EXPECT_TRUE(manager.begin_exclusive(Clock::now() + milliseconds(100)).ok());
}

}  // namespace
}  // namespace sqlite_mt
