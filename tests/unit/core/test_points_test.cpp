// Test sync points (roadmap M2-2): named places in the engine where a test
// can run code, for example to park a thread inside an engine call.

#include "core/test_points.h"

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <memory>
#include <string>
#include <thread>
#include <vector>

namespace multisqlite {
namespace {

// Builds with tests compile test points in by default (MULTISQLITE_TEST_POINTS);
// tests that need them skip otherwise.
TEST(TestPointsTest, EnabledInTestBuilds) {
  if (!test_points::enabled()) GTEST_SKIP() << "built without test points";
  SUCCEED();
}

TEST(TestPointsTest, HitWithoutHandlerDoesNothing) {
  MULTISQLITE_TEST_POINT("test.nothing.registered");
  SUCCEED();
}

TEST(TestPointsTest, ScopedHandlerRunsOnlyForItsNameAndOnlyWhileAlive) {
  if (!test_points::enabled()) GTEST_SKIP() << "built without test points";
  int calls = 0;
  {
    test_points::ScopedHandler handler("test.point.a", [&] { ++calls; });
    MULTISQLITE_TEST_POINT("test.point.a");
    MULTISQLITE_TEST_POINT("test.point.b");
    MULTISQLITE_TEST_POINT("test.point.a");
    EXPECT_EQ(calls, 2);
  }
  MULTISQLITE_TEST_POINT("test.point.a");
  EXPECT_EQ(calls, 2);
}

TEST(TestPointsTest, HandlersRunOnTheThreadThatHitsThePoint) {
  if (!test_points::enabled()) GTEST_SKIP() << "built without test points";
  std::thread::id seen;
  test_points::ScopedHandler handler("test.point.thread", [&] { seen = std::this_thread::get_id(); });
  std::thread other([] { MULTISQLITE_TEST_POINT("test.point.thread"); });
  const std::thread::id other_id = other.get_id();
  other.join();
  EXPECT_EQ(seen, other_id);
}

// Hits and handler changes from several threads at once (TSan in CI).
TEST(TestPointsTest, ConcurrentHitsAndHandlerChanges) {
  std::atomic<int> calls{0};
  std::atomic<bool> stop{false};
  std::vector<std::thread> hitters;
  for (int i = 0; i < 4; ++i) {
    hitters.emplace_back([&] {
      while (!stop.load()) MULTISQLITE_TEST_POINT("test.point.concurrent");
    });
  }
  for (int round = 0; round < 200; ++round) {
    test_points::ScopedHandler handler("test.point.concurrent", [&] { ++calls; });
    std::this_thread::yield();
  }
  stop = true;
  for (std::thread& t : hitters) t.join();
  SUCCEED() << calls.load() << " handler calls";
}

// Destroying a handler waits for a call that is already running, so the
// handler cannot touch test state after its ScopedHandler is gone.
TEST(TestPointsTest, DestroyingAHandlerWaitsForRunningCalls) {
  if (!test_points::enabled()) GTEST_SKIP() << "built without test points";
  std::atomic<bool> inside{false};
  std::atomic<bool> finished{false};
  auto handler = std::make_unique<test_points::ScopedHandler>("test.point.slow", [&] {
    inside = true;
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
    finished = true;
  });
  std::thread hitter([] { MULTISQLITE_TEST_POINT("test.point.slow"); });
  while (!inside.load()) std::this_thread::yield();
  handler.reset();  // must wait for the running call
  EXPECT_TRUE(finished.load());
  hitter.join();
}

using TestPointsDeathTest = ::testing::Test;

TEST_F(TestPointsDeathTest, TwoHandlersForOnePointAbort) {
  EXPECT_DEATH(
      {
        test_points::ScopedHandler first("test.point.dup", [] {});
        test_points::ScopedHandler second("test.point.dup", [] {});
      },
      "test point already has a handler");
}

}  // namespace
}  // namespace multisqlite
