// FR-SQL-04 (docs/sql/spec.md §1, §2): every construct outside the M4
// subset fails with UNSUPPORTED, never runs as something else. Each
// statement below is one the pinned SQLite prepares (so it is real SQL);
// sqlite-mt must refuse it with kUnsupported, at prepare or when it runs.

#include "api/session.h"
#include "transaction/database.h"
#include "vfs/memory_vfs.h"

#include <sqlite3.h>

#include <gtest/gtest.h>

#include <cstdlib>
#include <memory>
#include <string>
#include <vector>

namespace sqlite_mt {
namespace api {
namespace {

const char* const kSchema = "CREATE TABLE t(id INTEGER PRIMARY KEY, a, b)";
const char* const kSchema2 = "CREATE TABLE s(id INTEGER PRIMARY KEY AUTOINCREMENT, v)";

// The statements, by the section of the spec that names them.
const std::vector<std::string> kOutsideTheSubset = {
    // §1 named parameters (M5)
    "SELECT :a", "SELECT @a", "SELECT $a",
    // §2.1 CREATE TABLE
    "CREATE TABLE c1(a INTEGER PRIMARY KEY DESC)", "CREATE TABLE c2(a TEXT PRIMARY KEY)",
    "CREATE TABLE c3(a, b, PRIMARY KEY(a, b))", "CREATE TABLE c4(a UNIQUE)", "CREATE TABLE c5(a NOT NULL)",
    "CREATE TABLE c6(a CHECK (a > 0))", "CREATE TABLE c7(a DEFAULT 1)", "CREATE TABLE c8(a COLLATE NOCASE)",
    "CREATE TABLE c9(a REFERENCES t(id))", "CREATE TABLE c10(a, b AS (a + 1))",
    "CREATE TABLE c11(a, CONSTRAINT k UNIQUE (a))", "CREATE TABLE c12(a INTEGER PRIMARY KEY ON CONFLICT REPLACE)",
    "CREATE TEMP TABLE c13(a)", "CREATE TABLE temp.c14(a)", "CREATE TABLE c15 AS SELECT 1 AS x",
    "CREATE TABLE c16(a INTEGER PRIMARY KEY) WITHOUT ROWID", "CREATE TABLE c17(a INTEGER) STRICT",
    "CREATE TABLE c18(a INT PRIMARY KEY)", "CREATE TABLE c19(a, CHECK (a > 0))",
    "CREATE TABLE c20(a, FOREIGN KEY (a) REFERENCES t(id))",
    // §2.3 INSERT
    "INSERT OR REPLACE INTO t VALUES (1, 2, 3)", "INSERT OR IGNORE INTO t VALUES (1, 2, 3)",
    "REPLACE INTO t VALUES (1, 2, 3)", "INSERT INTO t VALUES (1, 2, 3) ON CONFLICT DO NOTHING",
    "INSERT OR ABORT INTO t VALUES (1, 2, 3)", "INSERT OR FAIL INTO t VALUES (1, 2, 3)",
    "INSERT OR ROLLBACK INTO t VALUES (1, 2, 3)", "UPDATE OR REPLACE t SET a = 1",
    "SELECT * FROM sqlite_sequence", "INSERT INTO sqlite_sequence VALUES ('x', 1)", "UPDATE sqlite_sequence SET seq = 1",
    "INSERT INTO t VALUES (5, 1, 1) RETURNING id", "WITH x AS (SELECT 1) INSERT INTO t SELECT 9, 1, 1 FROM x",
    // §2.4 SELECT
    "SELECT * FROM t, t AS u", "SELECT * FROM t JOIN t AS u USING (id)", "SELECT (SELECT 1)",
    "SELECT * FROM (SELECT 1)", "SELECT 1 WHERE 1 IN (SELECT 1)", "SELECT 1 WHERE EXISTS (SELECT 1)",
    "SELECT 1 UNION SELECT 2", "SELECT 1 EXCEPT SELECT 2", "SELECT 1 UNION ALL SELECT 2",
    "SELECT 1 INTERSECT SELECT 2", "SELECT * FROM t LEFT JOIN t AS u ON t.id = u.id", "SELECT DISTINCT a FROM t", "SELECT ALL a FROM t GROUP BY a",
    "SELECT a FROM t GROUP BY a HAVING a > 1", "SELECT count(*) FROM t", "SELECT max(a) FROM t",
    "SELECT row_number() OVER () FROM t", "WITH x AS (SELECT 1) SELECT * FROM x", "VALUES (1)",
    "SELECT * FROM t NOT INDEXED", "SELECT * FROM json_each('[]')", "SELECT rowid FROM sqlite_schema",
    "SELECT 'a' GLOB 'a'",
    // §2.5 UPDATE, DELETE
    "UPDATE t SET a = 1 FROM t AS u", "UPDATE OR IGNORE t SET a = 1", "UPDATE t SET a = 1 RETURNING id",
    "UPDATE t SET (a, b) = (1, 2)", "DELETE FROM t RETURNING id",
    // §2.7 savepoints (M6)
    "SAVEPOINT s", "RELEASE s", "ROLLBACK TO s",
    // §2.8
    "CREATE INDEX i ON t(a)", "DROP INDEX IF EXISTS i", "CREATE VIEW v AS SELECT 1", "DROP VIEW IF EXISTS v",
    "CREATE TRIGGER tr AFTER INSERT ON t BEGIN SELECT 1; END", "DROP TRIGGER IF EXISTS tr",
    "ALTER TABLE t ADD COLUMN c", "ALTER TABLE t RENAME TO u", "PRAGMA user_version", "ATTACH ':memory:' AS x",
    "DETACH x", "VACUUM", "ANALYZE", "REINDEX", "EXPLAIN SELECT 1", "EXPLAIN QUERY PLAN SELECT 1",
    // §4 functions SQLite has and M4 does not
    "SELECT hex('a')", "SELECT replace('a', 'a', 'b')", "SELECT printf('%d', 1)", "SELECT random()",
    "SELECT instr('a', 'a')", "SELECT trim(' a')", "SELECT date('now')", "SELECT char(65)",
    "SELECT max(1, 2)", "SELECT last_insert_rowid()", "SELECT changes()",
};

TEST(SubsetTest, EverythingOutsideTheSubsetIsUnsupported) {
  sqlite3* oracle = nullptr;
  ASSERT_EQ(sqlite3_open(":memory:", &oracle), SQLITE_OK);
  ASSERT_EQ(sqlite3_exec(oracle, kSchema, nullptr, nullptr, nullptr), SQLITE_OK);
  ASSERT_EQ(sqlite3_exec(oracle, kSchema2, nullptr, nullptr, nullptr), SQLITE_OK);
  MemoryVfs vfs;
  StorageOptions create;
  create.create = true;
  std::unique_ptr<Database> db = std::move(Database::open(vfs, "subset.db", create)).value();
  Session session(*db);
  for (const char* schema : {kSchema, kSchema2}) {
    Result<std::unique_ptr<Statement>> st = session.prepare(schema);
    ASSERT_TRUE(st.ok());
    ASSERT_TRUE(st.value()->step().ok());
  }
  for (const std::string& sql : kOutsideTheSubset) {
    sqlite3_stmt* theirs = nullptr;
    EXPECT_EQ(sqlite3_prepare_v2(oracle, sql.c_str(), -1, &theirs, nullptr), SQLITE_OK)
        << sql << ": SQLite refuses it: " << sqlite3_errmsg(oracle);
    sqlite3_finalize(theirs);
    Status status = Status::Ok();
    Result<std::unique_ptr<Statement>> st = session.prepare(sql);
    if (!st.ok()) {
      status = st.status();
    } else {
      for (;;) {
        const Result<bool> row = st.value()->step();
        if (!row.ok()) {
          status = row.status();
          break;
        }
        if (!row.value()) break;
      }
    }
    EXPECT_EQ(status.code(), StatusCode::kUnsupported) << sql << ": " << status.to_string();
    EXPECT_NE(status.detail(), StatusDetail::kReadOnly) << sql;
    if (!session.autocommit()) {  // SAVEPOINT must not have opened a transaction
      ADD_FAILURE() << sql << " left a transaction open";
      Result<std::unique_ptr<Statement>> rollback = session.prepare("ROLLBACK");
      if (rollback.ok()) (void)rollback.value()->step();
    }
  }
  sqlite3_close(oracle);

  // Threat model T9: no extension loading (the oracle is built without it,
  // so it is checked on sqlite-mt alone).
  Result<std::unique_ptr<Statement>> load = session.prepare("SELECT load_extension('x')");
  Status loaded = load.ok() ? load.value()->step().status() : load.status();
  EXPECT_EQ(loaded.code(), StatusCode::kUnsupported) << loaded.to_string();
}

}  // namespace
}  // namespace api
}  // namespace sqlite_mt
