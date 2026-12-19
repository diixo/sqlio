// Snapshot registry (roadmap M2-2; ADR-0001 "Timestamps" and "Garbage
// collection", INV-03, INV-05).

#include "transaction/snapshot_registry.h"

#include <gtest/gtest.h>

#include <atomic>
#include <memory>
#include <optional>
#include <thread>
#include <utility>
#include <vector>

namespace sqlite_mt {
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

// Expiry (ADR-0001 "Long-running readers", roadmap M2-8): every
// registration of the expired snapshot leaves the horizon at once, and each
// handle stays valid until its owner releases it, later.
TEST(SnapshotRegistryTest, ExpiryRemovesEveryRegistrationOfTheSnapshot) {
  SnapshotRegistry registry;
  registry.publish(3);
  Snapshot a = registry.take();
  Result<Snapshot> b = registry.share(a);
  ASSERT_TRUE(b.ok());
  EXPECT_EQ(b.value().timestamp(), 3u);
  registry.publish(7);
  const Snapshot c = registry.take();
  EXPECT_EQ(registry.active_count(), 3u);
  ASSERT_EQ(registry.oldest(), std::optional<Timestamp>(3));

  EXPECT_EQ(registry.expire(3), 2u);
  EXPECT_TRUE(a.expired());
  EXPECT_TRUE(b.value().expired());
  EXPECT_FALSE(c.expired());
  EXPECT_TRUE(a.active());  // still the owner's handle
  EXPECT_EQ(registry.active_count(), 1u);
  EXPECT_EQ(registry.horizon(), 7u);
  EXPECT_EQ(registry.oldest(), std::optional<Timestamp>(7));

  a.release();  // releasing an expired registration changes nothing else
  b.value().release();
  EXPECT_EQ(registry.active_count(), 1u);
  EXPECT_EQ(registry.horizon(), 7u);
  EXPECT_EQ(registry.expire(3), 0u);  // already gone
}

TEST(SnapshotRegistryTest, AnExpiredSnapshotCannotBeShared) {
  SnapshotRegistry registry;
  registry.publish(1);
  Snapshot a = registry.take();
  registry.publish(2);
  ASSERT_EQ(registry.expire(1), 1u);
  const Result<Snapshot> shared = registry.share(a);
  ASSERT_FALSE(shared.ok());
  EXPECT_EQ(shared.status().code(), StatusCode::kSnapshotTooOld);
  Snapshot moved = std::move(a);
  EXPECT_TRUE(moved.expired());  // the flag travels with the handle
}

// Expiring a snapshot at visible_ts would free nothing (new snapshots need
// the same versions), so it is refused.
TEST(SnapshotRegistryTest, ASnapshotAtVisibleTsIsNotExpired) {
  SnapshotRegistry registry;
  registry.publish(4);
  const Snapshot a = registry.take();
  EXPECT_EQ(registry.expire(4), 0u);
  EXPECT_FALSE(a.expired());
  EXPECT_EQ(registry.active_count(), 1u);
}

TEST(SnapshotRegistryTest, OldestIsEmptyWithoutSnapshots) {
  SnapshotRegistry registry;
  EXPECT_EQ(registry.oldest(), std::nullopt);
  registry.publish(2);
  Snapshot a = registry.take();
  EXPECT_EQ(registry.oldest(), std::optional<Timestamp>(2));
  a.release();
  EXPECT_EQ(registry.oldest(), std::nullopt);
}

// A snapshot taken after an expiry gets a fresh registration (never the
// expired group), even if it were to have the same timestamp.
TEST(SnapshotRegistryTest, NewSnapshotsAreNotExpired) {
  SnapshotRegistry registry;
  registry.publish(1);
  Snapshot old_reader = registry.take();
  registry.publish(5);
  ASSERT_EQ(registry.expire(1), 1u);
  const Snapshot fresh = registry.take();
  EXPECT_FALSE(fresh.expired());
  const Result<Snapshot> shared = registry.share(fresh);
  ASSERT_TRUE(shared.ok());
  EXPECT_FALSE(shared.value().expired());
  EXPECT_EQ(registry.active_count(), 2u);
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

TEST_F(SnapshotRegistryDeathTest, RegistryMustOutliveExpiredSnapshotsToo) {
  EXPECT_DEATH(
      {
        auto registry = std::make_unique<SnapshotRegistry>();
        registry->publish(1);
        Snapshot snapshot = registry->take();
        registry->publish(2);
        (void)registry->expire(1);
        registry.reset();
      },
      "snapshot registry destroyed while snapshots are active");
}

TEST_F(SnapshotRegistryDeathTest, SharingNeedsAnActiveSnapshot) {
  EXPECT_DEATH(
      {
        SnapshotRegistry registry;
        const Snapshot none;
        (void)registry.share(none);
      },
      "sharing a snapshot that is not registered here");
}

}  // namespace
}  // namespace sqlite_mt
