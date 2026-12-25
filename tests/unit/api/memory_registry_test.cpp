// Named shared in-memory databases (roadmap M6-2c): the opens of one name
// share one engine, those of other names do not, and the database is gone
// with its last user. Concurrent opens and closes of one name agree on one
// engine at a time.

#include "api/memory_registry.h"

#include "api/session.h"
#include "transaction/database.h"

#include <gtest/gtest.h>

#include <atomic>
#include <cstdint>
#include <memory>
#include <string>
#include <thread>
#include <vector>

namespace sqlio {
namespace api {
namespace {

Status run(Database& db, const char* sql) {
  Session session(db);
  Result<std::unique_ptr<Statement>> prepared = session.prepare(sql);
  if (!prepared.ok()) return prepared.status();
  const Result<bool> stepped = prepared.value()->step();
  return stepped.ok() ? Status::Ok() : stepped.status();
}

// Rows of t, or -1 when there is no such table.
std::int64_t count_rows(Database& db) {
  Session session(db);
  Result<std::unique_ptr<Statement>> select = session.prepare("SELECT a FROM t");
  if (!select.ok()) return -1;
  std::int64_t rows = 0;
  for (;;) {
    const Result<bool> row = select.value()->step();
    if (!row.ok()) return -1;
    if (!row.value()) return rows;
    ++rows;
  }
}

TEST(MemoryRegistryTest, OneNameSharesOneDatabaseUntilItsLastUserGoes) {
  MemoryRegistry registry;
  Result<std::shared_ptr<Database>> a = registry.open("db");
  Result<std::shared_ptr<Database>> b = registry.open("db");
  Result<std::shared_ptr<Database>> other = registry.open("DB");  // names compare exactly
  ASSERT_TRUE(a.ok() && b.ok() && other.ok());
  EXPECT_EQ(a.value().get(), b.value().get());
  EXPECT_NE(a.value().get(), other.value().get());
  EXPECT_EQ(registry.open_count(), 2u);

  ASSERT_TRUE(run(*a.value(), "CREATE TABLE t(a)").ok());
  ASSERT_TRUE(run(*a.value(), "INSERT INTO t VALUES (1)").ok());
  EXPECT_EQ(count_rows(*b.value()), 1);
  EXPECT_EQ(count_rows(*other.value()), -1);

  a.value().reset();
  EXPECT_EQ(count_rows(*b.value()), 1) << "one user left keeps it";
  b.value().reset();
  other.value().reset();
  EXPECT_EQ(registry.open_count(), 0u);

  Result<std::shared_ptr<Database>> again = registry.open("db");
  ASSERT_TRUE(again.ok());
  EXPECT_EQ(count_rows(*again.value()), -1) << "a new, empty database";
}

TEST(MemoryRegistryTest, ConcurrentOpensAndClosesAgreeOnOneDatabaseAtATime) {
  MemoryRegistry registry;
  {
    Result<std::shared_ptr<Database>> keeper = registry.open("kept");
    ASSERT_TRUE(keeper.ok());
    ASSERT_TRUE(run(*keeper.value(), "CREATE TABLE t(a)").ok());
    std::atomic<int> failures{0};
    std::vector<std::thread> threads;
    for (int t = 0; t < 8; ++t) {
      threads.emplace_back([&registry, &failures] {
        for (int i = 0; i < 50; ++i) {
          // The kept name always finds the table; a churned one is made and
          // destroyed over and over, by every thread at once.
          Result<std::shared_ptr<Database>> kept = registry.open("kept");
          Result<std::shared_ptr<Database>> churned = registry.open("churned");
          if (!kept.ok() || kept.value() == nullptr || count_rows(*kept.value()) < 0) ++failures;
          if (!churned.ok() || churned.value() == nullptr || !run(*churned.value(), "SELECT 1").ok()) ++failures;
          if (kept.ok() && kept.value() != nullptr && !run(*kept.value(), "INSERT INTO t VALUES (1)").ok()) ++failures;
        }
      });
    }
    for (std::thread& thread : threads) thread.join();
    EXPECT_EQ(failures.load(), 0);
    EXPECT_EQ(count_rows(*keeper.value()), 8 * 50);
  }
  EXPECT_EQ(registry.open_count(), 0u);
}

}  // namespace
}  // namespace api
}  // namespace sqlio
