// In-memory ordered table (roadmap M1-5; FR-TX-01 base, INV-06).

#include "storage/ordered_table.h"

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <string>
#include <thread>
#include <vector>

namespace sqlite_mt {
namespace {

using namespace std::string_literals;

std::vector<std::string> keys_of(const std::vector<OrderedTable::Row>& rows) {
  std::vector<std::string> keys;
  for (const auto& row : rows) keys.push_back(row.key);
  return keys;
}

// Collects a whole range through repeated batches.
std::vector<OrderedTable::Row> scan_all(const OrderedTable& table, KeyRange range,
                                        std::size_t batch_size) {
  std::vector<OrderedTable::Row> all;
  for (int guard = 0; guard < 100000; ++guard) {
    OrderedTable::ScanBatch batch = table.scan(range, batch_size);
    EXPECT_LE(batch.rows.size(), batch_size);
    all.insert(all.end(), batch.rows.begin(), batch.rows.end());
    if (!batch.more) return all;
    EXPECT_FALSE(batch.rows.empty());
    range = range.resume_after(batch.rows.back().key);
  }
  ADD_FAILURE() << "scan did not terminate";
  return all;
}

TEST(OrderedTableTest, PutGetEraseAndSize) {
  OrderedTable table;
  EXPECT_EQ(table.size(), 0u);
  EXPECT_FALSE(table.get("a").has_value());

  EXPECT_TRUE(table.put("a", "1"));   // inserted
  EXPECT_FALSE(table.put("a", "2"));  // replaced
  EXPECT_EQ(table.get("a").value(), "2");
  EXPECT_EQ(table.size(), 1u);

  EXPECT_TRUE(table.erase("a"));
  EXPECT_FALSE(table.erase("a"));
  EXPECT_FALSE(table.get("a").has_value());
  EXPECT_EQ(table.size(), 0u);
}

TEST(OrderedTableTest, KeysAndValuesAreArbitraryBytes) {
  OrderedTable table;
  const std::string key = "k\0ey"s;
  const std::string value = "\0\xff\x01"s;
  table.put(key, value);
  EXPECT_EQ(table.get(key).value(), value);
  EXPECT_FALSE(table.get("k").has_value());
  table.put("", "empty key");
  EXPECT_EQ(table.get("").value(), "empty key");
}

TEST(OrderedTableTest, OrderIsUnsignedBytewise) {
  OrderedTable table;
  table.put("\x80"s, "high");
  table.put("\x7f"s, "low");
  table.put("a\0"s, "a-nul");
  table.put("a", "a");
  table.put("ab", "ab");
  const auto rows = scan_all(table, KeyRange::all(), 10);
  EXPECT_EQ(keys_of(rows),
            (std::vector<std::string>{"a", "a\0"s, "ab", "\x7f"s, "\x80"s}));
}

class OrderedTableScanTest : public ::testing::Test {
 protected:
  void SetUp() override {
    for (char c = 'a'; c <= 'j'; ++c) table_.put(std::string(1, c), std::string(1, c));
  }
  OrderedTable table_;
};

TEST_F(OrderedTableScanTest, BoundsAreInclusiveStartAndExclusiveEnd) {
  EXPECT_EQ(keys_of(scan_all(table_, KeyRange::between("c", "f"), 100)),
            (std::vector<std::string>{"c", "d", "e"}));
  EXPECT_EQ(keys_of(scan_all(table_, KeyRange::from("h"), 100)),
            (std::vector<std::string>{"h", "i", "j"}));
  EXPECT_EQ(keys_of(scan_all(table_, KeyRange::before("c"), 100)),
            (std::vector<std::string>{"a", "b"}));
  EXPECT_TRUE(scan_all(table_, KeyRange::between("f", "f"), 100).empty());
  EXPECT_TRUE(scan_all(table_, KeyRange::between("x", "z"), 100).empty());
  EXPECT_TRUE(scan_all(table_, KeyRange::between("f", "c"), 100).empty());
  EXPECT_EQ(keys_of(scan_all(table_, KeyRange{"c", false, "h", true}, 2)),
            (std::vector<std::string>{"g", "f", "e", "d"}));
  EXPECT_TRUE(scan_all(table_, KeyRange{"j", false, "c", true}, 1).empty());
}

TEST_F(OrderedTableScanTest, BatchesCoverTheRangeExactlyOnce) {
  for (std::size_t batch : {std::size_t{1}, std::size_t{3}, std::size_t{10}, std::size_t{11}}) {
    EXPECT_EQ(keys_of(scan_all(table_, KeyRange::all(), batch)),
              (std::vector<std::string>{"a", "b", "c", "d", "e", "f", "g", "h", "i", "j"}))
        << "batch size " << batch;
  }
  const OrderedTable::ScanBatch first = table_.scan(KeyRange::all(), 4);
  EXPECT_EQ(first.rows.size(), 4u);
  EXPECT_TRUE(first.more);
  const OrderedTable::ScanBatch exact = table_.scan(KeyRange::all(), 10);
  EXPECT_EQ(exact.rows.size(), 10u);
  EXPECT_FALSE(exact.more);
}

TEST_F(OrderedTableScanTest, ResumeAfterSkipsTheLastKeyEvenIfRowsChange) {
  // Between batches the latch is released; rows may come and go. Resuming
  // after a key that has since been erased still continues correctly.
  OrderedTable::ScanBatch batch = table_.scan(KeyRange::all(), 3);  // a b c
  ASSERT_EQ(batch.rows.back().key, "c");
  table_.erase("c");
  table_.erase("d");
  table_.put("cc", "inserted");
  batch = table_.scan(KeyRange::all().resume_after("c"), 100);
  EXPECT_EQ(keys_of(batch.rows),
            (std::vector<std::string>{"cc", "e", "f", "g", "h", "i", "j"}));
}

TEST_F(OrderedTableScanTest, ReturnedRowsAreCopies) {
  OrderedTable::ScanBatch batch = table_.scan(KeyRange::all(), 2);
  table_.put("a", "changed");
  table_.erase("b");
  EXPECT_EQ(batch.rows[0].value, "a");
  EXPECT_EQ(batch.rows[1].key, "b");
}

using OrderedTableDeathTest = OrderedTableScanTest;

TEST_F(OrderedTableDeathTest, ZeroBatchSizeAborts) {
  EXPECT_DEATH((void)table_.scan(KeyRange::all(), 0), "batch size must be positive");
}

// Readers and one writer at the same time (roadmap M1-5). The writer keeps an
// invariant visible to readers: every value equals its key followed by "!"
// and a generation number. Run under TSan in CI to detect data races.
TEST(OrderedTableConcurrencyTest, ReadersAndOneWriter) {
  OrderedTable table;
  for (int i = 0; i < 200; ++i) table.put("k" + std::to_string(1000 + i), "k" + std::to_string(1000 + i) + "!0");

  std::atomic<bool> stop{false};
  std::atomic<int> violations{0};
  std::atomic<long> reads{0};
  std::vector<std::thread> readers;
  for (int r = 0; r < 4; ++r) {
    readers.emplace_back([&, r] {
      while (!stop.load()) {
        if (r % 2 == 0) {
          const auto v = table.get("k1050");
          if (v.has_value() && v->rfind("k1050!", 0) != 0) ++violations;
        } else {
          KeyRange range = KeyRange::all();
          std::string previous;
          bool first = true;
          for (;;) {
            OrderedTable::ScanBatch batch = table.scan(range, 16);
            for (const auto& row : batch.rows) {
              if (row.value.rfind(row.key + "!", 0) != 0) ++violations;
              if (!first && !(previous < row.key)) ++violations;  // strictly increasing
              previous = row.key;
              first = false;
            }
            if (!batch.more) break;
            range = range.resume_after(batch.rows.back().key);
          }
        }
        ++reads;
      }
    });
  }

  // The writer starts only once the readers are running, so the two really
  // overlap; reads that complete while it runs are the proof.
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
  while (reads.load() < 100 && std::chrono::steady_clock::now() < deadline) {
    std::this_thread::yield();
  }
  const long reads_before = reads.load();

  std::thread writer([&] {
    for (int generation = 1; generation <= 300; ++generation) {
      for (int i = 0; i < 200; i += 7) {
        const std::string key = "k" + std::to_string(1000 + i);
        if (generation % 3 == 0) {
          table.erase(key);
        } else {
          table.put(key, key + "!" + std::to_string(generation));
        }
      }
    }
  });
  writer.join();
  const long reads_after = reads.load();
  stop = true;
  for (std::thread& t : readers) t.join();

  EXPECT_EQ(violations.load(), 0);
  EXPECT_GE(reads_before, 100) << "readers did not start within 10 s";
  EXPECT_GT(reads_after, reads_before) << "no read completed while the writer ran";
}

}  // namespace
}  // namespace sqlite_mt
