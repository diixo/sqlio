// Transactional DDL (roadmap M4-5): CREATE TABLE and DROP TABLE run in a
// transaction like any write. The catalog row is a versioned row whose
// reads are validated (D22), the file changes at commit, and an aborted or
// crashed commit leaves the file as it was. Files stay readable by SQLite,
// which stores the same schema text as for the same statement.

#include "transaction/database.h"

#include "core/test_points.h"
#include "format/sqlite_codec.h"
#include "storage/rowid.h"
#include "support/sqlite_oracle.h"
#include "support/storage_test_util.h"
#include "transaction/transaction_manager.h"
#include "vfs/memory_vfs.h"
#include "vfs/os_vfs.h"

#include <gtest/gtest.h>

#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <atomic>
#include <string>
#include <thread>
#include <vector>

namespace sqlio {
namespace {

using sqlite_format::Value;
using test_support::OracleDb;
using test_support::require_ok;
using test_support::TempDir;

std::string record(const std::string& b) { return sqlite_format::encode_record({Value::null(), Value::of_text(b)}); }

std::unique_ptr<Database> open_db(Vfs& vfs, const std::string& path,
                                  StorageOptions options = StorageOptions()) {
  Result<std::unique_ptr<Database>> db = Database::open(vfs, path, options);
  if (!db.ok()) throw std::runtime_error("open: " + db.status().to_string());
  return std::move(db).value();
}

// The table `name` as `txn` sees it (null if absent or not opened).
VersionedTable* table_in(Database& db, Transaction& txn, const std::string& name) {
  const auto resolved = db.resolve_table(txn, name);
  if (!resolved.ok()) throw std::runtime_error("resolve: " + resolved.status().to_string());
  if (!resolved.value()) return nullptr;
  return resolved.value()->table;
}

// sqlite_schema as stored: rows in rowid order, with their root pages.
std::vector<std::vector<std::string>> schema_rows(OracleDb& db) {
  return db.query("SELECT rowid, type, name, tbl_name, rootpage, sql FROM sqlite_schema ORDER BY rowid");
}

// --- The file SQLite reads ---------------------------------------------------------------

// A table created in a transaction, with rows written in the same one, is
// in the file SQLite reads, with the text SQLite stores for the statement.
TEST(DdlTest, SqliteReadsTablesCreatedInATransaction) {
  const std::vector<std::string> statements = {
      "CREATE TABLE plain(a, b)",
      "CREATE TABLE IF NOT EXISTS main.\"Quoted Name\" ( id INTEGER PRIMARY KEY , v TEXT )  ",
      "CREATE TABLE seq(id INTEGER PRIMARY KEY AUTOINCREMENT, v)",
      "create table k(x integer, y, primary key(x desc))",
      "CREATE TABLE typed(a VARCHAR(10), b DOUBLE PRECISION, c)",
      "CREATE TABLE seq2(id INTEGER PRIMARY KEY AUTOINCREMENT)",
  };
  TempDir dir;
  const std::string ours = dir.file("ours.db");
  const std::string theirs = dir.file("theirs.db");
  OsVfs vfs;
  {
    auto db = open_db(vfs, ours, test_support::created_options());
    auto txn = db->manager().begin();
    for (const std::string& s : statements) require_ok(db->create_table(*txn, s), s.c_str());
    VersionedTable* plain = table_in(*db, *txn, "plain");
    ASSERT_NE(plain, nullptr) << "a table the transaction created is open in it";
    EXPECT_FALSE(txn->get(*plain, encode_rowid(1)).value().found);
    txn->put(*plain, encode_rowid(1), record("one"));
    txn->put(*plain, encode_rowid(2), record("two"));
    EXPECT_EQ(txn->get(*plain, encode_rowid(2)).value().value, record("two"));
    require_ok(db->manager().commit(*txn), "commit");
    require_ok(db->close(), "close");
  }
  {
    OracleDb db(theirs);
    for (const std::string& s : statements) db.exec(s);
  }
  OracleDb db(ours);
  EXPECT_EQ(db.integrity_check(), "ok");
  OracleDb reference(theirs);
  EXPECT_EQ(schema_rows(db), schema_rows(reference));
  EXPECT_EQ(db.query("SELECT a, b FROM plain ORDER BY rowid"),
            (std::vector<std::vector<std::string>>{{"NULL", "one"}, {"NULL", "two"}}));
}

// A rolled-back creation leaves nothing; a dropped table's pages are freed
// and SQLite finds the file consistent.
TEST(DdlTest, DropTableRemovesItFromTheFile) {
  TempDir dir;
  const std::string path = dir.file("drop.db");
  OsVfs vfs;
  {
    auto db = open_db(vfs, path, test_support::created_options());
    require_ok(db->create_table("keep", "CREATE TABLE keep(a INTEGER PRIMARY KEY, b)"), "create keep");
    require_ok(db->create_table("gone", "CREATE TABLE gone(a INTEGER PRIMARY KEY, b)"), "create gone");
    auto fill = db->manager().begin();
    VersionedTable* gone = table_in(*db, *fill, "gone");
    ASSERT_NE(gone, nullptr);
    for (int i = 1; i <= 200; ++i) fill->put(*gone, encode_rowid(i), record(std::string(100, 'x')));
    require_ok(db->manager().commit(*fill), "fill");

    auto rolled_back = db->manager().begin();
    require_ok(db->create_table(*rolled_back, "CREATE TABLE never(a)"), "create never");
    db->manager().rollback(*rolled_back);

    auto drop = db->manager().begin();
    require_ok(db->drop_table(*drop, "GONE", false), "drop");
    EXPECT_EQ(table_in(*db, *drop, "gone"), nullptr) << "the transaction sees its own drop";
    require_ok(db->manager().commit(*drop), "commit drop");
    EXPECT_EQ(db->table("gone").status().code(), StatusCode::kNotFound);
    EXPECT_EQ(db->table("never").status().code(), StatusCode::kNotFound);
    require_ok(db->close(), "close");
  }
  OracleDb db(path);
  EXPECT_EQ(db.integrity_check(), "ok");
  EXPECT_EQ(db.query("SELECT name FROM sqlite_schema"), (std::vector<std::vector<std::string>>{{"keep"}}));
  EXPECT_NE(db.query("PRAGMA freelist_count").at(0).at(0), "0") << "the dropped table's pages are free";
}

// Dropping and creating a name in one transaction makes another table:
// the old rows are gone, the new table is empty and takes new rows.
TEST(DdlTest, DropAndCreateTheSameNameInOneTransaction) {
  TempDir dir;
  const std::string path = dir.file("again.db");
  OsVfs vfs;
  {
    auto db = open_db(vfs, path, test_support::created_options());
    require_ok(db->create_table("t", "CREATE TABLE t(a INTEGER PRIMARY KEY, b)"), "create");
    auto fill = db->manager().begin();
    VersionedTable* old_table = table_in(*db, *fill, "t");
    ASSERT_NE(old_table, nullptr);
    fill->put(*old_table, encode_rowid(1), record("old"));
    require_ok(db->manager().commit(*fill), "fill");

    auto txn = db->manager().begin();
    txn->put(*old_table, encode_rowid(2), record("discarded"));
    require_ok(db->drop_table(*txn, "t", false), "drop");
    require_ok(db->create_table(*txn, "CREATE TABLE t(x, y, z)"), "create again");
    VersionedTable* new_table = table_in(*db, *txn, "t");
    ASSERT_NE(new_table, nullptr);
    EXPECT_NE(new_table, old_table);
    EXPECT_FALSE(txn->get(*new_table, encode_rowid(1)).value().found);
    txn->put(*new_table, encode_rowid(5), sqlite_format::encode_record({Value::of_text("new"), Value::null(), Value::null()}));
    require_ok(db->manager().commit(*txn), "commit");
    EXPECT_EQ(db->table("t").value(), new_table);
    require_ok(db->close(), "close");
  }
  OracleDb db(path);
  EXPECT_EQ(db.integrity_check(), "ok");
  EXPECT_EQ(db.query("SELECT sql FROM sqlite_schema"), (std::vector<std::vector<std::string>>{{"CREATE TABLE t(x, y, z)"}}));
  EXPECT_EQ(db.query("SELECT rowid, x FROM t"), (std::vector<std::vector<std::string>>{{"5", "new"}}));
}

// The first AUTOINCREMENT table brings sqlite_sequence, as in SQLite; its
// row goes when the table is dropped.
TEST(DdlTest, AutoincrementCreatesSqliteSequence) {
  TempDir dir;
  const std::string path = dir.file("seq.db");
  OsVfs vfs;
  std::map<std::string, std::int64_t> roots;
  {
    auto db = open_db(vfs, path, test_support::created_options());
    auto txn = db->manager().begin();
    require_ok(db->create_table(*txn, "CREATE TABLE a(id INTEGER PRIMARY KEY AUTOINCREMENT, v)"), "create a");
    require_ok(db->create_table(*txn, "CREATE TABLE b(id INTEGER PRIMARY KEY AUTOINCREMENT, v)"), "create b");
    VersionedTable* a = table_in(*db, *txn, "a");
    VersionedTable* b = table_in(*db, *txn, "b");
    ASSERT_NE(a, nullptr);
    ASSERT_NE(b, nullptr);
    require_ok(txn->insert_with_rowid(*a, 7, record("x")), "insert a");  // inserts move sqlite_sequence
    require_ok(txn->insert_with_rowid(*b, 3, record("y")), "insert b");
    require_ok(db->manager().commit(*txn), "commit");
    // The catalog has what the file has: sqlite_sequence, and root pages.
    auto look = db->manager().begin();
    for (const char* name : {"a", "b", "sqlite_sequence"}) {
      const auto found = db->resolve_table(*look, name);
      ASSERT_TRUE(found.ok() && found.value().has_value()) << name;
      roots[name] = found.value()->entry.root_page;
    }
    db->manager().rollback(*look);
    EXPECT_EQ(db->create_table("sqlite_sequence", "CREATE TABLE sqlite_sequence(name,seq)").code(),
              StatusCode::kError);
    auto drop = db->manager().begin();
    EXPECT_EQ(db->drop_table(*drop, "sqlite_sequence", false).code(), StatusCode::kError);
    require_ok(db->drop_table(*drop, "a", false), "drop a");
    require_ok(db->manager().commit(*drop), "commit drop");
    require_ok(db->close(), "close");
  }
  OracleDb db(path);
  EXPECT_EQ(db.integrity_check(), "ok");
  EXPECT_EQ(db.query("SELECT name, seq FROM sqlite_sequence"), (std::vector<std::vector<std::string>>{{"b", "3"}}));
  EXPECT_EQ(db.query("SELECT sql FROM sqlite_schema WHERE name = 'sqlite_sequence'"),
            (std::vector<std::vector<std::string>>{{"CREATE TABLE sqlite_sequence(name,seq)"}}));
  roots.erase("a");  // dropped since
  for (const auto& root : roots) {
    EXPECT_EQ(db.query("SELECT rootpage FROM sqlite_schema WHERE name = '" + root.first + "'").at(0).at(0),
              std::to_string(root.second))
        << root.first;
  }
  db.exec("INSERT INTO b(v) VALUES ('z')");
  EXPECT_EQ(db.query("SELECT max(id) FROM b").at(0).at(0), "4");
}

// sqlite_sequence comes with the first AUTOINCREMENT table in its
// transaction and stays when the table is dropped before the commit, as in
// SQLite (whose root page for it may differ: spec §9, DDL page numbers).
TEST(DdlTest, SqliteSequenceOutlivesATableDroppedBeforeItsCommit) {
  TempDir dir;
  const std::string path = dir.file("seq.db");
  OsVfs vfs;
  std::int64_t root = 0;
  {
    auto db = open_db(vfs, path, test_support::created_options());
    auto txn = db->manager().begin();
    require_ok(db->create_table(*txn, "CREATE TABLE a(id INTEGER PRIMARY KEY AUTOINCREMENT, v)"), "create a");
    const auto staged = db->resolve_table(*txn, "sqlite_sequence");
    ASSERT_TRUE(staged.ok());
    EXPECT_TRUE(staged.value().has_value()) << "in the transaction already";
    require_ok(db->drop_table(*txn, "a", false), "drop a");
    require_ok(db->manager().commit(*txn), "commit");
    auto look = db->manager().begin();
    const auto found = db->resolve_table(*look, "sqlite_sequence");
    ASSERT_TRUE(found.ok() && found.value().has_value());
    root = found.value()->entry.root_page;
    EXPECT_GT(root, 1);
    db->manager().rollback(*look);
    // The next AUTOINCREMENT table uses it.
    auto again = db->manager().begin();
    require_ok(db->create_table(*again, "CREATE TABLE b(id INTEGER PRIMARY KEY AUTOINCREMENT, v)"), "create b");
    require_ok(db->manager().commit(*again), "commit b");
    require_ok(db->close(), "close");
  }
  OracleDb db(path);
  EXPECT_EQ(db.integrity_check(), "ok");
  EXPECT_EQ(db.query("SELECT name, rootpage FROM sqlite_schema WHERE name = 'sqlite_sequence'"),
            (std::vector<std::vector<std::string>>{{"sqlite_sequence", std::to_string(root)}}));
  EXPECT_EQ(db.query("SELECT count(*) FROM sqlite_schema"), (std::vector<std::vector<std::string>>{{"2"}}));
  db.exec("INSERT INTO b(v) VALUES ('z')");
  EXPECT_EQ(db.query("SELECT name, seq FROM sqlite_sequence"), (std::vector<std::vector<std::string>>{{"b", "1"}}));
}

// --- Concurrency: the catalog row is a row like any other -----------------------------------

// A transaction that used a table conflicts with a concurrent drop of it;
// an old snapshot reading the dropped table gets SNAPSHOT_TOO_OLD (owner
// decision В, 2026-12-21).
TEST(DdlTest, AUserOfADroppedTableConflictsAndOldSnapshotsExpire) {
  TempDir dir;
  OsVfs vfs;
  auto db = open_db(vfs, dir.file("users.db"), test_support::created_options());
  require_ok(db->create_table("t", "CREATE TABLE t(a INTEGER PRIMARY KEY, b)"), "create");
  VersionedTable* t = db->table("t").value();
  auto fill = db->manager().begin();
  fill->put(*t, encode_rowid(1), record("one"));
  require_ok(db->manager().commit(*fill), "fill");

  auto writer = db->manager().begin();
  ASSERT_EQ(table_in(*db, *writer, "t"), t);
  writer->put(*t, encode_rowid(2), record("two"));
  auto reader = db->manager().begin();
  ASSERT_EQ(table_in(*db, *reader, "t"), t);
  EXPECT_TRUE(reader->get(*t, encode_rowid(1)).value().found);

  auto dropper = db->manager().begin();
  require_ok(db->drop_table(*dropper, "t", false), "drop");
  require_ok(db->manager().commit(*dropper), "commit drop");

  EXPECT_EQ(db->manager().commit(*writer).code(), StatusCode::kConflict);
  // Writing through a table pointer kept from before, without reading the
  // catalog, conflicts too: the dropped table is newer than any snapshot.
  auto blind = db->manager().begin();
  blind->put(*t, encode_rowid(3), record("three"));
  EXPECT_EQ(db->manager().commit(*blind).code(), StatusCode::kConflict);
  EXPECT_EQ(reader->get(*t, encode_rowid(1)).status().code(), StatusCode::kSnapshotTooOld);
  EXPECT_EQ(reader->scan(*t, KeyRange::all(), 10).status().code(), StatusCode::kSnapshotTooOld);
  // Its own message, not the long-reader limit's (M5-6).
  EXPECT_STREQ(reader->get(*t, encode_rowid(1)).status().message(), "the table was dropped by a later commit");
  EXPECT_STREQ(reader->scan(*t, KeyRange::all(), 10).status().message(), "the table was dropped by a later commit");
  db->manager().rollback(*reader);
  EXPECT_EQ(db->table("t").status().code(), StatusCode::kNotFound);
}

// M4-14: the objects of tables nothing can reach go at the next DDL
// statement, so CREATE ... ROLLBACK and CREATE/DROP loops keep memory
// bounded; transactions and cursors that still use a dropped table keep its
// object alive and get SNAPSHOT_TOO_OLD from it, never freed memory.
TEST(DdlTest, UnreachableTableObjectsAreReleased) {
  TempDir dir;
  OsVfs vfs;
  auto db = open_db(vfs, dir.file("release.db"), test_support::created_options());
  require_ok(db->create_table("keep", "CREATE TABLE keep(a INTEGER PRIMARY KEY, b)"), "create keep");
  // Creations that never commit: rolled back, or failing their commit.
  for (int i = 0; i < 200; ++i) {
    auto txn = db->manager().begin();
    require_ok(db->create_table(*txn, "CREATE TABLE x(a INTEGER PRIMARY KEY, b)"), "create x");
    VersionedTable* x = table_in(*db, *txn, "x");
    ASSERT_NE(x, nullptr);
    txn->put(*x, encode_rowid(1), record("x"));
    db->manager().rollback(*txn);
  }
  {
    auto first = db->manager().begin();
    auto second = db->manager().begin();
    require_ok(db->create_table(*first, "CREATE TABLE y(a)"), "create y");
    require_ok(db->create_table(*second, "CREATE TABLE y(b)"), "create y again");
    require_ok(db->manager().commit(*first), "commit y");
    EXPECT_EQ(db->manager().commit(*second).code(), StatusCode::kConflict);
  }
  // Committed creations and drops.
  for (int i = 0; i < 200; ++i) {
    require_ok(db->create_table("z", "CREATE TABLE z(a INTEGER PRIMARY KEY, b)"), "create z");
    auto txn = db->manager().begin();
    require_ok(db->drop_table(*txn, "z", false), "drop z");
    require_ok(db->manager().commit(*txn), "commit drop z");
  }
  // keep, y, and at most the last loop's leftovers.
  EXPECT_LE(db->table_objects(), 4u);
  // Drops alone release too (each DROP statement sweeps the earlier ones).
  for (int i = 0; i < 50; ++i) {
    const std::string name = "d" + std::to_string(i);
    require_ok(db->create_table(name, "CREATE TABLE " + name + "(a)"), "create d");
    auto use = db->manager().begin();
    ASSERT_NE(table_in(*db, *use, name), nullptr);  // opens its object
    db->manager().rollback(*use);
  }
  const std::size_t with_d = db->table_objects();
  for (int i = 0; i < 50; ++i) {
    auto txn = db->manager().begin();
    require_ok(db->drop_table(*txn, "d" + std::to_string(i), false), "drop d");
    require_ok(db->manager().commit(*txn), "commit drop d");
  }
  EXPECT_LE(db->table_objects(), with_d - 49);
  // A creation still running stays, though another DDL statement sweeps.
  {
    auto txn = db->manager().begin();
    require_ok(db->create_table(*txn, "CREATE TABLE a(x)"), "create a");
    require_ok(db->create_table(*txn, "CREATE TABLE b(x)"), "create b, which sweeps");
    EXPECT_NE(table_in(*db, *txn, "a"), nullptr);
    db->manager().rollback(*txn);
  }

  // A reader and a cursor that use a table keep it past its drop.
  require_ok(db->create_table("t", "CREATE TABLE t(a INTEGER PRIMARY KEY, b)"), "create t");
  {
    auto fill = db->manager().begin();
    VersionedTable* t = table_in(*db, *fill, "t");
    for (int i = 1; i <= 50; ++i) fill->put(*t, encode_rowid(i), record("r"));
    require_ok(db->manager().commit(*fill), "fill t");
  }
  auto reader = db->manager().begin();
  VersionedTable* t = table_in(*db, *reader, "t");
  ASSERT_NE(t, nullptr);
  Result<std::unique_ptr<Cursor>> cursor = reader->open_cursor(*t, KeyRange::all());
  ASSERT_TRUE(cursor.ok());
  ASSERT_TRUE(cursor.value()->next(10).ok());
  auto late = db->manager().begin();  // an old snapshot that has not used t yet
  auto resolver = db->manager().begin();  // has found t, not read it yet
  VersionedTable* found = table_in(*db, *resolver, "t");
  ASSERT_EQ(found, t);
  {
    auto dropper = db->manager().begin();
    require_ok(db->drop_table(*dropper, "t", false), "drop t");
    require_ok(db->manager().commit(*dropper), "commit drop t");
  }
  const std::size_t before = db->table_objects();
  require_ok(db->create_table("u", "CREATE TABLE u(a)"), "a DDL statement releases t");
  EXPECT_LE(db->table_objects(), before) << "t left the database, u came";
  EXPECT_EQ(reader->get(*t, encode_rowid(1)).status().code(), StatusCode::kSnapshotTooOld);
  EXPECT_EQ(cursor.value()->next(10).status().code(), StatusCode::kSnapshotTooOld);
  EXPECT_EQ(resolver->get(*found, encode_rowid(1)).status().code(), StatusCode::kSnapshotTooOld);
  db->manager().rollback(*resolver);
  const auto resolved = db->resolve_table(*late, "t");
  ASSERT_TRUE(resolved.ok());
  ASSERT_TRUE(resolved.value().has_value()) << "the old snapshot still sees t in the catalog";
  EXPECT_EQ(resolved.value()->table_status.code(), StatusCode::kSnapshotTooOld);
  cursor.value().reset();
  db->manager().rollback(*reader);
  db->manager().rollback(*late);

  // A cursor reading on after its transaction committed is the only holder
  // of its table when the table is dropped and released.
  require_ok(db->create_table("c", "CREATE TABLE c(a INTEGER PRIMARY KEY, b)"), "create c");
  {
    auto fill = db->manager().begin();
    VersionedTable* c = table_in(*db, *fill, "c");
    for (int i = 1; i <= 50; ++i) fill->put(*c, encode_rowid(i), record("r"));
    require_ok(db->manager().commit(*fill), "fill c");
  }
  auto detached = db->manager().begin();
  Result<std::unique_ptr<Cursor>> after_commit = detached->open_cursor(*table_in(*db, *detached, "c"), KeyRange::all());
  ASSERT_TRUE(after_commit.ok());
  ASSERT_TRUE(after_commit.value()->next(10).ok());
  require_ok(db->manager().commit(*detached), "commit the cursor's transaction");
  detached.reset();
  {
    auto dropper = db->manager().begin();
    require_ok(db->drop_table(*dropper, "c", false), "drop c");
    require_ok(db->manager().commit(*dropper), "commit drop c");
  }
  require_ok(db->create_table("v", "CREATE TABLE v(a)"), "a DDL statement releases c");
  EXPECT_EQ(after_commit.value()->next(10).status().code(), StatusCode::kSnapshotTooOld);
}

// A transaction that dropped a table and then wrote to it through a
// pointer kept from before cannot commit: the writes would reach freed
// pages. Nothing of the commit stays.
TEST(DdlTest, AWriteAfterItsOwnDropIsRefused) {
  TempDir dir;
  const std::string path = dir.file("own.db");
  OsVfs vfs;
  {
    auto db = open_db(vfs, path, test_support::created_options());
    require_ok(db->create_table("t", "CREATE TABLE t(a INTEGER PRIMARY KEY, b)"), "create");
    VersionedTable* t = db->table("t").value();
    auto txn = db->manager().begin();
    require_ok(db->drop_table(*txn, "t", false), "drop");
    txn->put(*t, encode_rowid(1), record("late"));
    EXPECT_EQ(db->manager().commit(*txn).code(), StatusCode::kMisuse);
    EXPECT_EQ(db->table("t").value(), t);
    auto reader = db->manager().begin();
    EXPECT_FALSE(reader->get(*t, encode_rowid(1)).value().found);
    db->manager().rollback(*reader);
    require_ok(db->close(), "close");
  }
  OracleDb db(path);
  EXPECT_EQ(db.integrity_check(), "ok");
  EXPECT_EQ(db.query("SELECT count(*) FROM t").at(0).at(0), "0");
}

// A snapshot that resolves a table first opened after the name moved to
// another object (dropped and created again since) gets SNAPSHOT_TOO_OLD,
// never the new table's rows.
TEST(DdlTest, AnOldSnapshotNeverOpensTheNewTableOfItsName) {
  TempDir dir;
  const std::string path = dir.file("moved.db");
  {
    OracleDb db(path);
    db.exec("CREATE TABLE t(a INTEGER PRIMARY KEY, b); INSERT INTO t VALUES (1, 'old');");
  }
  OsVfs vfs;
  auto db = open_db(vfs, path);
  auto reader = db->manager().begin();
  auto ddl = db->manager().begin();
  require_ok(db->drop_table(*ddl, "t", false), "drop");
  require_ok(db->create_table(*ddl, "CREATE TABLE t(a INTEGER PRIMARY KEY, b)"), "create");
  require_ok(db->manager().commit(*ddl), "commit");
  const auto resolved = db->resolve_table(*reader, "t");
  ASSERT_TRUE(resolved.ok()) << resolved.status().to_string();
  ASSERT_TRUE(resolved.value().has_value());
  EXPECT_EQ(resolved.value()->table, nullptr);
  EXPECT_EQ(resolved.value()->table_status.code(), StatusCode::kSnapshotTooOld);
  db->manager().rollback(*reader);
}

// Two transactions creating one name: the second to commit conflicts; a
// table created concurrently conflicts with a reader of its absence.
TEST(DdlTest, ConcurrentCreationsOfANameConflict) {
  TempDir dir;
  OsVfs vfs;
  auto db = open_db(vfs, dir.file("race.db"), test_support::created_options());
  auto first = db->manager().begin();
  auto second = db->manager().begin();
  auto absent = db->manager().begin();
  require_ok(db->create_table(*first, "CREATE TABLE t(a)"), "first");
  require_ok(db->create_table(*second, "CREATE TABLE T(b)"), "second");
  EXPECT_EQ(table_in(*db, *absent, "t"), nullptr);
  require_ok(db->create_table(*absent, "CREATE TABLE other(c)"), "other");
  require_ok(db->manager().commit(*first), "commit first");
  EXPECT_EQ(db->manager().commit(*second).code(), StatusCode::kConflict);
  EXPECT_EQ(db->manager().commit(*absent).code(), StatusCode::kConflict);

  auto late = db->manager().begin();
  EXPECT_EQ(db->create_table(*late, "CREATE TABLE t(z)").code(), StatusCode::kError);
  require_ok(db->create_table(*late, "CREATE TABLE IF NOT EXISTS t(z)"), "if not exists");
  require_ok(db->drop_table(*late, "nosuch", true), "if exists");
  EXPECT_EQ(db->drop_table(*late, "nosuch", false).code(), StatusCode::kError);
  db->manager().rollback(*late);
  auto txn = db->manager().begin();
  EXPECT_NE(table_in(*db, *txn, "t"), nullptr);
  EXPECT_EQ(table_in(*db, *txn, "other"), nullptr);
  db->manager().rollback(*txn);
}

// Threads create and drop tables while others write to them: every commit
// either succeeds or reports CONFLICT, SNAPSHOT_TOO_OLD or (a table gone)
// nothing to write to; SQLite finds the final file consistent.
TEST(DdlTest, ConcurrentDdlAndWritesKeepTheFileConsistent) {
  TempDir dir;
  const std::string path = dir.file("stress.db");
  OsVfs vfs;
  {
    auto db = open_db(vfs, path, test_support::created_options(1024, 20));
    constexpr int kNames = 3;
    constexpr int kRounds = 60;
    std::atomic<int> unexpected{0};
    std::atomic<int> committed{0};
    auto expected = [](StatusCode code) {
      return code == StatusCode::kOk || code == StatusCode::kConflict || code == StatusCode::kSnapshotTooOld;
    };
    std::vector<std::thread> threads;
    for (int d = 0; d < 2; ++d) {
      threads.emplace_back([&, d] {
        for (int round = 0; round < kRounds; ++round) {
          const std::string name = "t" + std::to_string((round + d) % kNames);
          auto txn = db->manager().begin();
          Status status = round % 2 == 0
                              ? db->create_table(*txn, "CREATE TABLE IF NOT EXISTS " + name + "(a INTEGER PRIMARY KEY, b)")
                              : db->drop_table(*txn, name, true);
          if (status.ok()) {
            status = db->manager().commit(*txn);
          } else {
            db->manager().rollback(*txn);
          }
          if (status.ok()) ++committed;
          if (!expected(status.code())) ++unexpected;
        }
      });
    }
    for (int w = 0; w < 3; ++w) {
      threads.emplace_back([&, w] {
        for (int round = 0; round < kRounds * 2; ++round) {
          const std::string name = "t" + std::to_string((round + w) % kNames);
          auto txn = db->manager().begin();
          const auto resolved = db->resolve_table(*txn, name);
          Status status = resolved.status();
          if (status.ok() && resolved.value() && resolved.value()->table != nullptr) {
            VersionedTable& table = *resolved.value()->table;
            const auto read = txn->get(table, encode_rowid(round % 7 + 1));
            status = read.status();
            if (status.ok()) txn->put(table, encode_rowid(round % 7 + 1), record(std::to_string(round)));
          }
          if (status.ok()) {
            status = db->manager().commit(*txn);
          } else {
            db->manager().rollback(*txn);
          }
          if (status.ok()) ++committed;
          if (!expected(status.code())) ++unexpected;
        }
      });
    }
    for (std::thread& t : threads) t.join();
    EXPECT_EQ(unexpected.load(), 0);
    EXPECT_GT(committed.load(), 0);
    require_ok(db->close(), "close");
  }
  OracleDb db(path);
  EXPECT_EQ(db.integrity_check(), "ok");
}

// IF NOT EXISTS on an existing table does nothing whatever the rest says
// (sqlite3StartTable looks the name up first), an existing name is an
// error before the columns are checked, and IF EXISTS on a missing
// sqlite_sequence does nothing.
TEST(DdlTest, AnExistingNameIsCheckedFirst) {
  TempDir dir;
  OsVfs vfs;
  auto db = open_db(vfs, dir.file("exists.db"), test_support::created_options());
  require_ok(db->create_table("t", "CREATE TABLE t(a INTEGER PRIMARY KEY, b)"), "create");
  auto txn = db->manager().begin();
  require_ok(db->create_table(*txn, "CREATE TABLE IF NOT EXISTS t(a NOT NULL UNIQUE, a)"), "if not exists");
  require_ok(db->create_table(*txn, "CREATE TABLE IF NOT EXISTS T(x) WITHOUT ROWID"), "if not exists, other case");
  EXPECT_EQ(db->create_table(*txn, "CREATE TABLE t(a NOT NULL)").code(), StatusCode::kError);
  require_ok(db->drop_table(*txn, "sqlite_sequence", true), "if exists, absent");
  EXPECT_EQ(db->drop_table(*txn, "sqlite_sequence", false).code(), StatusCode::kError);
  EXPECT_EQ(db->drop_table(*txn, "SQLITE_MASTER", true).code(), StatusCode::kError);
  db->manager().rollback(*txn);
  OracleDb oracle(dir.file("reference.db"));
  oracle.exec("CREATE TABLE t(a INTEGER PRIMARY KEY, b);"
              "CREATE TABLE IF NOT EXISTS t(a NOT NULL UNIQUE, a);"
              "CREATE TABLE IF NOT EXISTS T(x) WITHOUT ROWID;"
              "DROP TABLE IF EXISTS sqlite_sequence;");
}

// Each DDL commit changes the schema cookie, which tells SQLite
// connections to read the schema again (sqlio holds the file
// exclusively while open, so they read it after).
TEST(DdlTest, DdlCommitsChangeTheSchemaCookie) {
  TempDir dir;
  const std::string path = dir.file("cookie.db");
  OsVfs vfs;
  {
    auto db = open_db(vfs, path, test_support::created_options());
    require_ok(db->create_table("t", "CREATE TABLE t(a INTEGER PRIMARY KEY, b)"), "create t");
    require_ok(db->close(), "close");
  }
  const auto cookie = [&path] { return std::stoll(OracleDb(path).query("PRAGMA schema_version").at(0).at(0)); };
  const long long before = cookie();
  {
    auto db = open_db(vfs, path);
    auto txn = db->manager().begin();
    require_ok(db->drop_table(*txn, "t", false), "drop t");
    require_ok(db->create_table(*txn, "CREATE TABLE u(x INTEGER PRIMARY KEY, y)"), "create u");
    require_ok(db->manager().commit(*txn), "commit");
    require_ok(db->close(), "close");
  }
  EXPECT_GT(cookie(), before);
  const long long after_ddl = cookie();
  {
    auto db = open_db(vfs, path);
    auto txn = db->manager().begin();
    VersionedTable* u = table_in(*db, *txn, "u");
    ASSERT_NE(u, nullptr);
    txn->put(*u, encode_rowid(1), record("u"));
    require_ok(db->manager().commit(*txn), "commit a row");
    require_ok(db->close(), "close");
  }
  EXPECT_EQ(cookie(), after_ddl) << "a row is no schema change";
}

// DROP deletes every sqlite_sequence row of the table, as SQLite's
// DELETE does; in a database with statistics tables it is not supported
// yet (SQLite deletes the table's statistics too).
TEST(DdlTest, DropDeletesEverySequenceRowAndRefusesStatistics) {
  TempDir dir;
  const std::string path = dir.file("rows.db");
  {
    OracleDb db(path);
    db.exec("CREATE TABLE a(id INTEGER PRIMARY KEY AUTOINCREMENT, v); CREATE TABLE b(id INTEGER PRIMARY KEY AUTOINCREMENT);"
            "INSERT INTO a(v) VALUES (1); INSERT INTO b DEFAULT VALUES;"
            "INSERT INTO sqlite_sequence VALUES ('a', 50);");
  }
  OsVfs vfs;
  {
    auto db = open_db(vfs, path);
    auto txn = db->manager().begin();
    require_ok(db->drop_table(*txn, "a", false), "drop a");
    require_ok(db->manager().commit(*txn), "commit");
    require_ok(db->close(), "close");
  }
  {
    OracleDb db(path);
    EXPECT_EQ(db.integrity_check(), "ok");
    EXPECT_EQ(db.query("SELECT name, seq FROM sqlite_sequence"), (std::vector<std::vector<std::string>>{{"b", "1"}}));
    db.exec("CREATE TABLE c(x); INSERT INTO c VALUES (1); ANALYZE;");
  }
  auto db = open_db(vfs, path);
  auto txn = db->manager().begin();
  EXPECT_EQ(db->drop_table(*txn, "c", false).code(), StatusCode::kUnsupported);
  db->manager().rollback(*txn);
}

// What the transactional subset refuses, with SQLite's verdict where both
// reject (an error) and UNSUPPORTED where only the subset does.
TEST(DdlTest, CreateTableRefusesWhatTheSubsetDoesNotCover) {
  TempDir dir;
  OsVfs vfs;
  auto db = open_db(vfs, dir.file("refuse.db"), test_support::created_options());
  struct Case {
    const char* sql;
    StatusCode code;
  };
  const std::vector<Case> cases = {
      {"CREATE TABLE sqlite_x(a)", StatusCode::kError},
      {"CREATE TABLE \"SQLITE_\"(a)", StatusCode::kError},
      {"CREATE TABLE t(a, A)", StatusCode::kError},
      {"CREATE TABLE t(a PRIMARY KEY, b PRIMARY KEY)", StatusCode::kError},
      {"CREATE TABLE t(a NOT NULL)", StatusCode::kUnsupported},
      {"CREATE TABLE t(a DEFAULT 1)", StatusCode::kUnsupported},
      {"CREATE TABLE t(a, UNIQUE(a))", StatusCode::kUnsupported},
      {"CREATE TABLE t(a TEXT PRIMARY KEY)", StatusCode::kUnsupported},
      {"CREATE TABLE t(a INTEGER, PRIMARY KEY(a) ON CONFLICT FAIL)", StatusCode::kUnsupported},
      {"CREATE TABLE t(a INTEGER PRIMARY KEY) WITHOUT ROWID", StatusCode::kUnsupported},
      {"CREATE TABLE t(a INTEGER) STRICT", StatusCode::kUnsupported},
      {"CREATE TABLE temp.t(a)", StatusCode::kUnsupported},
      {"CREATE TABLE t AS SELECT 1", StatusCode::kUnsupported},
      {"DROP TABLE t", StatusCode::kMisuse},
  };
  auto txn = db->manager().begin();
  for (const Case& c : cases) {
    const Status status = db->create_table(*txn, c.sql);
    EXPECT_EQ(status.code(), c.code) << c.sql << ": " << status.to_string();
  }
  db->manager().rollback(*txn);
  EXPECT_EQ(db->create_table("u", "CREATE TABLE t(a)").code(), StatusCode::kMisuse);
}

// In a file SQLite wrote: new tables get objects of their own beside the
// loaded ones; a table with an index is not dropped yet (M6), an index is
// no table, and SQLite's own column limit holds. (A view makes a file
// read-only for sqlio.)
TEST(DdlTest, DdlInAFileSqliteWrote) {
  TempDir dir;
  const std::string path = dir.file("theirs.db");
  {
    OracleDb db(path);
    db.exec("CREATE TABLE a(x INTEGER PRIMARY KEY, y);"
            "CREATE TABLE b(x INTEGER PRIMARY KEY, y);"
            "CREATE TABLE indexed(x, y); CREATE INDEX indexed_y ON indexed(y);"
            "INSERT INTO a VALUES (1, 'a1'); INSERT INTO b VALUES (1, 'b1');");
  }
  OsVfs vfs;
  {
    auto db = open_db(vfs, path);
    auto txn = db->manager().begin();
    EXPECT_EQ(db->drop_table(*txn, "indexed", false).code(), StatusCode::kUnsupported);
    EXPECT_EQ(db->drop_table(*txn, "indexed_y", false).code(), StatusCode::kError);
    EXPECT_EQ(db->create_table(*txn, "CREATE TABLE indexed_y(z)").code(), StatusCode::kError);
    EXPECT_EQ(db->create_table(*txn, "CREATE TABLE IF NOT EXISTS indexed_y(z)").code(), StatusCode::kError);
    EXPECT_EQ(db->create_table(*txn, "CREATE TABLE A(z)").code(), StatusCode::kError);
    std::string wide = "CREATE TABLE wide(c0";
    for (int i = 1; i <= 2000; ++i) wide += ", c" + std::to_string(i);
    EXPECT_EQ(db->create_table(*txn, wide + ")").code(), StatusCode::kError) << "2001 columns";
    require_ok(db->create_table(*txn, "CREATE TABLE c(x INTEGER PRIMARY KEY, y)"), "create c");
    VersionedTable* a = table_in(*db, *txn, "a");
    VersionedTable* b = table_in(*db, *txn, "b");
    VersionedTable* c = table_in(*db, *txn, "c");
    ASSERT_NE(a, nullptr);
    ASSERT_NE(b, nullptr);
    ASSERT_NE(c, nullptr);
    EXPECT_NE(c, a);
    EXPECT_NE(c, b);
    EXPECT_NE(a, b);
    txn->put(*c, encode_rowid(1), record("c1"));
    txn->put(*a, encode_rowid(2), record("a2"));
    require_ok(db->manager().commit(*txn), "commit");
    require_ok(db->close(), "close");
  }
  OracleDb db(path);
  EXPECT_EQ(db.integrity_check(), "ok");
  EXPECT_EQ(db.query("SELECT y FROM a ORDER BY x"), (std::vector<std::vector<std::string>>{{"a1"}, {"a2"}}));
  EXPECT_EQ(db.query("SELECT y FROM b"), (std::vector<std::vector<std::string>>{{"b1"}}));
  EXPECT_EQ(db.query("SELECT y FROM c"), (std::vector<std::vector<std::string>>{{"c1"}}));
}

// --- Crashes and failed commits ------------------------------------------------------------

// A crash before a DDL commit is synced loses all of it or none of it, and
// either file reopens and passes SQLite's integrity check.
TEST(DdlTest, ACrashDuringADdlCommitRecovers) {
  if (!test_points::enabled()) GTEST_SKIP() << "test points are compiled out";
  for (const CrashMode mode : {CrashMode::kLoseUnsynced, CrashMode::kKeepUnsynced}) {
    SCOPED_TRACE(mode == CrashMode::kLoseUnsynced ? "lose unsynced" : "keep unsynced");
    MemoryVfs vfs;
    {
      auto db = open_db(vfs, "/db/test.db", test_support::created_options());
      require_ok(db->create_table("old", "CREATE TABLE old(a INTEGER PRIMARY KEY, b)"), "create old");
      auto txn = db->manager().begin();
      require_ok(db->drop_table(*txn, "old", false), "drop old");
      require_ok(db->create_table(*txn, "CREATE TABLE fresh(a INTEGER PRIMARY KEY AUTOINCREMENT, b)"), "create");
      VersionedTable* fresh = table_in(*db, *txn, "fresh");
      ASSERT_NE(fresh, nullptr);
      txn->put(*fresh, encode_rowid(1), record("x"));
      test_points::ScopedHandler crash("transaction.transaction_manager.make_durable.before_sync",
                                       [&] { vfs.crash(mode); });
      EXPECT_EQ(db->manager().commit(*txn).code(), StatusCode::kCommitOutcomeUnknown);
    }
    auto db = open_db(vfs, "/db/test.db");
    const bool kept = mode == CrashMode::kKeepUnsynced;
    EXPECT_EQ(db->table("old").ok(), !kept);
    EXPECT_EQ(db->table("fresh").ok(), kept);
    require_ok(db->close(), "close");
    TempDir dir;
    const std::string copy = dir.file("copy.db");
    test_support::copy_out(vfs, copy);
    OracleDb oracle(copy);
    EXPECT_EQ(oracle.integrity_check(), "ok");
    const std::string tables = kept ? "fresh,sqlite_sequence" : "old";
    EXPECT_EQ(oracle.query("SELECT group_concat(name) FROM (SELECT name FROM sqlite_schema ORDER BY name)").at(0).at(0),
              tables);
  }
}

// A DDL commit refused at the file (here: no space for its pages) leaves
// the file, the catalog and the open tables as they were.
TEST(DdlTest, AFailedDdlCommitLeavesEverythingAsItWas) {
  MemoryVfs vfs;
  auto db = open_db(vfs, "/db/test.db", test_support::created_options());
  require_ok(db->create_table("old", "CREATE TABLE old(a INTEGER PRIMARY KEY, b)"), "create old");
  VersionedTable* old_table = db->table("old").value();
  auto fill = db->manager().begin();
  fill->put(*old_table, encode_rowid(1), record("kept"));
  require_ok(db->manager().commit(*fill), "fill");

  // An earlier DDL commit's changes are not taken back by a later failure.
  auto earlier = db->manager().begin();
  require_ok(db->create_table(*earlier, "CREATE TABLE earlier(a INTEGER PRIMARY KEY, b)"), "create earlier");
  require_ok(db->create_table(*earlier, "CREATE TABLE gone(a INTEGER PRIMARY KEY, b)"), "create gone");
  VersionedTable* earlier_table = table_in(*db, *earlier, "earlier");
  ASSERT_NE(earlier_table, nullptr);
  earlier->put(*earlier_table, encode_rowid(1), record("earlier"));
  require_ok(db->manager().commit(*earlier), "commit earlier");
  // A transaction from before the drop holds gone (the database lets its
  // object go at the next DDL statement, M4-14).
  auto gone_reader = db->manager().begin();
  VersionedTable* gone = table_in(*db, *gone_reader, "gone");
  ASSERT_NE(gone, nullptr);
  auto drop_gone = db->manager().begin();
  require_ok(db->drop_table(*drop_gone, "gone", false), "drop gone");
  require_ok(db->manager().commit(*drop_gone), "commit drop gone");

  auto txn = db->manager().begin();
  require_ok(db->drop_table(*txn, "old", false), "drop");
  require_ok(db->create_table(*txn, "CREATE TABLE fresh(a INTEGER PRIMARY KEY, b)"), "create");
  // The catalog applies first (the lowest table id); the failing table
  // after it, so the catalog's file changes must be taken back.
  VersionedTable* fresh = table_in(*db, *txn, "fresh");
  ASSERT_NE(fresh, nullptr);
  txn->put(*fresh, "not a row id", record("x"));  // refused at apply
  EXPECT_NE(db->manager().commit(*txn).code(), StatusCode::kOk);
  // fresh's object never got installed: the next DDL statement lets it go,
  // though the finished transaction object still exists (M4-14).
  const std::size_t with_fresh = db->table_objects();
  {
    auto sweep = db->manager().begin();
    require_ok(db->drop_table(*sweep, "nothing", true), "a DDL statement");
    db->manager().rollback(*sweep);
  }
  EXPECT_EQ(db->table_objects(), with_fresh - 1);

  EXPECT_EQ(db->table("old").value(), old_table);
  EXPECT_EQ(db->table("fresh").status().code(), StatusCode::kNotFound);
  auto reader = db->manager().begin();
  EXPECT_EQ(reader->get(*old_table, encode_rowid(1)).value().value, record("kept"));
  EXPECT_EQ(reader->get(*earlier_table, encode_rowid(1)).value().value, record("earlier"));
  EXPECT_EQ(gone_reader->get(*gone, encode_rowid(1)).status().code(), StatusCode::kSnapshotTooOld);
  db->manager().rollback(*gone_reader);
  db->manager().rollback(*reader);
  auto writer = db->manager().begin();
  writer->put(*earlier_table, encode_rowid(2), record("later"));
  require_ok(db->manager().commit(*writer), "write earlier");
  require_ok(db->create_table("fresh", "CREATE TABLE fresh(a INTEGER PRIMARY KEY, b)"), "create after");
  require_ok(db->close(), "close");
  TempDir dir;
  const std::string copy = dir.file("copy.db");
  test_support::copy_out(vfs, copy);
  OracleDb oracle(copy);
  EXPECT_EQ(oracle.integrity_check(), "ok");
  EXPECT_EQ(oracle.query("SELECT b FROM old"), (std::vector<std::vector<std::string>>{{"kept"}}));
  EXPECT_EQ(oracle.query("SELECT b FROM earlier ORDER BY a"),
            (std::vector<std::vector<std::string>>{{"earlier"}, {"later"}}));
}

// A read-only database refuses DDL.
TEST(DdlTest, DdlNeedsAWritableDatabase) {
  TempDir dir;
  const std::string path = dir.file("ro.db");
  {
    OracleDb db(path);
    db.exec("CREATE TABLE t(a)");
  }
  OsVfs vfs;
  StorageOptions options;
  options.read_only = true;
  auto db = open_db(vfs, path, options);
  auto txn = db->manager().begin();
  EXPECT_EQ(db->create_table(*txn, "CREATE TABLE u(a)").code(), StatusCode::kUnsupported);
  EXPECT_EQ(db->drop_table(*txn, "t", false).code(), StatusCode::kUnsupported);
  db->manager().rollback(*txn);
  // Opened for writing, a file with a view is still read-only for sqlio.
  const std::string with_view = dir.file("view.db");
  {
    OracleDb oracle(with_view);
    oracle.exec("CREATE TABLE t(a); CREATE VIEW v AS SELECT a FROM t;");
  }
  auto writable = open_db(vfs, with_view);
  auto second = writable->manager().begin();
  EXPECT_EQ(writable->create_table(*second, "CREATE TABLE u(a)").code(), StatusCode::kUnsupported);
  EXPECT_EQ(writable->drop_table(*second, "t", false).code(), StatusCode::kUnsupported);
  writable->manager().rollback(*second);
}

}  // namespace
}  // namespace sqlio
