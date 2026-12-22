// One Database per file per process (architecture §6; roadmap M4-10): the
// connections of the C ABI to one file, through any path to it, share one
// engine, so their transactions run concurrently instead of locking each
// other out. The engine closes with its last connection.

#include "api/database_registry.h"

#include "api/session.h"
#include "support/sqlite_oracle.h"
#include "transaction/database.h"
#include "vfs/os_vfs.h"

#include <gtest/gtest.h>

#include <atomic>
#include <fstream>
#include <memory>
#include <string>
#include <thread>
#include <vector>

namespace sqlite_mt {
namespace api {
namespace {

using test_support::TempDir;

Status run(Database& db, const char* sql) {
  Session session(db);
  Result<std::unique_ptr<Statement>> prepared = session.prepare(sql);
  if (!prepared.ok()) return prepared.status();
  const Result<bool> stepped = prepared.value()->step();
  return stepped.ok() ? Status::Ok() : stepped.status();
}

// Rows of t, counted by stepping (no aggregates in M4).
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

SharedOpenOptions writable() {
  SharedOpenOptions options;
  options.create = true;
  return options;
}

SharedOpenOptions read_only() {
  SharedOpenOptions options;
  options.read_only = true;
  return options;
}

TEST(DatabaseRegistryTest, TwoOpensOfAFileShareOneDatabase) {
  TempDir dir;
  OsVfs vfs;
  DatabaseRegistry registry(vfs);
  const std::string path = dir.file("a.db");
  {
    Result<std::shared_ptr<Database>> first = registry.open(path, writable());
    ASSERT_TRUE(first.ok()) << first.status().to_string();
    Result<std::shared_ptr<Database>> second = registry.open(path, writable());
    ASSERT_TRUE(second.ok()) << second.status().to_string();
    EXPECT_EQ(first.value().get(), second.value().get());
    EXPECT_EQ(registry.open_count(), 1u);
    ASSERT_TRUE(run(*first.value(), "CREATE TABLE t(a)").ok());
    ASSERT_TRUE(run(*first.value(), "INSERT INTO t VALUES (1)").ok());
    EXPECT_EQ(count_rows(*second.value()), 1);
  }
  EXPECT_EQ(registry.open_count(), 0u) << "closed with its last connection";
  // Closed as SQLite closes a WAL database: SQLite reads what was written.
  test_support::OracleDb oracle(path);
  EXPECT_EQ(oracle.query("SELECT count(*) FROM t"), (std::vector<std::vector<std::string>>{{"1"}}));
}

// Keyed by the file's identity, not by the path (spec §5.2).
TEST(DatabaseRegistryTest, AnotherPathToTheSameFileSharesTheDatabase) {
  TempDir dir;
  OsVfs vfs;
  DatabaseRegistry registry(vfs);
  Result<std::shared_ptr<Database>> plain = registry.open(dir.file("a.db"), writable());
  ASSERT_TRUE(plain.ok()) << plain.status().to_string();
  const std::string alias = (dir.path() / "." / "a.db").string();
  Result<std::shared_ptr<Database>> other = registry.open(alias, writable());
  ASSERT_TRUE(other.ok()) << other.status().to_string();
  EXPECT_EQ(plain.value().get(), other.value().get());
  Result<std::shared_ptr<Database>> different = registry.open(dir.file("b.db"), writable());
  ASSERT_TRUE(different.ok()) << different.status().to_string();
  EXPECT_NE(plain.value().get(), different.value().get());
  EXPECT_EQ(registry.open_count(), 2u);
}

// A read-only open shares a database open for writing; a database open
// read-only cannot be shared for writing until its connections close.
TEST(DatabaseRegistryTest, ReadOnlyOpensShareButDoNotUpgrade) {
  TempDir dir;
  OsVfs vfs;
  DatabaseRegistry registry(vfs);
  const std::string path = dir.file("a.db");
  {
    test_support::OracleDb oracle(path);
    oracle.exec("CREATE TABLE t(a); INSERT INTO t VALUES (1);");
  }
  {
    Result<std::shared_ptr<Database>> rw = registry.open(path, writable());
    ASSERT_TRUE(rw.ok()) << rw.status().to_string();
    Result<std::shared_ptr<Database>> ro = registry.open(path, read_only());
    ASSERT_TRUE(ro.ok()) << ro.status().to_string();
    EXPECT_EQ(rw.value().get(), ro.value().get());
    EXPECT_TRUE(ro.value()->writable().ok()) << "the engine was opened for writing";
  }
  Result<std::shared_ptr<Database>> ro = registry.open(path, read_only());
  ASSERT_TRUE(ro.ok()) << ro.status().to_string();
  EXPECT_FALSE(ro.value()->writable().ok());
  EXPECT_EQ(count_rows(*ro.value()), 1);
  const Result<std::shared_ptr<Database>> refused = registry.open(path, writable());
  ASSERT_FALSE(refused.ok());
  EXPECT_EQ(refused.status().code(), StatusCode::kBusyTimeout);
  ro.value().reset();
  const Result<std::shared_ptr<Database>> now = registry.open(path, writable());
  ASSERT_TRUE(now.ok()) << now.status().to_string();
  EXPECT_TRUE(now.value()->writable().ok());
}

TEST(DatabaseRegistryTest, FailedOpensLeaveNothingBehind) {
  TempDir dir;
  OsVfs vfs;
  DatabaseRegistry registry(vfs);
  SharedOpenOptions no_create;
  const Result<std::shared_ptr<Database>> missing = registry.open(dir.file("missing.db"), no_create);
  ASSERT_FALSE(missing.ok());
  EXPECT_EQ(missing.status().code(), StatusCode::kNotFound);
  const std::string junk = dir.file("junk.db");
  {
    std::ofstream out(junk, std::ios::binary);
    out << std::string(4096, 'x');
  }
  const Result<std::shared_ptr<Database>> not_a_database = registry.open(junk, writable());
  ASSERT_FALSE(not_a_database.ok());
  EXPECT_EQ(registry.open_count(), 0u);
  EXPECT_TRUE(registry.open(dir.file("fresh.db"), writable()).ok());
}

// Threads opening and closing one file at once always get the one engine
// that is open, never a second one (which would find the file locked).
TEST(DatabaseRegistryTest, ConcurrentOpensAndClosesShareOneEngine) {
  TempDir dir;
  OsVfs vfs;
  DatabaseRegistry registry(vfs);
  const std::string path = dir.file("a.db");
  {
    Result<std::shared_ptr<Database>> setup = registry.open(path, writable());
    ASSERT_TRUE(setup.ok()) << setup.status().to_string();
    ASSERT_TRUE(run(*setup.value(), "CREATE TABLE t(a)").ok());
  }
  constexpr int kThreads = 4;
  constexpr int kRounds = 25;
  std::atomic<int> failures{0};
  std::vector<std::thread> threads;
  for (int i = 0; i < kThreads; ++i) {
    threads.emplace_back([&] {
      for (int r = 0; r < kRounds; ++r) {
        Result<std::shared_ptr<Database>> db = registry.open(path, writable());
        if (!db.ok() || !run(*db.value(), "INSERT INTO t VALUES (1)").ok()) failures.fetch_add(1);
      }
    });
  }
  for (std::thread& t : threads) t.join();
  EXPECT_EQ(failures.load(), 0);
  EXPECT_EQ(registry.open_count(), 0u);
  Result<std::shared_ptr<Database>> check = registry.open(path, writable());
  ASSERT_TRUE(check.ok()) << check.status().to_string();
  EXPECT_EQ(count_rows(*check.value()), kThreads * kRounds);
}

}  // namespace
}  // namespace api
}  // namespace sqlite_mt
