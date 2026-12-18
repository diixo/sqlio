// Self-tests of the deterministic interleaving harness (roadmap M2-1;
// NFR-REL-01, docs/testing/strategy.md "Deterministic interleaving").
// The M2 anomaly tests rely on these guarantees.

#include "support/interleaving.h"

#include "core/latch.h"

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

// --- Asynchronous steps (roadmap M2-1b) --------------------------------------

// The acceptance scenario: a step blocked on a latch stays pending until
// another actor releases the latch, then completes.
TEST(InterleavingAsyncTest, StepBlockedOnALatchStaysPendingUntilReleased) {
  Interleaving schedule;
  const auto writer = schedule.actor("writer");
  const auto reader = schedule.actor("reader");
  SharedLatch latch;
  std::atomic<bool> reader_got_in{false};
  std::atomic<bool> writer_released{false};

  schedule.step(writer, "writer locks", [&] { latch.lock(); });
  const auto read = schedule.step_async(reader, "reader waits for the latch", [&] {
    latch.lock_shared();
    if (!writer_released.load()) throw std::runtime_error("reader got in before the release");
    reader_got_in = true;
    latch.unlock_shared();
  });
  schedule.expect_pending(read, "reader is still blocked");
  schedule.step(writer, "writer unlocks", [&] {
    writer_released = true;
    latch.unlock();
  });
  schedule.await_async(read, "reader finishes");

  ASSERT_EQ(schedule.run(5s), "");  // a deadlock aborts after 5 s, not 30
  EXPECT_TRUE(reader_got_in.load());
  EXPECT_EQ(schedule.trace(),
            (std::vector<std::string>{"writer locks", "reader waits for the latch",
                                      "reader is still blocked", "writer unlocks",
                                      "reader finishes"}));
}

TEST(InterleavingAsyncTest, ExpectPendingFailsWhenTheStepAlreadyFinished) {
  Interleaving schedule;
  const auto a = schedule.actor("A");
  const auto quick = schedule.step_async(a, "A returns at once", [] {});
  schedule.expect_pending(quick, "A should be blocked", 200ms);
  schedule.await_async(quick, "A finishes");
  const std::string error = schedule.run();
  EXPECT_NE(error.find("'A returns at once' finished"), std::string::npos) << error;
}

TEST(InterleavingAsyncTest, AnExceptionInAnAsyncStepIsReported) {
  Interleaving schedule;
  const auto a = schedule.actor("A");
  const auto failing = schedule.step_async(a, "A throws later", [] {
    std::this_thread::sleep_for(5ms);
    throw std::runtime_error("async boom");
  });
  schedule.await_async(failing, "A finishes");
  const auto b = schedule.actor("B");
  bool later_step_ran = false;
  schedule.step(b, "B after the await", [&] { later_step_ran = true; });
  const std::string error = schedule.run();
  EXPECT_NE(error.find("A throws later"), std::string::npos) << error;
  EXPECT_NE(error.find("async boom"), std::string::npos) << error;
  EXPECT_FALSE(later_step_ran);
  EXPECT_EQ(schedule.trace(), std::vector<std::string>{"A throws later"});
}

// An async body fails while another actor's synchronous step is still
// running: run() returns the async error (the first one) without hanging.
TEST(InterleavingAsyncTest, AsyncFailureDuringAnotherActorsStepDoesNotHang) {
  Interleaving schedule;
  const auto a = schedule.actor("A");
  const auto b = schedule.actor("B");
  const auto failing = schedule.step_async(a, "A fails soon", [] {
    std::this_thread::sleep_for(20ms);
    throw std::runtime_error("async failure");
  });
  schedule.step(b, "B works for a while", [] { std::this_thread::sleep_for(300ms); });
  schedule.await_async(failing, "A finishes");
  const std::string error = schedule.run(5s);
  EXPECT_NE(error.find("async failure"), std::string::npos) << error;
}

// If that other step never finishes, run() must not hang in join(): it
// aborts with the stuck step's label and the earlier failure.
TEST(InterleavingAsyncDeathTest, StuckStepAfterAnAsyncFailureAbortsWithBothCauses) {
  EXPECT_DEATH(
      {
        Interleaving schedule;
        const auto a = schedule.actor("A");
        const auto b = schedule.actor("B");
        const auto failing = schedule.step_async(a, "A fails soon", [] {
          std::this_thread::sleep_for(20ms);
          throw std::runtime_error("async failure");
        });
        schedule.step(b, "B blocks", [] { std::this_thread::sleep_for(10s); });
        schedule.await_async(failing, "A finishes");
        (void)schedule.run(300ms);
      },
      "step 'B blocks' of actor 'B' did not finish within 300 ms \\(after an earlier failure: .*async failure");
}

TEST(InterleavingAsyncTest, AsyncBodiesRunOnTheirActorsThread) {
  Interleaving schedule;
  const auto a = schedule.actor("A");
  std::thread::id sync_thread, async_thread;
  schedule.step(a, "A sync", [&] { sync_thread = std::this_thread::get_id(); });
  const auto handle = schedule.step_async(a, "A async", [&] { async_thread = std::this_thread::get_id(); });
  schedule.await_async(handle, "A async finishes");
  ASSERT_EQ(schedule.run(5s), "");
  EXPECT_EQ(sync_thread, async_thread);
  EXPECT_NE(async_thread, std::this_thread::get_id());
}

// ASSERT_* inside an async body stops the script (child process, as for
// synchronous steps).
int run_schedule_with_failing_async_assert() {
  bool later_step_ran = false;
  Interleaving schedule;
  const auto a = schedule.actor("A");
  const auto b = schedule.actor("B");
  const auto handle = schedule.step_async(a, "A asserts", [] { ASSERT_TRUE(false) << "deliberate"; });
  schedule.await_async(handle, "A finishes");
  schedule.step(b, "B later", [&] { later_step_ran = true; });
  const std::string error = schedule.run(5s);
  const bool stopped = !later_step_ran && error.find("fatal gtest assertion") != std::string::npos &&
                       error.find("A asserts") != std::string::npos;
  return stopped ? 0 : 1;
}

TEST(InterleavingAsyncDeathTest, AFatalAssertionInAnAsyncBodyStopsTheScript) {
  EXPECT_EXIT(std::exit(run_schedule_with_failing_async_assert()), ::testing::ExitedWithCode(0), "");
}

TEST(InterleavingAsyncTest, OtherActorsRunWhileAnAsyncStepIsBusy) {
  Interleaving schedule;
  const auto a = schedule.actor("A");
  const auto b = schedule.actor("B");
  std::atomic<bool> release{false};
  std::atomic<int> b_steps{0};
  const auto busy = schedule.step_async(a, "A spins until released", [&] {
    while (!release.load()) std::this_thread::yield();
  });
  for (int i = 0; i < 3; ++i) schedule.step(b, "B step " + std::to_string(i), [&] { ++b_steps; });
  schedule.step(b, "B releases A", [&] { release = true; });
  schedule.await_async(busy, "A finishes");
  ASSERT_EQ(schedule.run(5s), "");
  EXPECT_EQ(b_steps.load(), 3);
}

TEST(InterleavingAsyncDeathTest, AnAwaitThatTimesOutAbortsWithTheLabel) {
  EXPECT_DEATH(
      {
        Interleaving schedule;
        const auto a = schedule.actor("A");
        const auto slow = schedule.step_async(a, "A sleeps", [] { std::this_thread::sleep_for(10s); });
        schedule.await_async(slow, "A finishes");
        (void)schedule.run(100ms);
      },
      "async step 'A sleeps' of actor 'A' did not finish within 100 ms");
}

TEST(InterleavingAsyncDeathTest, EveryAsyncStepMustBeAwaitedOnce) {
  EXPECT_DEATH(
      {
        Interleaving schedule;
        const auto a = schedule.actor("A");
        (void)schedule.step_async(a, "never awaited", [] {});
        (void)schedule.run();
      },
      "async step without await_async");
  EXPECT_DEATH(
      {
        Interleaving schedule;
        const auto a = schedule.actor("A");
        const auto once = schedule.step_async(a, "awaited twice", [] {});
        schedule.await_async(once, "first");
        schedule.await_async(once, "second");
      },
      "awaited twice");
  EXPECT_DEATH(
      {
        Interleaving schedule;
        const auto a = schedule.actor("A");
        const auto busy = schedule.step_async(a, "A busy", [] {});
        schedule.step(a, "A again before the await", [] {});
        schedule.await_async(busy, "A finishes");
      },
      "async step is not awaited yet");
  EXPECT_DEATH(
      {
        Interleaving schedule;
        const auto a = schedule.actor("A");
        const auto done = schedule.step_async(a, "A", [] {});
        schedule.await_async(done, "A finishes");
        schedule.expect_pending(done, "too late");
      },
      "expect_pending\\(\\) after await_async\\(\\)");
}

}  // namespace
}  // namespace multisqlite
