// Concurrency proof for disjoint writers (roadmap M2-6, FR-TX-02, spec §8.3).
//
// FR-TX-02 asks for proof by execution intervals measured inside the
// engine, not by API entry times. Every transaction reads its own
// pre-created row, inserts a key of its own and updates its row. Its
// interval runs from the engine's test point after that update has been
// staged (a SQLite-style writer lock would be held from the first write at
// the latest) to the test point after commit() has finished (writes
// published). At the staged point each transaction waits until all N
// distinct transactions have staged theirs.
//
// The barrier carries the proof: an engine that serialized writers could
// never have N transactions holding staged, uncommitted writes at once, so
// the barrier times out (after 10 s, failing the test rather than hanging
// it). The test asserts that all N arrived without a timeout, then checks
// from the engine's own events that all N intervals contain a common
// moment, and that every transaction committed with the expected values.
//
// Spec §8.3 asks for one connection per thread; connections arrive in M2-9,
// until then each thread uses its own transaction.

#include "transaction/transaction_manager.h"

#include "core/test_points.h"
#include "storage/versioned_table.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

namespace sqlite_mt {
namespace {

using namespace std::chrono_literals;
using Clock = std::chrono::steady_clock;

// Which worker the current thread is; -1 for the test's own thread.
thread_local int t_worker = -1;

// Engine events of one worker, stamped with a global sequence number (a
// total order of all events) and the time.
struct Interval {
  std::uint64_t start_seq = 0;
  std::uint64_t end_seq = 0;
  Clock::time_point start_time;
  Clock::time_point end_time;
};

// Waits until `count` distinct workers have arrived, the barrier is given
// up, or the deadline passes. After a timeout or give_up() every later
// arrival passes straight through, so a serializing engine or a failed
// worker fails the test instead of hanging it.
class Barrier {
 public:
  Barrier(int count, std::chrono::milliseconds timeout)
      : arrived_(static_cast<std::size_t>(count), false), timeout_(timeout) {}

  void arrive(int worker) {
    std::unique_lock<std::mutex> lock(mutex_);
    std::vector<bool>::reference seen = arrived_.at(static_cast<std::size_t>(worker));
    if (!seen) {
      seen = true;
      ++distinct_;
    }
    if (all_arrived_locked()) {
      ready_.notify_all();
      return;
    }
    if (timed_out_ || given_up_) return;
    ++waiting_;
    if (!ready_.wait_for(lock, timeout_, [&] { return all_arrived_locked() || given_up_; })) {
      timed_out_ = true;
    }
    --waiting_;
  }

  int waiting() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return waiting_;
  }

  // A worker that cannot reach the barrier releases the others at once.
  void give_up() {
    std::lock_guard<std::mutex> lock(mutex_);
    given_up_ = true;
    ready_.notify_all();
  }

  bool all_arrived() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return all_arrived_locked();
  }

  bool timed_out() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return timed_out_;
  }

 private:
  bool all_arrived_locked() const { return distinct_ == arrived_.size(); }

  mutable std::mutex mutex_;
  std::condition_variable ready_;
  std::vector<bool> arrived_;
  const std::chrono::milliseconds timeout_;
  std::size_t distinct_ = 0;
  int waiting_ = 0;
  bool timed_out_ = false;
  bool given_up_ = false;
};

// --- The barrier itself (it is what makes a serializing engine fail) ------------------

TEST(ProofBarrierTest, AWorkerThatNeverArrivesTimesOutInsteadOfHanging) {
  Barrier barrier(2, 100ms);
  barrier.arrive(0);  // returns after the timeout
  EXPECT_TRUE(barrier.timed_out());
  EXPECT_FALSE(barrier.all_arrived());
}

TEST(ProofBarrierTest, ArrivingTwiceCountsOnce) {
  Barrier barrier(2, 100ms);
  barrier.arrive(0);
  barrier.arrive(0);
  EXPECT_FALSE(barrier.all_arrived());
}

TEST(ProofBarrierTest, AllWorkersArrivingReleasesEveryoneWithoutTimeout) {
  Barrier barrier(2, 10s);
  std::thread other([&] { barrier.arrive(1); });
  barrier.arrive(0);
  other.join();
  EXPECT_TRUE(barrier.all_arrived());
  EXPECT_FALSE(barrier.timed_out());
}

TEST(ProofBarrierTest, GivingUpReleasesWaitersAtOnce) {
  Barrier barrier(2, 10s);
  const Clock::time_point start = Clock::now();
  std::thread waiter([&] { barrier.arrive(0); });
  while (barrier.waiting() == 0) std::this_thread::yield();  // it is inside wait_for
  barrier.give_up();
  waiter.join();
  EXPECT_LT(Clock::now() - start, 5s);
  EXPECT_FALSE(barrier.all_arrived());
}

// --- The proof ----------------------------------------------------------------------

std::string row_key(int worker) { return "row-" + std::to_string(worker); }
std::string new_key(int worker) { return "new-" + std::to_string(worker); }

class DisjointWritersTest : public ::testing::TestWithParam<int> {};

TEST_P(DisjointWritersTest, OverlapInsideTheEngineAndAllCommit) {
  if (!test_points::enabled()) GTEST_SKIP() << "built without test points";
  const int n = GetParam();
  TransactionManager manager;
  VersionedTable table;
  {
    auto setup = manager.begin();
    for (int i = 0; i < n; ++i) setup->put(table, row_key(i), "0");
    ASSERT_TRUE(manager.commit(*setup).ok());
  }

  std::atomic<std::uint64_t> sequence{0};
  std::vector<Interval> intervals(static_cast<std::size_t>(n));
  Barrier staged(n, 10s);
  std::vector<Status> commits(static_cast<std::size_t>(n), Status::Ok());
  std::vector<std::string> read_values(static_cast<std::size_t>(n));

  // Handlers run on the worker's own thread; each worker writes only its
  // own Interval, and join() publishes them to the test thread.
  test_points::ScopedHandler on_staged("transaction.transaction.put.staged", [&] {
    if (t_worker < 0) return;
    Interval& interval = intervals[static_cast<std::size_t>(t_worker)];
    if (interval.start_seq == 0) {
      interval.start_seq = ++sequence;
      interval.start_time = Clock::now();
    }
    staged.arrive(t_worker);
  });
  test_points::ScopedHandler on_finished("transaction.transaction_manager.commit.finished", [&] {
    if (t_worker < 0) return;
    Interval& interval = intervals[static_cast<std::size_t>(t_worker)];
    interval.end_seq = ++sequence;
    interval.end_time = Clock::now();
  });

  std::vector<std::thread> workers;
  for (int i = 0; i < n; ++i) {
    workers.emplace_back([&, i] {
      t_worker = i;
      const auto index = static_cast<std::size_t>(i);
      auto txn = manager.begin();
      read_values[index] = txn->get(table, row_key(i)).value().value;
      const Status inserted = txn->insert(table, new_key(i), "inserted");
      if (!inserted.ok()) {
        commits[index] = inserted;
        staged.give_up();  // the others need not wait for the timeout
        manager.rollback(*txn);
        return;
      }
      txn->put(table, row_key(i), std::to_string(i + 1));  // waits at the barrier
      commits[index] = manager.commit(*txn);
    });
  }
  for (std::thread& worker : workers) worker.join();

  // Statuses first, so that a failed worker is reported as such.
  for (int i = 0; i < n; ++i) {
    const auto index = static_cast<std::size_t>(i);
    EXPECT_TRUE(commits[index].ok()) << "worker " << i << ": " << commits[index].to_string();
    EXPECT_EQ(read_values[index], "0") << "worker " << i;
  }
  ASSERT_TRUE(staged.all_arrived()) << "not every writer reached the staged-write point";
  ASSERT_FALSE(staged.timed_out()) << "not all " << n << " writers were inside the engine at once";

  std::uint64_t latest_start = 0;
  std::uint64_t earliest_end = UINT64_MAX;
  std::ostringstream report;
  const Clock::time_point origin = intervals[0].start_time;
  for (int i = 0; i < n; ++i) {
    const Interval& interval = intervals[static_cast<std::size_t>(i)];
    ASSERT_NE(interval.start_seq, 0u) << "worker " << i << ": no staged-write event";
    ASSERT_NE(interval.end_seq, 0u) << "worker " << i << ": no commit event";
    latest_start = std::max(latest_start, interval.start_seq);
    earliest_end = std::min(earliest_end, interval.end_seq);
    using std::chrono::duration_cast;
    using std::chrono::microseconds;
    report << " [" << duration_cast<microseconds>(interval.start_time - origin).count() << ", "
           << duration_cast<microseconds>(interval.end_time - origin).count() << "] us";
  }
  // All intervals contain the moment between the last start and the first end.
  EXPECT_LT(latest_start, earliest_end) << "intervals do not all overlap:" << report.str();
  RecordProperty("intervals", report.str());

  auto reader = manager.begin();
  for (int i = 0; i < n; ++i) {
    EXPECT_EQ(reader->get(table, row_key(i)).value().value, std::to_string(i + 1)) << "worker " << i;
    EXPECT_TRUE(reader->get(table, new_key(i)).value().found) << "worker " << i;
  }
}

// Without forcing overlap: many rounds of disjoint read-modify-write and
// insert transactions never conflict, and no update is lost. Run under
// TSan in CI.
TEST_P(DisjointWritersTest, RepeatedDisjointTransactionsNeverConflict) {
  const int n = GetParam();
  constexpr int kRounds = 200;
  TransactionManager manager;
  VersionedTable table;
  {
    auto setup = manager.begin();
    for (int i = 0; i < n; ++i) setup->put(table, row_key(i), "0");
    ASSERT_TRUE(manager.commit(*setup).ok());
  }
  std::atomic<int> failures{0};
  std::vector<std::thread> workers;
  for (int i = 0; i < n; ++i) {
    workers.emplace_back([&, i] {
      for (int round = 0; round < kRounds; ++round) {
        auto txn = manager.begin();
        const int value = std::stoi(txn->get(table, row_key(i)).value().value);
        const Status inserted =
            txn->insert(table, new_key(i) + "-" + std::to_string(round), "inserted");
        if (!inserted.ok()) {
          ++failures;
          manager.rollback(*txn);
          continue;
        }
        txn->put(table, row_key(i), std::to_string(value + 1));
        if (!manager.commit(*txn).ok()) ++failures;
      }
    });
  }
  for (std::thread& worker : workers) worker.join();

  EXPECT_EQ(failures.load(), 0);
  auto reader = manager.begin();
  for (int i = 0; i < n; ++i) {
    EXPECT_EQ(reader->get(table, row_key(i)).value().value, std::to_string(kRounds)) << "worker " << i;
  }
}

INSTANTIATE_TEST_SUITE_P(Writers, DisjointWritersTest, ::testing::Values(2, 4, 8),
                         [](const ::testing::TestParamInfo<int>& info) {
                           return "N" + std::to_string(info.param);
                         });

}  // namespace
}  // namespace sqlite_mt
