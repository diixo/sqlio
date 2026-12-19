// Worker pool with help-while-waiting (roadmap M2-10; spec §5.2).

#include "scheduler/thread_pool.h"

#include "core/limits.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <functional>
#include <mutex>
#include <set>
#include <stdexcept>
#include <thread>
#include <vector>

namespace sqlite_mt {
namespace {

using namespace std::chrono_literals;

TaskHandle submit_or_fail(ThreadPool& pool, std::function<void()> work) {
  Result<TaskHandle> task = pool.submit(std::move(work));
  if (!task.ok()) throw std::runtime_error("submit: " + task.status().to_string());
  return task.value();
}

bool wait_for(const std::atomic<bool>& flag) {
  const auto deadline = std::chrono::steady_clock::now() + 5s;
  while (!flag.load() && std::chrono::steady_clock::now() < deadline) {
    std::this_thread::sleep_for(1ms);
  }
  return flag.load();
}

// Sum of a tree of nested tasks: every node submits its children to the
// same pool and waits for them.
int tree_sum(ThreadPool& pool, int depth, int fan_out) {
  if (depth == 0) return 1;
  std::vector<int> results(static_cast<std::size_t>(fan_out), 0);
  std::vector<TaskHandle> children;
  for (int i = 0; i < fan_out; ++i) {
    children.push_back(submit_or_fail(pool, [&pool, &results, i, depth, fan_out] {
      results[static_cast<std::size_t>(i)] = tree_sum(pool, depth - 1, fan_out);
    }));
  }
  int sum = 1;
  for (std::size_t i = 0; i < children.size(); ++i) {
    pool.wait(children[i]);
    sum += results[i];
  }
  return sum;
}

// The roadmap's criterion: nested tasks on a pool of size 1 complete. The
// only worker runs the root, which waits for children nobody else could
// run: it runs them itself.
TEST(ThreadPoolTest, NestedTasksOnAPoolOfSizeOneComplete) {
  ThreadPool pool(1);
  ASSERT_EQ(pool.size(), 1u);
  int sum = 0;
  std::atomic<bool> root_started{false};
  std::thread::id root_thread;
  const TaskHandle root = submit_or_fail(pool, [&] {
    root_thread = std::this_thread::get_id();
    root_started = true;
    sum = tree_sum(pool, 4, 3);
  });
  // Let the worker take the root, so that the only worker is the one that
  // waits (and this thread only waits for a task already running).
  ASSERT_TRUE(wait_for(root_started));
  pool.wait(root);
  EXPECT_NE(root_thread, std::this_thread::get_id());
  EXPECT_EQ(sum, 1 + 3 + 9 + 27 + 81);
}

// The same with every worker busy in nested waits at once.
TEST(ThreadPoolTest, NestedTasksCompleteWhenEveryWorkerIsWaiting) {
  ThreadPool pool(2);
  std::atomic<int> total{0};
  std::vector<TaskHandle> roots;
  for (int r = 0; r < 6; ++r) {
    roots.push_back(submit_or_fail(pool, [&] { total += tree_sum(pool, 3, 3); }));
  }
  for (const TaskHandle& root : roots) pool.wait(root);
  EXPECT_EQ(total.load(), 6 * (1 + 3 + 9 + 27));
}

// A thread outside the pool that waits for a queued task runs it itself,
// even while every worker is blocked.
TEST(ThreadPoolTest, AWaiterRunsAQueuedTaskItself) {
  ThreadPool pool(1);
  std::atomic<bool> blocker_running{false};
  std::atomic<bool> release{false};
  const TaskHandle blocker = submit_or_fail(pool, [&] {
    blocker_running = true;
    const auto deadline = std::chrono::steady_clock::now() + 5s;
    while (!release.load() && std::chrono::steady_clock::now() < deadline) {
      std::this_thread::yield();
    }
  });
  const bool blocked = wait_for(blocker_running);
  std::thread::id ran_on;
  const TaskHandle task = submit_or_fail(pool, [&] { ran_on = std::this_thread::get_id(); });
  pool.wait(task);
  EXPECT_EQ(ran_on, std::this_thread::get_id());
  EXPECT_FALSE(pool.done(blocker));
  release = true;
  pool.wait(blocker);
  EXPECT_TRUE(pool.done(blocker));
  EXPECT_TRUE(blocked);
}

// The pool is bounded: no thread per task. (That the workers do run in
// parallel is WorkersRunInParallel.)
TEST(ThreadPoolTest, RunsAtMostSizeTasksAtOnce) {
  constexpr std::size_t kWorkers = 3;
  ThreadPool pool(kWorkers);
  std::atomic<int> running{0};
  std::atomic<int> peak{0};
  std::mutex ids_mutex;
  std::set<std::thread::id> ids;
  std::vector<TaskHandle> tasks;
  for (int i = 0; i < 30; ++i) {
    tasks.push_back(submit_or_fail(pool, [&] {
      const int now = ++running;
      int seen = peak.load();
      while (now > seen && !peak.compare_exchange_weak(seen, now)) {
      }
      {
        std::lock_guard<std::mutex> guard(ids_mutex);
        ids.insert(std::this_thread::get_id());
      }
      std::this_thread::sleep_for(2ms);
      --running;
    }));
  }
  // This thread may run a task it waits for that is still queued, so it is
  // one more possible runner: the bound is kWorkers + 1.
  for (const TaskHandle& task : tasks) pool.wait(task);
  EXPECT_LE(peak.load(), static_cast<int>(kWorkers) + 1);
  EXPECT_LE(ids.size(), kWorkers + 1);
}

TEST(ThreadPoolTest, WorkersRunInParallel) {
  constexpr int kWorkers = 4;
  ThreadPool pool(kWorkers);
  std::atomic<int> arrived{0};
  std::atomic<bool> all_met{true};
  std::vector<TaskHandle> tasks;
  for (int i = 0; i < kWorkers; ++i) {
    tasks.push_back(submit_or_fail(pool, [&] {
      ++arrived;
      const auto deadline = std::chrono::steady_clock::now() + 5s;
      while (arrived.load() < kWorkers && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::yield();
      }
      if (arrived.load() < kWorkers) all_met = false;
    }));
  }
  // Wait until the workers have taken every task (all are spinning), so
  // that this thread runs none itself.
  const auto deadline = std::chrono::steady_clock::now() + 5s;
  while (arrived.load() < kWorkers && std::chrono::steady_clock::now() < deadline) {
    std::this_thread::sleep_for(1ms);
  }
  for (const TaskHandle& task : tasks) pool.wait(task);
  EXPECT_TRUE(all_met.load());
}

TEST(ThreadPoolTest, AnExceptionReachesTheWaiter) {
  ThreadPool pool(2);
  const TaskHandle failing = submit_or_fail(pool, [] { throw std::runtime_error("boom"); });
  EXPECT_THROW(pool.wait(failing), std::runtime_error);
  EXPECT_TRUE(pool.done(failing));
  EXPECT_THROW(pool.wait(failing), std::runtime_error);  // every wait sees it
  // The pool still works.
  bool ran = false;
  pool.wait(submit_or_fail(pool, [&] { ran = true; }));
  EXPECT_TRUE(ran);
}

// Backpressure: a bounded queue refuses work beyond its size.
TEST(ThreadPoolTest, ABoundedQueueRefusesWorkWhenFull) {
  ThreadPool pool(1, /*max_queued=*/2);
  std::atomic<bool> blocker_running{false};
  std::atomic<bool> release{false};
  const TaskHandle blocker = submit_or_fail(pool, [&] {
    blocker_running = true;
    const auto deadline = std::chrono::steady_clock::now() + 5s;
    while (!release.load() && std::chrono::steady_clock::now() < deadline) {
      std::this_thread::yield();
    }
  });
  const bool blocked = wait_for(blocker_running);  // no longer queued
  const Result<TaskHandle> first = pool.submit([] {});
  const Result<TaskHandle> second = pool.submit([] {});
  const Result<TaskHandle> third = pool.submit([] {});
  release = true;
  ASSERT_TRUE(blocked);
  ASSERT_TRUE(first.ok());
  ASSERT_TRUE(second.ok());
  ASSERT_FALSE(third.ok());
  EXPECT_EQ(third.status().code(), StatusCode::kLimitExceeded);
  pool.wait(first.value());
  pool.wait(second.value());
  pool.wait(blocker);
}

// The destructor runs what is still queued, including tasks submitted by
// tasks, before it joins.
TEST(ThreadPoolTest, TheDestructorRunsQueuedTasks) {
  std::atomic<int> ran{0};
  {
    ThreadPool pool(1);
    for (int i = 0; i < 20; ++i) {
      (void)submit_or_fail(pool, [&pool, &ran] {
        ++ran;
        (void)submit_or_fail(pool, [&ran] { ++ran; });
      });
    }
  }
  EXPECT_EQ(ran.load(), 40);
}

TEST(ThreadPoolTest, ZeroMeansTheNumberOfHardwareThreads) {
  ThreadPool pool(0);
  EXPECT_GE(pool.size(), 1u);
  EXPECT_EQ(pool.size(), std::min<std::size_t>(std::max(1u, std::thread::hardware_concurrency()),
                                                Limits::kMaxWorkerThreadsCeiling));
}

using ThreadPoolDeathTest = ::testing::Test;

TEST_F(ThreadPoolDeathTest, WaitingForAnEmptyHandleAborts) {
  EXPECT_DEATH(
      {
        ThreadPool pool(1);
        pool.wait(TaskHandle());
      },
      "waiting for an empty task handle");
}

TEST_F(ThreadPoolDeathTest, WaitingForATaskOfAnotherPoolAborts) {
  EXPECT_DEATH(
      {
        ThreadPool a(1);
        ThreadPool b(1);
        const TaskHandle task = b.submit([] {}).value();
        a.wait(task);
      },
      "waiting for a task of another pool");
}

TEST_F(ThreadPoolDeathTest, TooManyThreadsAborts) {
  EXPECT_DEATH({ ThreadPool pool(100000); }, "too many worker threads");
}

}  // namespace
}  // namespace sqlite_mt
