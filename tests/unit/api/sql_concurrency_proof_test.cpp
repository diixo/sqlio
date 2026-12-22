// Concurrency proof at the SQL level (roadmap M4-12, FR-TX-02, spec §8.3):
// the M2-6 proof (transaction/concurrency_proof_test.cpp) with one SQL
// connection per thread.
//
// Each connection runs BEGIN; SELECT its own row; INSERT a row of its own;
// UPDATE its row; COMMIT. Its interval runs from the engine's test point
// after its UPDATE has been staged (the INSERT stages without that test
// point; a SQLite-style writer lock would be held since the INSERT, so it
// would block the others before their UPDATE) to the test point after its
// commit has finished.
// At the staged point each waits until all N connections have staged a
// write: an engine (or an SQL layer above it) that serialized writers
// could never get there, and the barrier times out after 10 s, failing the
// test. The test then checks from the engine's own events that all N
// intervals contain a common moment, that every COMMIT succeeded and that
// every row holds what its connection wrote.

#include "api/session.h"
#include "core/test_points.h"
#include "support/proof_barrier.h"
#include "transaction/database.h"
#include "vfs/memory_vfs.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <memory>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

namespace sqlite_mt {
namespace {

using namespace std::chrono_literals;
using test_support::Barrier;

thread_local int t_connection = -1;

// Runs `sql` to its end; the first result column of the last row, as text.
Status run(api::Session& session, const std::string& sql, std::string* value = nullptr) {
  Result<std::unique_ptr<api::Statement>> prepared = session.prepare(sql);
  if (!prepared.ok()) return prepared.status();
  for (;;) {
    const Result<bool> row = prepared.value()->step();
    if (!row.ok()) return row.status();
    if (!row.value()) return Status::Ok();
    if (value != nullptr) {
      const sqlite_format::Value v = prepared.value()->column(0);
      *value = v.type == sqlite_format::Value::Type::kInteger ? std::to_string(v.integer) : "?";
    }
  }
}

class SqlDisjointWritersTest : public ::testing::TestWithParam<int> {};

TEST_P(SqlDisjointWritersTest, ConnectionsOverlapInsideTheEngineAndAllCommit) {
  if (!test_points::enabled()) GTEST_SKIP() << "built without test points";
  const int n = GetParam();
  MemoryVfs vfs;
  StorageOptions create;
  create.create = true;
  Result<std::unique_ptr<Database>> opened = Database::open(vfs, "proof.db", create);
  ASSERT_TRUE(opened.ok()) << opened.status().to_string();
  Database& db = *opened.value();
  {
    api::Session setup(db);
    ASSERT_TRUE(run(setup, "CREATE TABLE t(id INTEGER PRIMARY KEY, v INT)").ok());
    for (int i = 1; i <= n; ++i) {
      ASSERT_TRUE(run(setup, "INSERT INTO t VALUES(" + std::to_string(i) + ", 0)").ok());
    }
  }

  struct Interval {
    std::uint64_t start = 0;
    std::uint64_t end = 0;
  };
  std::atomic<std::uint64_t> sequence{0};
  std::vector<Interval> intervals(static_cast<std::size_t>(n));
  Barrier staged(n, 10s);
  test_points::ScopedHandler on_staged("transaction.transaction.put.staged", [&] {
    if (t_connection < 0) return;
    Interval& interval = intervals[static_cast<std::size_t>(t_connection)];
    if (interval.start == 0) interval.start = ++sequence;
    staged.arrive(t_connection);
  });
  test_points::ScopedHandler on_finished("transaction.transaction_manager.commit.finished", [&] {
    if (t_connection < 0) return;
    intervals[static_cast<std::size_t>(t_connection)].end = ++sequence;
  });

  std::vector<std::string> failures(static_cast<std::size_t>(n));
  std::vector<std::string> read(static_cast<std::size_t>(n));
  std::vector<std::thread> threads;
  for (int c = 0; c < n; ++c) {
    threads.emplace_back([&, c] {
      api::Session session(db);
      const std::string id = std::to_string(c + 1);
      const auto index = static_cast<std::size_t>(c);
      const auto step = [&](const std::string& sql, std::string* value = nullptr) {
        const Status s = run(session, sql, value);
        if (!s.ok() && failures[index].empty()) failures[index] = sql + ": " + s.to_string();
        return s.ok();
      };
      bool ok = step("BEGIN") && step("SELECT v FROM t WHERE id = " + id, &read[index]);
      t_connection = c;  // the engine's events from here on are this connection's
      ok = ok && step("INSERT INTO t VALUES(" + std::to_string(100 + c) + ", -1)") &&
           step("UPDATE t SET v = v + " + id + " WHERE id = " + id) && step("COMMIT");
      t_connection = -1;
      if (!ok) staged.give_up();  // the others need not wait for the timeout
    });
  }
  for (std::thread& t : threads) t.join();

  for (int c = 0; c < n; ++c) {
    const auto index = static_cast<std::size_t>(c);
    EXPECT_TRUE(failures[index].empty()) << "connection " << c << ": " << failures[index];
    EXPECT_EQ(read[index], "0") << "connection " << c;
  }
  ASSERT_TRUE(staged.all_arrived()) << "not every connection reached the staged-write point";
  ASSERT_FALSE(staged.timed_out()) << "not all " << n << " connections were inside the engine at once";
  std::uint64_t latest_start = 0;
  std::uint64_t earliest_end = UINT64_MAX;
  for (int c = 0; c < n; ++c) {
    const Interval& interval = intervals[static_cast<std::size_t>(c)];
    ASSERT_NE(interval.start, 0u) << "connection " << c << ": no staged-write event";
    ASSERT_NE(interval.end, 0u) << "connection " << c << ": no commit event";
    latest_start = std::max(latest_start, interval.start);
    earliest_end = std::min(earliest_end, interval.end);
  }
  EXPECT_LT(latest_start, earliest_end) << "the intervals do not all overlap";

  api::Session reader(db);
  for (int c = 0; c < n; ++c) {
    std::string v;
    ASSERT_TRUE(run(reader, "SELECT v FROM t WHERE id = " + std::to_string(c + 1), &v).ok());
    EXPECT_EQ(v, std::to_string(c + 1)) << "connection " << c;
    ASSERT_TRUE(run(reader, "SELECT v FROM t WHERE id = " + std::to_string(100 + c), &v).ok());
    EXPECT_EQ(v, "-1") << "connection " << c;
  }
}

INSTANTIATE_TEST_SUITE_P(Connections, SqlDisjointWritersTest, ::testing::Values(2, 4, 8));

}  // namespace
}  // namespace sqlite_mt
