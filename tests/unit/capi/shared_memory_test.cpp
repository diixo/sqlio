// Named shared in-memory databases through the C ABI, against SQLite 3.55.0
// (roadmap M6-2c; ADR-0012): the same opens and statements on both give the
// same rows and result codes. Every connection of the process opening
// `file:<name>?mode=memory&cache=shared` (or `file::memory:?cache=shared`)
// shares one database, gone with the last of them; an empty name, a name
// without cache=shared and cache=private give private ones.

#include "sqlio/sqlio.h"

#include <sqlite3.h>

#include <gtest/gtest.h>

#include <atomic>
#include <map>
#include <string>
#include <thread>
#include <vector>

namespace {

constexpr int kFlags = SQLIO_OPEN_READWRITE | SQLIO_OPEN_CREATE | SQLIO_OPEN_URI;
static_assert(kFlags == (SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE | SQLITE_OPEN_URI), "same flags");

// One engine's side: numbered connections, and each statement's rows (or
// its result code) as text.
class Sqlite {
 public:
  ~Sqlite() {
    for (auto& [i, db] : dbs_) sqlite3_close(db);
  }
  std::string open(int i, const char* uri) {
    sqlite3* db = nullptr;
    const int rc = sqlite3_open_v2(uri, &db, kFlags, nullptr);
    dbs_[i] = db;
    return "open " + std::to_string(rc);
  }
  std::string close(int i) {
    const int rc = sqlite3_close(dbs_[i]);
    dbs_.erase(i);
    return "close " + std::to_string(rc);
  }
  std::string run(int i, const char* sql) {
    sqlite3_stmt* s = nullptr;
    int rc = sqlite3_prepare_v2(dbs_[i], sql, -1, &s, nullptr);
    if (rc != SQLITE_OK) return "error " + std::to_string(rc);
    std::string out;
    while ((rc = sqlite3_step(s)) == SQLITE_ROW) out += std::to_string(sqlite3_column_int64(s, 0)) + ";";
    sqlite3_finalize(s);
    return rc == SQLITE_DONE ? out : "error " + std::to_string(rc);
  }

 private:
  std::map<int, sqlite3*> dbs_;
};

class Sqlio {
 public:
  ~Sqlio() {
    for (auto& [i, db] : dbs_) sqlio_close(db);
  }
  std::string open(int i, const char* uri) {
    sqlio_db* db = nullptr;
    const int rc = sqlio_open_v2(uri, &db, kFlags, nullptr);
    dbs_[i] = db;
    return "open " + std::to_string(rc);
  }
  std::string close(int i) {
    const int rc = sqlio_close(dbs_[i]);
    dbs_.erase(i);
    return "close " + std::to_string(rc);
  }
  std::string run(int i, const char* sql) {
    sqlio_stmt* s = nullptr;
    int rc = sqlio_prepare_v2(dbs_[i], sql, -1, &s, nullptr);
    if (rc != SQLIO_OK) return "error " + std::to_string(rc);
    std::string out;
    while ((rc = sqlio_step(s)) == SQLIO_ROW) out += std::to_string(sqlio_column_int64(s, 0)) + ";";
    sqlio_finalize(s);
    return rc == SQLIO_DONE ? out : "error " + std::to_string(rc);
  }

 private:
  std::map<int, sqlio_db*> dbs_;
};

struct Step {
  enum Kind { kOpen, kRun, kClose } kind;
  int connection;
  const char* text;
};

template <typename Side>
std::vector<std::string> play(const std::vector<Step>& steps) {
  Side side;
  std::vector<std::string> out;
  for (const Step& step : steps) {
    switch (step.kind) {
      case Step::kOpen: out.push_back(side.open(step.connection, step.text)); break;
      case Step::kRun: out.push_back(side.run(step.connection, step.text)); break;
      case Step::kClose: out.push_back(side.close(step.connection)); break;
    }
  }
  return out;
}

TEST(SharedMemoryTest, MatchesSqlite) {
  const char* const s1 = "file:s1?mode=memory&cache=shared";
  const std::vector<Step> steps = {
      {Step::kOpen, 0, s1},
      {Step::kOpen, 1, s1},
      {Step::kOpen, 2, "file:%731?mode=memory&cache=shared"},  // the same name, escaped
      {Step::kOpen, 3, "file:S1?mode=memory&cache=shared"},    // another name
      {Step::kOpen, 4, "file:s1?mode=memory"},                 // private
      {Step::kOpen, 5, "file:s1?mode=memory&cache=shared&cache=private"},
      {Step::kOpen, 6, "file::memory:?cache=shared"},
      {Step::kOpen, 7, "file::memory:?cache=shared"},
      {Step::kOpen, 8, "file:?mode=memory&cache=shared"},  // empty: a private temporary database
      {Step::kOpen, 9, "file:?mode=memory&cache=shared"},
      {Step::kOpen, 10, ":memory:"},
      {Step::kRun, 0, "CREATE TABLE t(a)"},
      {Step::kRun, 0, "INSERT INTO t VALUES (1)"},
      {Step::kRun, 1, "INSERT INTO t VALUES (2)"},
      {Step::kRun, 1, "SELECT a FROM t ORDER BY a"},
      {Step::kRun, 2, "SELECT a FROM t ORDER BY a"},
      {Step::kRun, 3, "SELECT a FROM t"},
      {Step::kRun, 4, "SELECT a FROM t"},
      {Step::kRun, 5, "SELECT a FROM t"},
      {Step::kRun, 6, "CREATE TABLE t(a)"},
      {Step::kRun, 6, "INSERT INTO t VALUES (6)"},
      {Step::kRun, 7, "SELECT a FROM t"},
      {Step::kRun, 10, "SELECT a FROM t"},
      {Step::kRun, 8, "CREATE TABLE t(a)"},
      {Step::kRun, 9, "SELECT a FROM t"},
      // The database lives while one connection to it does.
      {Step::kClose, 0, nullptr},
      {Step::kClose, 1, nullptr},
      {Step::kRun, 2, "SELECT a FROM t ORDER BY a"},
      {Step::kOpen, 0, s1},
      {Step::kRun, 0, "SELECT a FROM t ORDER BY a"},
      {Step::kClose, 0, nullptr},
      {Step::kClose, 2, nullptr},
      // Gone with the last: the name opens a new, empty one.
      {Step::kOpen, 0, s1},
      {Step::kRun, 0, "SELECT a FROM t"},
      {Step::kRun, 0, "CREATE TABLE t(a)"},
      {Step::kClose, 6, nullptr},
      {Step::kClose, 7, nullptr},
      {Step::kOpen, 6, "file::memory:?cache=shared"},
      {Step::kRun, 6, "SELECT a FROM t"},
  };
  const std::vector<std::string> theirs = play<Sqlite>(steps);
  const std::vector<std::string> ours = play<Sqlio>(steps);
  ASSERT_EQ(ours.size(), theirs.size());
  for (std::size_t i = 0; i < ours.size(); ++i) {
    EXPECT_EQ(ours[i], theirs[i]) << "step " << i << ": " << (steps[i].text ? steps[i].text : "close");
  }
}

// A file with cache=shared stays refused: sqlio's connections to a file
// share its engine already, under MVCC rather than shared-cache locks.
TEST(SharedMemoryTest, AFileWithSharedCacheIsRefused) {
  sqlio_db* db = nullptr;
  // In a missing directory, so that even an open that wrongly went ahead
  // would create nothing.
  EXPECT_EQ(sqlio_open_v2("file:no_such_directory/not_created.db?cache=shared", &db, kFlags, nullptr), SQLIO_ERROR);
  EXPECT_STREQ(sqlio_errmsg(db), "shared cache is not supported for a file");
  sqlio_close(db);
}

// Threads making and destroying one name at once, with no connection
// keeping it: each opens it, writes, reads, and closes with close_v2 before
// finalizing its statement (the deferred close). Nothing crashes or races
// (ASan, TSan), and the database is gone after the last.
TEST(SharedMemoryTest, ThreadsMakeAndDestroyOneNameAtOnce) {
  const char* const uri = "file:churned_by_threads?mode=memory&cache=shared";
  std::atomic<int> unexpected{0};
  std::vector<std::thread> threads;
  for (int t = 0; t < 8; ++t) {
    threads.emplace_back([&] {
      for (int i = 0; i < 40; ++i) {
        sqlio_db* db = nullptr;
        if (sqlio_open_v2(uri, &db, kFlags, nullptr) != SQLIO_OK) {
          ++unexpected;
          sqlio_close(db);
          continue;
        }
        sqlio_busy_timeout(db, 10000);
        sqlio_stmt* s = nullptr;
        // Another connection may have made the table already.
        if (sqlio_prepare_v2(db, "CREATE TABLE t(a)", -1, &s, nullptr) == SQLIO_OK) {
          const int rc = sqlio_step(s);
          if (rc != SQLIO_DONE && rc != SQLIO_ERROR) ++unexpected;  // ERROR: another made it first
          sqlio_finalize(s);
        }
        s = nullptr;
        if (sqlio_prepare_v2(db, "INSERT INTO t VALUES (1)", -1, &s, nullptr) != SQLIO_OK ||
            sqlio_step(s) != SQLIO_DONE) {
          ++unexpected;
        }
        sqlio_finalize(s);
        s = nullptr;
        if (sqlio_prepare_v2(db, "SELECT a FROM t", -1, &s, nullptr) != SQLIO_OK || sqlio_step(s) != SQLIO_ROW) {
          ++unexpected;
        }
        if (sqlio_close_v2(db) != SQLIO_OK) ++unexpected;  // deferred: its statement is open
        sqlio_finalize(s);                                  // the connection, and maybe the database, go
      }
    });
  }
  for (std::thread& thread : threads) thread.join();
  EXPECT_EQ(unexpected.load(), 0);
  sqlio_db* db = nullptr;
  ASSERT_EQ(sqlio_open_v2(uri, &db, kFlags, nullptr), SQLIO_OK);
  sqlio_stmt* s = nullptr;
  EXPECT_EQ(sqlio_prepare_v2(db, "SELECT a FROM t", -1, &s, nullptr), SQLIO_ERROR) << "gone with the last";
  sqlio_finalize(s);
  sqlio_close(db);
}

}  // namespace
