// Test sync points (roadmap M2-2): named places in the engine where a test
// can run code, for example to park a thread inside an engine call.

#include "core/test_points.h"

#include <gtest/gtest.h>

#include <atomic>
#include <string>
#include <thread>
#include <vector>

namespace multisqlite {
namespace {

TEST(TestPointsTest, EnabledInTestBuilds) { EXPECT_TRUE(test_points::enabled()); }

TEST(TestPointsTest, HitWithoutHandlerDoesNothing) {
  MULTISQLITE_TEST_POINT("test.nothing.registered");
  SUCCEED();
}

TEST(TestPointsTest, ScopedHandlerRunsOnlyForItsNameAndOnlyWhileAlive) {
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
