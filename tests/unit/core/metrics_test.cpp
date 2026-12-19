// Engine counters (roadmap M2-11, NFR-OBS-01).

#include "core/metrics.h"

#include <gtest/gtest.h>

#include <set>
#include <string>
#include <thread>
#include <vector>

namespace sqlite_mt {
namespace {

TEST(MetricsTest, StartAtZeroAndCount) {
  Metrics metrics;
  for (std::size_t i = 0; i < kCounterCount; ++i) {
    EXPECT_EQ(metrics.get(static_cast<Counter>(i)), 0u);
  }
  metrics.add(Counter::kConflicts);
  metrics.add(Counter::kConflicts, 4);
  metrics.add(Counter::kGcRuns);
  EXPECT_EQ(metrics.get(Counter::kConflicts), 5u);
  EXPECT_EQ(metrics.get(Counter::kGcRuns), 1u);
  const MetricsSnapshot snapshot = metrics.snapshot();
  EXPECT_EQ(snapshot[static_cast<std::size_t>(Counter::kConflicts)], 5u);
  EXPECT_EQ(snapshot[static_cast<std::size_t>(Counter::kGcRuns)], 1u);
  EXPECT_EQ(snapshot[static_cast<std::size_t>(Counter::kRollbacks)], 0u);
}

TEST(MetricsTest, EveryCounterHasADistinctName) {
  std::set<std::string> names;
  for (std::size_t i = 0; i < kCounterCount; ++i) {
    const std::string name = counter_name(static_cast<Counter>(i));
    EXPECT_NE(name, "unknown") << i;
    EXPECT_TRUE(names.insert(name).second) << name;
  }
  EXPECT_STREQ(counter_name(Counter::kReadWriteCommits), "read_write_commits");
  EXPECT_STREQ(counter_name(Counter::kCount), "unknown");
}

// No increment is lost when threads count at the same time (TSan in CI).
TEST(MetricsTest, ConcurrentAddsAreExact) {
  Metrics metrics;
  std::vector<std::thread> threads;
  for (int t = 0; t < 4; ++t) {
    threads.emplace_back([&] {
      for (int i = 0; i < 10000; ++i) metrics.add(Counter::kTransactionsBegun);
    });
  }
  for (std::thread& thread : threads) thread.join();
  EXPECT_EQ(metrics.get(Counter::kTransactionsBegun), 40000u);
}

}  // namespace
}  // namespace sqlite_mt
