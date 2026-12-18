// Concurrency proof for disjoint writers (roadmap M2-6, FR-TX-02, spec §9).
//
// FR-TX-02 asks for proof by execution intervals measured inside the
// engine, not by API entry times. Each transaction's interval runs from the
// test point after begin() has taken its snapshot to the test point after
// commit() has finished (its writes published). Every transaction reads its
// own pre-created row, inserts a key of its own and updates its row. At the
// test point where the update has been staged, it waits until all N
// transactions have staged theirs. An engine that serialized writers (a
// writer lock held from the first write, as in stock SQLite) could never
// have N transactions there at once: the barrier would time out and the
// test fails. The test then checks, from the engine's own events, that all
// N intervals share a common point, and that every transaction committed.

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

// Waits until `count` workers have arrived or the deadline passes. After a
// timeout it lets every later arrival through, so a serializing engine
// fails the test instead of hanging it.
class Barrier {
 public:
  Barrier(int count, std::chrono::milliseconds timeout) : count_(count), timeout_(timeout) {}

  void arrive() {
    std::unique_lock<std::mutex> lock(mutex_);
    ++arrived_;
    if (arrived_ >= count_) {
      ready_.notify_all();
      return;
    }
    if (timed_out_) return;
    if (!ready_.wait_for(lock, timeout_, [&] { return arrived_ >= count_; })) timed_out_ = true;
  }

  bool timed_out() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return timed_out_;
  }

 private:
  mutable std::mutex mutex_;
  std::condition_variable ready_;
  const int count_;
  const std::chrono::milliseconds timeout_;
  int arrived_ = 0;
  bool timed_out_ = false;
};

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
  test_points::ScopedHandler on_begin("transaction.transaction_manager.begin.snapshot_taken", [&] {
    if (t_worker < 0) return;
    Interval& interval = intervals[static_cast<std::size_t>(t_worker)];
    interval.start_seq = ++sequence;
    interval.start_time = Clock::now();
  });
  test_points::ScopedHandler on_staged("transaction.transaction.put.staged", [&] {
    if (t_worker >= 0) staged.arrive();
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
      read_values[index] = txn->get(table, row_key(i)).value;
      const Status inserted = txn->insert(table, new_key(i), "inserted");
      if (!inserted.ok()) {
        commits[index] = inserted;
        manager.rollback(*txn);
        return;
      }
      txn->put(table, row_key(i), std::to_string(i + 1));  // waits at the barrier
      commits[index] = manager.commit(*txn);
    });
  }
  for (std::thread& worker : workers) worker.join();

  ASSERT_FALSE(staged.timed_out()) << "not all " << n << " writers were inside the engine at once";

  std::uint64_t latest_start = 0;
  std::uint64_t earliest_end = UINT64_MAX;
  std::ostringstream report;
  const Clock::time_point origin = intervals[0].start_time;
  for (int i = 0; i < n; ++i) {
    const auto index = static_cast<std::size_t>(i);
    const Interval& interval = intervals[index];
    EXPECT_TRUE(commits[index].ok()) << "worker " << i << ": " << commits[index].to_string();
    EXPECT_EQ(read_values[index], "0") << "worker " << i;
    ASSERT_NE(interval.start_seq, 0u) << "worker " << i << ": no begin event";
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
    EXPECT_EQ(reader->get(table, row_key(i)).value, std::to_string(i + 1)) << "worker " << i;
    EXPECT_TRUE(reader->get(table, new_key(i)).found) << "worker " << i;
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
        const int value = std::stoi(txn->get(table, row_key(i)).value);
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
    EXPECT_EQ(reader->get(table, row_key(i)).value, std::to_string(kRounds)) << "worker " << i;
  }
}

INSTANTIATE_TEST_SUITE_P(Writers, DisjointWritersTest, ::testing::Values(2, 4, 8),
                         [](const ::testing::TestParamInfo<int>& info) {
                           return "N" + std::to_string(info.param);
                         });

}  // namespace
}  // namespace sqlite_mt
