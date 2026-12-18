// Version chains and snapshot reads (roadmap M2-2; FR-TX-03, FR-TX-07,
// INV-01, ADR-0001 "Execution").

#include "storage/versioned_table.h"

#include "core/latch.h"
#include "core/test_points.h"
#include "support/interleaving.h"

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

namespace multisqlite {
namespace {

using namespace std::chrono_literals;
using test_support::Interleaving;

StagedWrites puts(std::vector<std::pair<std::string, std::string>> rows) {
  StagedWrites writes;
  for (auto& row : rows) writes.put(row.first, row.second);
  return writes;
}

TEST(VersionedTableTest, EmptyTableHasNoVersions) {
  VersionedTable table;
  const Lookup lookup = table.get("k", 100);
  EXPECT_FALSE(lookup.found);
  EXPECT_EQ(lookup.cts, kNoTimestamp);
  const VersionInfo newest = table.newest_accepted("k");
  EXPECT_EQ(newest.state, VersionState::kAbsent);
  EXPECT_EQ(newest.cts, kNoTimestamp);
}

TEST(VersionedTableTest, SnapshotSeesTheNewestVersionAtOrBeforeIt) {
  VersionedTable table;
  table.install(puts({{"k", "v1"}}), 5);
  table.install(puts({{"k", "v2"}}), 9);

  EXPECT_FALSE(table.get("k", 4).found);
  EXPECT_EQ(table.get("k", 4).cts, kNoTimestamp);

  for (Timestamp s : {5u, 6u, 8u}) {
    const Lookup lookup = table.get("k", s);
    ASSERT_TRUE(lookup.found) << s;
    EXPECT_EQ(lookup.value, "v1") << s;
    EXPECT_EQ(lookup.cts, 5u) << s;
  }
  for (Timestamp s : {9u, 100u}) {
    const Lookup lookup = table.get("k", s);
    ASSERT_TRUE(lookup.found) << s;
    EXPECT_EQ(lookup.value, "v2") << s;
    EXPECT_EQ(lookup.cts, 9u) << s;
  }
  EXPECT_EQ(table.version_count("k"), 2u);
}

TEST(VersionedTableTest, TombstonesHideOlderVersionsFromLaterSnapshots) {
  VersionedTable table;
  table.install(puts({{"k", "v1"}}), 3);
  StagedWrites erase;
  erase.erase("k");
  table.install(erase, 6);

  EXPECT_EQ(table.get("k", 5).value, "v1");
  const Lookup deleted = table.get("k", 6);
  EXPECT_FALSE(deleted.found);
  EXPECT_EQ(deleted.cts, 6u);  // the tombstone's timestamp, for the read set
  EXPECT_EQ(table.newest_accepted("k").state, VersionState::kTombstone);
  EXPECT_EQ(table.newest_accepted("k").cts, 6u);

  table.install(puts({{"k", "v3"}}), 8);  // the key comes back
  EXPECT_FALSE(table.get("k", 7).found);
  EXPECT_EQ(table.get("k", 8).value, "v3");
  EXPECT_EQ(table.newest_accepted("k").state, VersionState::kLive);
}

TEST(VersionedTableTest, NewestAcceptedIgnoresSnapshots) {
  VersionedTable table;
  table.install(puts({{"k", "v1"}}), 2);
  table.install(puts({{"k", "v2"}}), 7);  // accepted, maybe not visible yet
  const VersionInfo newest = table.newest_accepted("k");
  EXPECT_EQ(newest.state, VersionState::kLive);
  EXPECT_EQ(newest.cts, 7u);
}

// Read-your-own-writes (FR-TX-07): staged writes of a transaction are seen
// before the committed versions, including staged deletes.
TEST(VersionedTableTest, StagedWritesAreReadBeforeCommittedVersions) {
  VersionedTable table;
  table.install(puts({{"a", "a1"}, {"b", "b1"}, {"c", "c1"}}), 4);

  StagedWrites own;
  own.put("b", "b-mine");
  own.erase("c");
  own.put("d", "d-new");

  EXPECT_EQ(table.get("a", 4, own).value, "a1");      // untouched: committed version
  EXPECT_EQ(table.get("b", 4, own).value, "b-mine");  // own update
  EXPECT_FALSE(table.get("c", 4, own).found);          // own delete
  EXPECT_EQ(table.get("d", 4, own).value, "d-new");   // own insert
  EXPECT_EQ(table.get("b", 4).value, "b1");            // others still see b1
  EXPECT_FALSE(table.get("d", 4).found);
}

TEST(StagedWritesTest, LaterWritesToTheSameKeyReplaceEarlierOnes) {
  StagedWrites writes;
  writes.put("k", "1");
  writes.erase("k");
  writes.put("k", "2");
  ASSERT_NE(writes.find("k"), nullptr);
  EXPECT_EQ(writes.find("k")->value(), "2");
  EXPECT_EQ(writes.size(), 1u);
  writes.erase("k");
  ASSERT_NE(writes.find("k"), nullptr);
  EXPECT_FALSE(writes.find("k")->has_value());
  EXPECT_EQ(writes.find("other"), nullptr);
}

TEST(VersionedTableTest, ScanReturnsRowsVisibleAtTheSnapshotWithTheirTimestamps) {
  VersionedTable table;
  table.install(puts({{"a", "a1"}, {"b", "b1"}, {"c", "c1"}, {"d", "d1"}}), 2);
  table.install(puts({{"b", "b2"}}), 5);
  StagedWrites erase_c;
  erase_c.erase("c");
  table.install(erase_c, 6);
  table.install(puts({{"e", "e1"}}), 9);  // after the snapshot below

  std::vector<VersionedTable::Row> rows;
  KeyRange range = KeyRange::all();
  for (;;) {
    const VersionedTable::ScanBatch batch = table.scan(range, 7, 2);
    EXPECT_LE(batch.rows.size(), 2u);
    rows.insert(rows.end(), batch.rows.begin(), batch.rows.end());
    if (!batch.more) break;
    range = range.resume_after(batch.rows.back().key);
  }
  ASSERT_EQ(rows.size(), 3u);  // a, b (version 5), d; c deleted, e in the future
  EXPECT_EQ(rows[0].key, "a");
  EXPECT_EQ(rows[0].cts, 2u);
  EXPECT_EQ(rows[1].key, "b");
  EXPECT_EQ(rows[1].value, "b2");
  EXPECT_EQ(rows[1].cts, 5u);
  EXPECT_EQ(rows[2].key, "d");
}

TEST(VersionedTableTest, ScanBoundsAreInclusiveStartExclusiveEnd) {
  VersionedTable table;
  table.install(puts({{"a", "1"}, {"b", "2"}, {"c", "3"}, {"d", "4"}}), 1);
  const auto batch = table.scan(KeyRange::between("b", "d"), 1, 10);
  ASSERT_EQ(batch.rows.size(), 2u);
  EXPECT_EQ(batch.rows[0].key, "b");
  EXPECT_EQ(batch.rows[1].key, "c");
  EXPECT_FALSE(batch.more);
}

using VersionedTableDeathTest = ::testing::Test;

TEST_F(VersionedTableDeathTest, CommitTimestampsMustIncreasePerKey) {
  EXPECT_DEATH(
      {
        VersionedTable table;
        table.install(puts({{"k", "v"}}), 9);
        table.install(puts({{"k", "w"}}), 9);
      },
      "commit timestamps must increase");
}

TEST_F(VersionedTableDeathTest, InstallNeedsARealTimestamp) {
  EXPECT_DEATH(
      {
        VersionedTable table;
        table.install(puts({{"k", "v"}}), kNoTimestamp);
      },
      "install needs a commit timestamp");
}

// A committer parked at a test sync point before installing: readers keep
// working and see the old state; once released, the install completes.
// Shows the sync point and the async harness working together (M2-1b).
TEST(VersionedTableTest, ACommitterCanBeParkedAtTheInstallTestPoint) {
  VersionedTable table;
  table.install(puts({{"k", "old"}}), 1);

  std::atomic<bool> release{false};
  std::atomic<bool> parked{false};
  test_points::ScopedHandler park("storage.versioned_table.install.before_latch", [&] {
    parked = true;
    while (!release.load()) std::this_thread::yield();
  });

  Interleaving schedule;
  const auto committer = schedule.actor("committer");
  const auto reader = schedule.actor("reader");
  const auto commit = schedule.step_async(committer, "install k=new at 2", [&] {
    table.install(puts({{"k", "new"}}), 2);
  });
  schedule.step(reader, "reader sees the old version", [&] {
    // Wait by deadline, not by iteration count: sleep_for(1ms) can take
    // ~15 ms on Windows.
    const auto deadline = std::chrono::steady_clock::now() + 2s;
    while (!parked.load() && std::chrono::steady_clock::now() < deadline) {
      std::this_thread::sleep_for(1ms);
    }
    if (!parked.load()) throw std::runtime_error("committer never reached the test point");
    if (table.newest_accepted("k").cts != 1u) throw std::runtime_error("install ran early");
    if (table.get("k", 5).value != "old") throw std::runtime_error("reader saw the new version");
  });
  schedule.expect_pending(commit, "committer is parked");
  schedule.step(reader, "release the committer", [&] { release = true; });
  schedule.await_async(commit, "install completes");
  ASSERT_EQ(schedule.run(5s), "");
  EXPECT_EQ(table.get("k", 5).value, "new");
}

}  // namespace
}  // namespace multisqlite
