// The catalog (roadmap M4-4; ADR-0001, owner decision D22): resolving a
// name is a read the transaction validates, found or not, so a concurrent
// commit that changes, creates or drops the entry makes it conflict, and
// one that touches another name does not. Then name resolution through
// Database on a file SQLite wrote, and the in-memory base's rollback.

#include "catalog/catalog.h"

#include "format/sqlite_codec.h"
#include "storage/rowid.h"
#include "storage/staged_writes.h"
#include "transaction/catalog_lookup.h"
#include "transaction/database.h"
#include "transaction/transaction_manager.h"
#include "vfs/os_vfs.h"

#include "support/sqlite_oracle.h"
#include "support/storage_test_util.h"

#include <gtest/gtest.h>

#include <memory>
#include <string>
#include <vector>

namespace sqlite_mt {
namespace catalog {
namespace {

using test_support::OracleDb;
using test_support::require_ok;
using test_support::TempDir;

SchemaEntry table_entry(const std::string& name, std::int64_t root) {
  SchemaEntry e;
  e.type = "table";
  e.name = name;
  e.table_name = name;
  e.root_page = root;
  e.sql = "CREATE TABLE " + name + "(a INTEGER PRIMARY KEY, b)";
  return e;
}

struct Fixture {
  TransactionManager manager;
  std::unique_ptr<Catalog> catalog;
  VersionedTable data;  // a table to write, so that commits validate their reads

  Fixture() {
    SchemaEntry index;
    index.type = "index";
    index.name = "i";
    index.table_name = "t";
    index.root_page = 4;
    index.sql = "CREATE INDEX i ON t(b)";
    catalog = Catalog::load({table_entry("t", 2), table_entry("u", 3), index}).value();
  }

  // Commits a change to the entry `name` (creating it if absent).
  Status commit_entry(const std::string& name, std::int64_t root) {
    auto txn = manager.begin();
    const CatalogEntry e{"table", name, name, root, "CREATE TABLE " + name + "(x)"};
    txn->put(catalog->table(), catalog_key("table", name), encode_entry(e));
    return manager.commit(*txn);
  }
  Status commit_drop(const std::string& name) {
    auto txn = manager.begin();
    txn->erase(catalog->table(), catalog_key("table", name));
    return manager.commit(*txn);
  }
};

TEST(CatalogTest, FindsEntriesByNameInAnyCase) {
  Fixture f;
  auto txn = f.manager.begin();
  const auto t = find_in_catalog(*txn, *f.catalog, "T").value();
  ASSERT_TRUE(t.has_value());
  EXPECT_EQ(t->name, "t");
  EXPECT_EQ(t->root_page, 2);
  EXPECT_FALSE(find_in_catalog(*txn, *f.catalog, "nosuch").value().has_value());
  const auto index = find_in_catalog(*txn, *f.catalog, "I").value();  // tables and indexes share a namespace
  ASSERT_TRUE(index.has_value());
  EXPECT_EQ(index->type, "index");
  f.manager.rollback(*txn);
}

TEST(CatalogTest, AConcurrentChangeToAUsedTableConflicts) {
  Fixture f;
  auto txn = f.manager.begin();
  ASSERT_TRUE(find_in_catalog(*txn, *f.catalog, "t").value().has_value());
  txn->put(f.data, "k", "v");
  require_ok(f.commit_entry("t", 9), "the DDL commit");
  EXPECT_EQ(f.manager.commit(*txn).code(), StatusCode::kConflict);
}

TEST(CatalogTest, AConcurrentDropOfAUsedTableConflicts) {
  Fixture f;
  auto txn = f.manager.begin();
  ASSERT_TRUE(find_in_catalog(*txn, *f.catalog, "u").value().has_value());
  txn->put(f.data, "k", "v");
  require_ok(f.commit_drop("u"), "the DDL commit");
  EXPECT_EQ(f.manager.commit(*txn).code(), StatusCode::kConflict);
}

TEST(CatalogTest, AConcurrentCreateOfAMissingNameConflicts) {
  Fixture f;
  auto txn = f.manager.begin();
  ASSERT_FALSE(find_in_catalog(*txn, *f.catalog, "NEW").value().has_value());
  txn->put(f.data, "k", "v");
  require_ok(f.commit_entry("new", 5), "the DDL commit");
  EXPECT_EQ(f.manager.commit(*txn).code(), StatusCode::kConflict);
}

TEST(CatalogTest, ChangesToOtherNamesDoNotConflict) {
  Fixture f;
  auto txn = f.manager.begin();
  ASSERT_TRUE(find_in_catalog(*txn, *f.catalog, "t").value().has_value());
  ASSERT_FALSE(find_in_catalog(*txn, *f.catalog, "absent").value().has_value());
  txn->put(f.data, "k", "v");
  require_ok(f.commit_entry("u", 7), "a change to u");
  require_ok(f.commit_entry("other", 8), "a new table");
  require_ok(f.manager.commit(*txn), "the transaction that used t");
}

TEST(CatalogTest, ASnapshotKeepsTheCatalogItStartedWith) {
  Fixture f;
  auto txn = f.manager.begin();
  require_ok(f.commit_entry("t", 9), "the DDL commit");
  require_ok(f.commit_drop("u"), "the drop");
  EXPECT_EQ(find_in_catalog(*txn, *f.catalog, "t").value()->root_page, 2);
  EXPECT_TRUE(find_in_catalog(*txn, *f.catalog, "u").value().has_value());
  f.manager.rollback(*txn);
  auto later = f.manager.begin();
  EXPECT_EQ(find_in_catalog(*later, *f.catalog, "t").value()->root_page, 9);
  EXPECT_FALSE(find_in_catalog(*later, *f.catalog, "u").value().has_value());
  f.manager.rollback(*later);
}

TEST(CatalogTest, OwnCatalogWritesAreReadBack) {
  Fixture f;
  auto txn = f.manager.begin();
  const CatalogEntry e{"table", "mine", "mine", 11, "CREATE TABLE mine(x)"};
  txn->put(f.catalog->table(), catalog_key("table", "Mine"), encode_entry(e));
  const auto found = find_in_catalog(*txn, *f.catalog, "MINE").value();
  ASSERT_TRUE(found.has_value());
  EXPECT_EQ(found->root_page, 11);
  require_ok(f.manager.commit(*txn), "a transaction that made and used its own entry");
}

TEST(CatalogTest, LoadRefusesTwoObjectsWithOneName) {
  SchemaEntry index = table_entry("T", 3);
  index.type = "index";
  EXPECT_EQ(Catalog::load({table_entry("t", 2), index}).status().code(), StatusCode::kCorrupt);
  SchemaEntry trigger = table_entry("t", 0);
  trigger.type = "trigger";  // triggers have their own namespace
  EXPECT_TRUE(Catalog::load({table_entry("t", 2), trigger}).ok());
}

TEST(CatalogTest, TheBaseTakesBackAnAbandonedCommit) {
  auto entry = [](const std::string& name, std::uint64_t id, const std::string& sql) {
    return encode_entry(CatalogEntry{"table", name, name, 2, sql, id});
  };
  const std::string a1 = entry("a", 1, "CREATE TABLE a(x)");
  const std::string b2 = entry("b", 2, "CREATE TABLE b(x)");
  const std::string a_changed = entry("a", 1, "CREATE TABLE a(y)");
  const std::string c3 = entry("c", 3, "CREATE TABLE c(x)");
  CatalogBase base({{"oa", a1}, {"ob", b2}});
  StagedWrites writes;
  writes.put("oa", a_changed);
  writes.erase("ob");
  writes.put("oc", c3);
  require_ok(base.begin_commit(), "begin");
  require_ok(base.apply(writes), "apply");
  EXPECT_EQ(base.get("oa").value(), std::optional<std::string>(a_changed));
  EXPECT_FALSE(base.get("ob").value().has_value());
  // While applied, the deleted row is skipped and the rest still scanned.
  const auto pending = base.scan(KeyRange::all(), 10).value().rows;
  ASSERT_EQ(pending.size(), 2u);
  EXPECT_EQ(pending[0].first, "oa");
  EXPECT_EQ(pending[1].first, "oc");
  base.abandon();
  EXPECT_EQ(base.get("oa").value(), std::optional<std::string>(a1));
  EXPECT_EQ(base.get("ob").value(), std::optional<std::string>(b2));
  EXPECT_FALSE(base.get("oc").value().has_value());
  // A commit that succeeded stays when the next one begins.
  require_ok(base.begin_commit(), "begin");
  require_ok(base.apply(writes), "apply");
  require_ok(base.begin_commit(), "the next commit");
  base.abandon();
  EXPECT_EQ(base.get("oa").value(), std::optional<std::string>(a_changed));
  EXPECT_EQ(base.scan(KeyRange::all(), 10).value().rows.size(), 2u);
}

TEST(CatalogTest, EntriesRoundTrip) {
  const CatalogEntry e{"table", "Na'me", "Na'me", 12, "CREATE TABLE \"Na'me\"(a)", 7};
  EXPECT_EQ(decode_entry(encode_entry(e)).value(), e);
  EXPECT_EQ(decode_entry("garbage").status().code(), StatusCode::kCorrupt);
}

// --- Through Database, on a file SQLite wrote -------------------------------------------------

TEST(CatalogDatabaseTest, ResolvesTheTablesOfASqliteFile) {
  TempDir dir;
  const std::string path = dir.file("schema.db");
  {
    OracleDb db(path);
    db.exec("CREATE TABLE Items (id INTEGER PRIMARY KEY, name TEXT COLLATE NOCASE NOT NULL, price REAL DEFAULT 0);"
            "CREATE TABLE plain (a, \"b c\" VARCHAR(10));"
            "CREATE INDEX items_name ON Items(name);"
            "CREATE VIEW cheap AS SELECT * FROM Items WHERE price < 1;"
            "INSERT INTO Items(name) VALUES ('x');");
  }
  OsVfs vfs;
  auto opened = Database::open(vfs, path);
  ASSERT_TRUE(opened.ok()) << opened.status().to_string();
  auto db = std::move(opened).value();
  auto txn = db->manager().begin();
  const auto resolved = db->resolve_table(*txn, "ITEMS");
  ASSERT_TRUE(resolved.ok()) << resolved.status().to_string();
  const auto& items = resolved.value();
  ASSERT_TRUE(items.has_value());
  EXPECT_EQ(items->entry.name, "Items");
  ASSERT_EQ(items->schema->columns.size(), 3u);
  EXPECT_EQ(items->schema->rowid_alias, 0);
  EXPECT_EQ(items->schema->columns[1].collation, "NOCASE");
  EXPECT_TRUE(items->schema->columns[1].not_null);
  EXPECT_EQ(items->schema->columns[2].affinity, sql::Affinity::kReal);
  EXPECT_TRUE(items->schema->columns[2].has_default);
  EXPECT_EQ(items->table, nullptr) << "a table with an index is opened from M6";
  EXPECT_EQ(items->table_status.code(), StatusCode::kUnsupported);
  const auto resolved_plain = db->resolve_table(*txn, "plain");
  ASSERT_TRUE(resolved_plain.ok()) << resolved_plain.status().to_string();
  const auto& plain = resolved_plain.value();
  ASSERT_TRUE(plain.has_value());
  EXPECT_EQ(plain->schema->columns[1].name, "b c");
  EXPECT_EQ(plain->schema->columns[1].declared_type, "VARCHAR(10)");
  EXPECT_EQ(plain->schema->rowid_alias, -1);
  EXPECT_NE(plain->table, nullptr);
  EXPECT_TRUE(plain->table_status.ok());
  EXPECT_FALSE(db->resolve_table(*txn, "items_name").value().has_value()) << "an index is no table";
  EXPECT_FALSE(db->resolve_table(*txn, "nosuch").value().has_value());
  EXPECT_EQ(db->resolve_table(*txn, "cheap").status().code(), StatusCode::kUnsupported);
  db->manager().rollback(*txn);
}

TEST(CatalogDatabaseTest, TheSchemaTableResolvesByBothNames) {
  TempDir dir;
  OsVfs vfs;
  auto db = Database::open(vfs, dir.file("s.db"), test_support::created_options()).value();
  auto txn = db->manager().begin();
  for (const char* name : {"sqlite_master", "SQLITE_SCHEMA"}) {
    const auto r = db->resolve_table(*txn, name);
    ASSERT_TRUE(r.ok()) << r.status().to_string();
    ASSERT_TRUE(r.value().has_value());
    EXPECT_EQ(r.value()->entry.root_page, 1);
    ASSERT_EQ(r.value()->schema->columns.size(), 5u);
    EXPECT_EQ(r.value()->schema->columns[3].name, "rootpage");
  }
  EXPECT_EQ(db->resolve_table(*txn, "sqlite_temp_master").status().code(), StatusCode::kUnsupported);
  db->manager().rollback(*txn);
}

TEST(CatalogDatabaseTest, AUserOfAMissingNameConflictsWithItsCreation) {
  TempDir dir;
  OsVfs vfs;
  auto db = Database::open(vfs, dir.file("c.db"), test_support::created_options()).value();
  require_ok(db->create_table("t", "CREATE TABLE t(a INTEGER PRIMARY KEY, b TEXT)"), "create t");
  auto txn = db->manager().begin();
  const auto t = db->resolve_table(*txn, "t").value();
  ASSERT_TRUE(t.has_value());
  ASSERT_FALSE(db->resolve_table(*txn, "t2").value().has_value());
  txn->put(*t->table, encode_rowid(1),
           sqlite_format::encode_record({sqlite_format::Value::null(), sqlite_format::Value::of_text("x")}));
  require_ok(db->create_table("t2", "CREATE TABLE t2(a)"), "create t2 meanwhile");
  EXPECT_EQ(db->manager().commit(*txn).code(), StatusCode::kConflict);
}

TEST(CatalogDatabaseTest, ATableCreatedOutsideTransactionsIsInTheCatalog) {
  TempDir dir;
  OsVfs vfs;
  auto db = Database::open(vfs, dir.file("new.db"), test_support::created_options()).value();
  require_ok(db->create_table("t", "CREATE TABLE t(a INTEGER PRIMARY KEY, b TEXT)"), "create");
  auto txn = db->manager().begin();
  const auto t = db->resolve_table(*txn, "t").value();
  ASSERT_TRUE(t.has_value());
  EXPECT_EQ(t->schema->rowid_alias, 0);
  db->manager().rollback(*txn);
}

}  // namespace
}  // namespace catalog
}  // namespace sqlite_mt
