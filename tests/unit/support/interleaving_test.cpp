// Self-tests of the deterministic interleaving harness (roadmap M2-1;
// NFR-REL-01, docs/testing/strategy.md "Deterministic interleaving").
// The M2 anomaly tests rely on these guarantees.

#include "support/interleaving.h"

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <set>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

namespace multisqlite {
namespace {

using test_support::Interleaving;
using namespace std::chrono_literals;

// A scripted two-thread schedule runs in exactly the stated order, every time.
TEST(InterleavingTest, TwoThreadScheduleRunsInTheStatedOrderEveryTime) {
  const std::vector<std::string> script = {"T1 begin", "T2 begin", "T2 write",
                                           "T1 write", "T1 commit", "T2 commit"};
  for (int run = 0; run < 200; ++run) {
    Interleaving schedule;
    const auto t1 = schedule.actor("T1");
    const auto t2 = schedule.actor("T2");
    std::vector<std::string> order;  // written only by the step running now
    for (const std::string& label : script) {
      schedule.step(label.rfind("T1", 0) == 0 ? t1 : t2, label,
                    [&order, label] { order.push_back(label); });
    }
    const std::string error = schedule.run();
    ASSERT_EQ(error, "") << "run " << run;
    ASSERT_EQ(order, script) << "run " << run;
    ASSERT_EQ(schedule.trace(), script) << "run " << run;
  }
}

// Deterministic proof that a step starts only after the previous one has
// finished: every step marks itself as running, pauses, and fails if
// another step is running at the same time.
TEST(InterleavingTest, NoTwoStepsEverOverlap) {
  Interleaving schedule;
  const auto a = schedule.actor("A");
  const auto b = schedule.actor("B");
  std::atomic<int> running{0};
  for (int i = 0; i < 20; ++i) {
    schedule.step(i % 2 == 0 ? a : b, "step " + std::to_string(i), [&running] {
      if (running.fetch_add(1) != 0) throw std::runtime_error("two steps overlap");
      std::this_thread::sleep_for(2ms);
      running.fetch_sub(1);
    });
  }
  EXPECT_EQ(schedule.run(), "");
}

TEST(InterleavingTest, AnExceptionWithAnEmptyMessageStillFails) {
  Interleaving schedule;
  const auto a = schedule.actor("A");
  bool later_step_ran = false;
  schedule.step(a, "A throws empty", [] { throw std::runtime_error(""); });
  schedule.step(a, "A later", [&] { later_step_ran = true; });
  const std::string error = schedule.run();
  EXPECT_NE(error.find("empty message"), std::string::npos) << error;
  EXPECT_FALSE(later_step_ran);
}

// ASSERT_* inside a step returns only from the lambda; the harness must
// still stop. The check runs in a child process, where the failure is
// recorded normally (EXPECT_FATAL_FAILURE would intercept it and hide it
// from the harness). The child exits with 0 only if the schedule stopped.
int run_schedule_with_failing_assert() {
  bool later_step_ran = false;
  Interleaving schedule;
  const auto a = schedule.actor("A");
  schedule.step(a, "A asserts", [] { ASSERT_TRUE(false) << "deliberate"; });
  schedule.step(a, "A later", [&] { later_step_ran = true; });
  const std::string error = schedule.run();
  const bool stopped = !later_step_ran && error.find("fatal gtest assertion") != std::string::npos;
  return stopped ? 0 : 1;
}

TEST(InterleavingDeathTest, AFatalAssertionInAStepStopsTheSchedule) {
  EXPECT_EXIT(std::exit(run_schedule_with_failing_assert()), ::testing::ExitedWithCode(0), "");
}

TEST(InterleavingTest, EachActorRunsAllItsStepsOnItsOwnThread) {
  Interleaving schedule;
  const auto a = schedule.actor("A");
  const auto b = schedule.actor("B");
  std::vector<std::thread::id> a_threads, b_threads;
  const std::thread::id main_thread = std::this_thread::get_id();
  for (int i = 0; i < 5; ++i) {
    schedule.step(a, "A" + std::to_string(i), [&] { a_threads.push_back(std::this_thread::get_id()); });
    schedule.step(b, "B" + std::to_string(i), [&] { b_threads.push_back(std::this_thread::get_id()); });
  }
  ASSERT_EQ(schedule.run(), "");
  ASSERT_EQ(a_threads.size(), 5u);
  ASSERT_EQ(b_threads.size(), 5u);
  EXPECT_EQ(std::set<std::thread::id>(a_threads.begin(), a_threads.end()).size(), 1u);
  EXPECT_EQ(std::set<std::thread::id>(b_threads.begin(), b_threads.end()).size(), 1u);
  EXPECT_NE(a_threads[0], b_threads[0]);
  EXPECT_NE(a_threads[0], main_thread);
  EXPECT_NE(b_threads[0], main_thread);
}

// Steps see the effects of earlier steps without extra synchronisation; the
// harness provides the happens-before order. TSan in CI checks this.
TEST(InterleavingTest, StepsSeeEarlierStepsWithoutDataRaces) {
  Interleaving schedule;
  const auto a = schedule.actor("A");
  const auto b = schedule.actor("B");
  long value = 0;  // plain, non-atomic
  for (int i = 0; i < 100; ++i) {
    schedule.step(i % 2 == 0 ? a : b, "step " + std::to_string(i), [&value, i] {
      if (value != i) throw std::runtime_error("saw a stale value");
      value = i + 1;
    });
  }
  EXPECT_EQ(schedule.run(), "");
  EXPECT_EQ(value, 100);
}

TEST(InterleavingTest, ActorsWithoutStepsAndEmptySchedulesAreFine) {
  Interleaving empty;
  EXPECT_EQ(empty.run(), "");
  Interleaving idle;
  idle.actor("idle");
  const auto busy = idle.actor("busy");
  idle.step(busy, "only step", [] {});
  EXPECT_EQ(idle.run(), "");
  EXPECT_EQ(idle.trace(), std::vector<std::string>{"only step"});
}

TEST(InterleavingTest, AnExceptionStopsTheScheduleAndIsReported) {
  Interleaving schedule;
  const auto a = schedule.actor("A");
  const auto b = schedule.actor("B");
  bool later_step_ran = false;
  schedule.step(a, "A ok", [] {});
  schedule.step(b, "B throws", [] { throw std::runtime_error("boom"); });
  schedule.step(a, "A later", [&] { later_step_ran = true; });
  const std::string error = schedule.run();
  EXPECT_NE(error.find("B throws"), std::string::npos) << error;
  EXPECT_NE(error.find("boom"), std::string::npos) << error;
  EXPECT_FALSE(later_step_ran);
  EXPECT_EQ(schedule.trace(), std::vector<std::string>{"A ok"});
}

// A step that blocks longer than the step timeout ends the test process with
// a clear message, so a deadlock fails the test instead of stalling CI.
TEST(InterleavingDeathTest, AStuckStepAbortsWithItsLabel) {
  EXPECT_DEATH(
      {
        Interleaving schedule;
        const auto a = schedule.actor("A");
        schedule.step(a, "A waits forever", [] { std::this_thread::sleep_for(10s); });
        (void)schedule.run(100ms);
      },
      "step 'A waits forever' of actor 'A' did not finish within 100 ms");
}

using InterleavingMisuseDeathTest = ::testing::Test;

TEST_F(InterleavingMisuseDeathTest, RunningTwiceOrAddingStepsAfterRunAborts) {
  EXPECT_DEATH(
      {
        Interleaving schedule;
        (void)schedule.run();
        (void)schedule.run();
      },
      "run\\(\\) called twice");
  EXPECT_DEATH(
      {
        Interleaving schedule;
        const auto a = schedule.actor("A");
        (void)schedule.run();
        schedule.step(a, "late", [] {});
      },
      "step\\(\\) after run\\(\\)");
}

}  // namespace
}  // namespace multisqlite
