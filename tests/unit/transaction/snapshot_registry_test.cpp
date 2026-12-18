// Snapshot registry (roadmap M2-2; ADR-0001 "Timestamps" and "Garbage
// collection", INV-03, INV-05).

#include "transaction/snapshot_registry.h"

#include <gtest/gtest.h>

#include <atomic>
#include <memory>
#include <thread>
#include <utility>
#include <vector>

namespace multisqlite {
namespace {

TEST(SnapshotRegistryTest, StartsAtZero) {
  SnapshotRegistry registry;
  EXPECT_EQ(registry.visible_ts(), 0u);
  EXPECT_EQ(registry.horizon(), 0u);
  const Snapshot snapshot = registry.take();
  EXPECT_EQ(snapshot.timestamp(), 0u);
  EXPECT_EQ(registry.active_count(), 1u);
}

TEST(SnapshotRegistryTest, TakeReturnsTheVisibleTimestamp) {
  SnapshotRegistry registry;
  registry.publish(5);
  EXPECT_EQ(registry.visible_ts(), 5u);
  const Snapshot snapshot = registry.take();
  EXPECT_EQ(snapshot.timestamp(), 5u);
}

// The horizon protects every registered snapshot and also visible_ts, so
// versions that new snapshots will need survive (ADR-0001).
TEST(SnapshotRegistryTest, HorizonIsTheMinimumOfActiveSnapshotsAndVisibleTs) {
  SnapshotRegistry registry;
  registry.publish(3);
  {
    const Snapshot old_reader = registry.take();  // 3
    registry.publish(10);
    const Snapshot new_reader = registry.take();  // 10
    EXPECT_EQ(registry.horizon(), 3u);
  }
  EXPECT_EQ(registry.active_count(), 0u);
  EXPECT_EQ(registry.horizon(), 10u);  // nothing active: visible_ts
}

TEST(SnapshotRegistryTest, SnapshotsWithTheSameTimestampAreCountedSeparately) {
  SnapshotRegistry registry;
  registry.publish(4);
  Snapshot a = registry.take();
  {
    const Snapshot b = registry.take();
    EXPECT_EQ(registry.active_count(), 2u);
  }
  registry.publish(9);
  EXPECT_EQ(registry.horizon(), 4u);  // `a` still holds 4
  a.release();
  EXPECT_EQ(registry.horizon(), 9u);
  a.release();  // releasing twice is harmless
  EXPECT_EQ(registry.active_count(), 0u);
}

TEST(SnapshotRegistryTest, SnapshotsCanBeMoved) {
  SnapshotRegistry registry;
  registry.publish(2);
  Snapshot a = registry.take();
  Snapshot b = std::move(a);
  EXPECT_EQ(registry.active_count(), 1u);
  EXPECT_EQ(b.timestamp(), 2u);
  b = Snapshot();  // releases
  EXPECT_EQ(registry.active_count(), 0u);
}

// While a snapshot is held, no horizon computed by anyone can exceed it
// (INV-05 relies on this). Takers, a publisher and a "GC" reading the
// horizon run concurrently; TSan checks the synchronisation in CI.
TEST(SnapshotRegistryTest, HorizonNeverExceedsAHeldSnapshot) {
  SnapshotRegistry registry;
  std::atomic<bool> stop{false};
  std::atomic<int> violations{0};
  std::vector<std::thread> threads;
  for (int t = 0; t < 4; ++t) {
    threads.emplace_back([&] {
      while (!stop.load()) {
        const Snapshot snapshot = registry.take();
        for (int i = 0; i < 10; ++i) {
          if (registry.horizon() > snapshot.timestamp()) ++violations;
        }
      }
    });
  }
  std::thread publisher([&] {
    for (Timestamp ts = 1; ts <= 5000; ++ts) registry.publish(ts);
  });
  publisher.join();
  stop = true;
  for (std::thread& t : threads) t.join();
  EXPECT_EQ(violations.load(), 0);
  EXPECT_EQ(registry.visible_ts(), 5000u);
  EXPECT_EQ(registry.active_count(), 0u);
}

using SnapshotRegistryDeathTest = ::testing::Test;

TEST_F(SnapshotRegistryDeathTest, VisibleTsOnlyIncreases) {
  EXPECT_DEATH(
      {
        SnapshotRegistry registry;
        registry.publish(5);
        registry.publish(5);
      },
      "visible_ts must increase");
}

TEST_F(SnapshotRegistryDeathTest, RegistryMustOutliveItsSnapshots) {
  EXPECT_DEATH(
      {
        auto registry = std::make_unique<SnapshotRegistry>();
        Snapshot snapshot = registry->take();
        registry.reset();
      },
      "snapshot registry destroyed while snapshots are active");
}

}  // namespace
}  // namespace multisqlite
