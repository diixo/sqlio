// The SQL differential harness and the random SQL generator (ADR-0009
// layer 1; roadmap M4-11a). Random workloads run on SQLite 3.55.0 and on
// sqlite-mt with identical outcomes. Seeds: SQLITE_MT_SQL_SEED (the first,
// default 1) and SQLITE_MT_SQL_SEEDS (how many, default 40); every run
// prints them, and `sqlite_mt_sqldiff --generate SEED COUNT` replays one.

#include "conformance/sql_differential.h"
#include "conformance/sql_generator.h"
#include "support/sqlite_oracle.h"

#include <sqlite3.h>

#include <gtest/gtest.h>

#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <map>
#include <memory>
#include <string>
#include <vector>

namespace sqlite_mt {
namespace conformance {
namespace {

using Verdict = SqlDifferential::Verdict;

// SqlGeneratorTest.WorkloadsAreTheSameOnEveryPlatform's digest.
constexpr std::uint64_t kWorkloadDigest = 6247996985877343111ULL;

std::uint64_t env_number(const char* name, std::uint64_t fallback) {
  std::string text;
#ifdef _MSC_VER
  char* raw = nullptr;
  std::size_t length = 0;
  if (_dupenv_s(&raw, &length, name) == 0 && raw != nullptr) {
    text = raw;
    std::free(raw);
  }
#else
  if (const char* value = std::getenv(name)) text = value;
#endif
  if (text.empty()) return fallback;
  return std::strtoull(text.c_str(), nullptr, 10);
}

TEST(SqlDifferentialTest, ScriptsSplitIntoStatements) {
  EXPECT_EQ(split_statements("SELECT 1; SELECT 2;"), (std::vector<std::string>{"SELECT 1;", " SELECT 2;"}));
  EXPECT_EQ(split_statements("SELECT 1"), (std::vector<std::string>{"SELECT 1"}));
  EXPECT_EQ(split_statements("SELEC 1; SELECT ';'; -- end"),
            (std::vector<std::string>{"SELEC 1;", " SELECT ';';"}))
      << "a text that does not parse runs to the next ';' token";
  EXPECT_TRUE(split_statements("  ;  -- only a comment\n").empty());
}

TEST(SqlDifferentialTest, OutcomesAreComparedAndClassified) {
  SqlDifferential d;
  EXPECT_EQ(d.run("CREATE TABLE a(x, y TEXT)").verdict, Verdict::kSame);
  EXPECT_EQ(d.run("INSERT INTO a(rowid, x, y) VALUES (1, 1, 2), (2, 2.5, 'b')").verdict, Verdict::kSame);
  EXPECT_EQ(d.run("SELECT y, x FROM a").verdict, Verdict::kSame) << "rows as multisets";
  EXPECT_EQ(d.run("SELECT x FROM nowhere").verdict, Verdict::kBothFailed);
  EXPECT_EQ(d.run("INSERT INTO a(rowid, x) VALUES (1, 0)").verdict, Verdict::kBothFailed) << "a constraint";
  const SqlDifferential::Result view = d.run("CREATE VIEW v AS SELECT 1");
  EXPECT_EQ(view.verdict, Verdict::kGap) << "SQLite runs it; sqlite-mt has no views in M4";
  // A documented difference (spec §9): after the highest row is deleted,
  // SQLite reuses its rowid, sqlite-mt's counter does not. The harness
  // reports it.
  EXPECT_EQ(d.run("DELETE FROM a WHERE rowid = 2").verdict, Verdict::kSame);
  EXPECT_EQ(d.run("INSERT INTO a(x) VALUES (3)").verdict, Verdict::kSame);
  const SqlDifferential::Result rowids = d.run("SELECT rowid, x FROM a ORDER BY rowid");
  EXPECT_EQ(rowids.verdict, Verdict::kDifferent);
  EXPECT_NE(rowids.detail.find("rows"), std::string::npos) << rowids.detail;
  // The same primary code with another extended code is a difference.
  SqlOutcome rowid_conflict;
  rowid_conflict.code = 19;
  rowid_conflict.extended = 2579;  // SQLITE_CONSTRAINT_ROWID
  SqlOutcome key_conflict = rowid_conflict;
  key_conflict.extended = 1555;  // SQLITE_CONSTRAINT_PRIMARYKEY
  const SqlDifferential::Result codes = compare_outcomes("INSERT INTO a VALUES (1, 1)", rowid_conflict, key_conflict, true);
  EXPECT_EQ(codes.verdict, Verdict::kDifferent);
  EXPECT_NE(codes.detail.find("extended"), std::string::npos) << codes.detail;
}

// The generator gives the same statements everywhere (std::mt19937_64's
// raw output only, each draw in a statement of its own): an FNV-1a digest
// of fixed seeds' workloads, the same on every compiler CI builds with, so
// a seed printed by one platform replays on another.
TEST(SqlGeneratorTest, WorkloadsAreTheSameOnEveryPlatform) {
  std::uint64_t digest = 14695981039346656037ULL;
  for (std::uint64_t seed = 1; seed <= 3; ++seed) {
    SqlGenerator gen(seed);
    std::vector<std::string> texts = gen.schema();
    for (int i = 0; i < 200; ++i) texts.push_back(gen.statement());
    for (const std::string& text : texts) {
      for (const char c : text + "\n") {
        digest ^= static_cast<unsigned char>(c);
        digest *= 1099511628211ULL;
      }
    }
  }
  EXPECT_EQ(digest, kWorkloadDigest) << "the generator changed: if on purpose, update kWorkloadDigest to " << digest;
}

// Random workloads: identical outcomes, no gap in the subset.
TEST(SqlGeneratorTest, RandomWorkloadsMatchSqlite) {
  const std::uint64_t first = env_number("SQLITE_MT_SQL_SEED", 1);
  const std::uint64_t seeds = env_number("SQLITE_MT_SQL_SEEDS", 40);
  constexpr int kStatements = 400;
  std::cout << "[ sql differential ] SQLite " << sqlite_mt::conformance::sqlite_version() << ", seeds " << first << ".."
            << first + seeds - 1 << ", " << kStatements << " statements each\n";
  std::map<std::string, int> verdicts;
  int reported = 0;
  for (std::uint64_t seed = first; seed < first + seeds && reported < 5; ++seed) {
    SqlDifferential d;
    SqlGenerator gen(seed);
    std::vector<std::string> texts = gen.schema();
    for (int i = 0; i < kStatements; ++i) texts.push_back(gen.statement());
    int index = 0;
    for (const std::string& text : texts) {
      for (const std::string& statement : split_statements(text)) {
        const SqlDifferential::Result r = d.run(statement);
        ++verdicts[verdict_name(r.verdict)];
        if (r.verdict == Verdict::kDifferent || r.verdict == Verdict::kGap) {
          ADD_FAILURE() << "seed " << seed << ", statement " << index << " (replay: sqlite_mt_sqldiff --generate "
                        << seed << " " << kStatements << "):\n  " << statement << "\n  " << r.detail;
          ++reported;
        }
      }
      ++index;
    }
  }
  std::cout << "[ sql differential ]";
  for (const auto& [name, count] : verdicts) std::cout << " " << name << " " << count;
  std::cout << "\n";
  EXPECT_GT(verdicts["same"], static_cast<int>(seeds) * kStatements / 3) << "most statements run on both";
  EXPECT_GT(verdicts["both-failed"], 0);
}

// FR-FMT-02 through SQL: the file a generated workload leaves (DDL,
// AUTOINCREMENT, INSERT, UPDATE, DELETE, transactions) passes SQLite's
// integrity_check and holds what SQLite's own run of the workload holds:
// the same sqlite_schema (root pages aside) and the same rows.
TEST(SqlGeneratorTest, FilesWrittenThroughSqlAreSqlites) {
  constexpr int kStatements = 400;
  int tables = 0;
  for (std::uint64_t seed = 1; seed <= 12; ++seed) {
    test_support::TempDir dir;
    SqlDifferential d(dir.path().string());
    SqlGenerator gen(seed);
    std::vector<std::string> texts = gen.schema();
    for (int i = 0; i < kStatements; ++i) texts.push_back(gen.statement());
    for (const std::string& text : texts) {
      for (const std::string& statement : split_statements(text)) (void)d.run(statement);
    }
    (void)d.run("ROLLBACK");  // a transaction the workload left open ends alike on both
    d.close_sqlite_mt();
    sqlite3* ours = nullptr;
    const int opened = sqlite3_open_v2(dir.file("sqlite_mt.db").c_str(), &ours, SQLITE_OPEN_READONLY, nullptr);
    const std::unique_ptr<sqlite3, int (*)(sqlite3*)> close_ours(ours, sqlite3_close);  // also when an ASSERT returns
    ASSERT_EQ(opened, SQLITE_OK);
    const SqlOutcome check = run_on(ours, "PRAGMA integrity_check");
    ASSERT_EQ(check.rows.size(), 1u) << "seed " << seed;
    EXPECT_EQ(show_value(check.rows[0][0]), "'ok'") << "seed " << seed;
    std::vector<std::string> queries = {"SELECT type, name, tbl_name, sql FROM sqlite_schema ORDER BY name"};
    for (const auto& row : run_on(d.sqlite(), "SELECT name FROM sqlite_schema WHERE type = 'table' ORDER BY name").rows) {
      queries.push_back("SELECT rowid, * FROM \"" + row[0].bytes + "\" ORDER BY rowid");
      ++tables;
    }
    for (const std::string& q : queries) {
      const SqlOutcome theirs = run_on(d.sqlite(), q);
      const SqlOutcome file = run_on(ours, q);
      EXPECT_EQ(file.code, theirs.code) << "seed " << seed << ": " << q << ": " << file.message;
      EXPECT_EQ(show_rows(file.rows), show_rows(theirs.rows)) << "seed " << seed << ": " << q;
    }
  }
  std::cout << "[ sql files ] 12 workloads, " << tables << " tables read back by SQLite\n";
  EXPECT_GT(tables, 12);
}

}  // namespace
}  // namespace conformance
}  // namespace sqlite_mt
