// Reading b-trees and the schema (roadmap M3-7; docs/file_format/spec.md
// §3-6, §8; FR-FMT-01, FR-FMT-05, FR-DUR-05), against files the pinned
// SQLite writes.

#include "storage/btree.h"

#include "format/database_header.h"
#include "format/sqlite_codec.h"
#include "storage/pager.h"
#include "storage/schema.h"
#include "storage/storage.h"
#include "support/sqlite_oracle.h"
#include "vfs/memory_vfs.h"
#include "vfs/os_vfs.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <initializer_list>
#include <iterator>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <utility>
#include <stdexcept>
#include <string>
#include <vector>

namespace sqlite_mt {
namespace {

using sqlite_format::Value;
using test_support::OracleDb;
using test_support::TempDir;

// Opens a pager on `path` (kept alive with its file).
struct Opened {
  OsVfs vfs;
  std::unique_ptr<File> file;
  std::unique_ptr<Pager> pager;
  explicit Opened(const std::string& path) {
    Result<std::unique_ptr<File>> f = vfs.open(path, {false, true});
    if (!f.ok()) throw std::runtime_error("open: " + f.status().to_string());
    file = std::move(f).value();
    Result<std::unique_ptr<Pager>> p = Pager::open(*file);
    if (!p.ok()) throw std::runtime_error("pager: " + p.status().to_string());
    pager = std::move(p).value();
  }
};

std::vector<Value> decode(const std::string& payload) {
  Result<std::vector<Value>> record = sqlite_format::decode_record(
      reinterpret_cast<const std::uint8_t*>(payload.data()), payload.size());
  if (!record.ok()) throw std::runtime_error("record: " + record.status().to_string());
  return std::move(record).value();
}

std::int64_t root_of(Pager& pager, const std::string& name) {
  const Result<std::vector<SchemaEntry>> schema = read_schema(pager);
  if (!schema.ok()) throw std::runtime_error("schema: " + schema.status().to_string());
  for (const SchemaEntry& e : schema.value()) {
    if (e.name == name) return e.root_page;
  }
  throw std::runtime_error("no schema entry " + name);
}

// SQLite's view of a value, as text, for comparing with decoded records.
std::string text_of(const Value& v) {
  switch (v.type) {
    case Value::Type::kNull: return "NULL";
    case Value::Type::kInteger: return std::to_string(v.integer);
    case Value::Type::kReal: return std::to_string(v.real);
    case Value::Type::kText:
    case Value::Type::kBlob: return v.bytes;
  }
  return "";
}

// --- Tables against SQLite -----------------------------------------------------------

// Multi-level trees with overflow records, every page size: every row reads
// back as SQLite reads it, in rowid order, and find_row finds each one.
// A UTF-16 database stores its schema in UTF-16: the names and SQL read back
// as UTF-8, as SQLite reads them (found by the conformance corpus, M3-15).
TEST(BtreeReadTest, TheSchemaOfAUtf16DatabaseReadsAsUtf8) {
  TempDir dir;
  const std::string name = "t\xC3\xA4\xE2\x82\xAC\xF0\x9F\x98\x80";  // tä€ and U+1F600 (a surrogate pair)
  for (const char* encoding : {"UTF-16le", "UTF-16be"}) {
    SCOPED_TRACE(encoding);
    const std::string path = dir.file(std::string(encoding) + ".db");
    {
      OracleDb db(path);
      db.exec(std::string("PRAGMA encoding = '") + encoding + "'; CREATE TABLE \"" + name + "\"(a, b); INSERT INTO \"" +
              name + "\" VALUES (1, 2)");
    }
    Opened opened(path);
    EXPECT_EQ(opened.pager->header().text_encoding, std::string(encoding) == "UTF-16le" ? 2u : 3u);
    const Result<std::vector<SchemaEntry>> schema = read_schema(*opened.pager);
    ASSERT_TRUE(schema.ok()) << schema.status().to_string();
    ASSERT_EQ(schema.value().size(), 1u);
    EXPECT_EQ(schema.value()[0].type, "table");
    EXPECT_EQ(schema.value()[0].name, name);
    EXPECT_EQ(schema.value()[0].table_name, name);
    EXPECT_EQ(schema.value()[0].sql, "CREATE TABLE \"" + name + "\"(a, b)");
  }
}
TEST(BtreeReadTest, TablesReadBackAsSqliteReadsThem) {
  TempDir dir;
  for (const std::uint32_t page_size : {512u, 1024u, 4096u, 65536u}) {
    SCOPED_TRACE(page_size);
    const std::string path = dir.file("t" + std::to_string(page_size) + ".db");
    {
      OracleDb db(path);
      db.exec("PRAGMA page_size=" + std::to_string(page_size) +
              "; CREATE TABLE t(a INTEGER PRIMARY KEY, b, c);"
              // Sizes from tiny to several overflow pages; sparse rowids.
              "WITH RECURSIVE n(i) AS (SELECT 1 UNION ALL SELECT i + 1 FROM n WHERE i < 600)"
              " INSERT INTO t SELECT i * 7, i, CASE WHEN i % 50 = 0"
              "   THEN randomblob(i * 120) ELSE printf('%0*d', i % 300, i) END FROM n;");
    }
    std::map<std::int64_t, std::vector<std::string>> expected;
    {
      OracleDb db(path);
      for (const auto& row : db.query("SELECT a, b, hex(c), typeof(c) FROM t")) {
        expected[std::stoll(row[0])] = {row[1], row[2], row[3]};
      }
    }
    Opened opened(path);
    Pager& pager = *opened.pager;
    const PageNumber root = static_cast<PageNumber>(root_of(pager, "t"));
    std::size_t rows = 0;
    std::int64_t previous = -1;
    const Status scanned =
        btree::scan_table(pager, root, [&](std::int64_t rowid, const std::string& payload) {
          EXPECT_GT(rowid, previous);
          previous = rowid;
          const std::vector<Value> record = decode(payload);
          const auto it = expected.find(rowid);
          if (it == expected.end() || record.size() != 3) return Status(StatusCode::kCorrupt, "row");
          EXPECT_EQ(record[0].type, Value::Type::kNull);  // INTEGER PRIMARY KEY: the rowid
          EXPECT_EQ(text_of(record[1]), it->second[0]);
          std::string hex;
          for (const unsigned char ch : record[2].bytes) {
            static const char* digits = "0123456789ABCDEF";
            hex += digits[ch >> 4];
            hex += digits[ch & 15];
          }
          EXPECT_EQ(hex, it->second[1]) << rowid;
          EXPECT_EQ(record[2].type == Value::Type::kBlob ? "blob" : "text", it->second[2]);
          ++rows;
          return Status::Ok();
        });
    ASSERT_TRUE(scanned.ok()) << scanned.to_string();
    EXPECT_EQ(rows, expected.size());
    for (const std::int64_t rowid : {std::int64_t{7}, std::int64_t{350}, std::int64_t{4200}}) {
      const Result<std::optional<std::string>> found = btree::find_row(pager, root, rowid);
      ASSERT_TRUE(found.ok());
      ASSERT_TRUE(found.value().has_value()) << rowid;
      EXPECT_EQ(text_of(decode(*found.value())[1]), expected.at(rowid)[0]);
    }
    for (const std::int64_t missing : {std::int64_t{0}, std::int64_t{8}, std::int64_t{4201}, std::int64_t{-5}}) {
      const Result<std::optional<std::string>> found = btree::find_row(pager, root, missing);
      ASSERT_TRUE(found.ok());
      EXPECT_FALSE(found.value().has_value()) << missing;
    }
  }
}

// Every index entry SQLite wrote is read, and each is (column, rowid) of a
// row of the table.
TEST(BtreeReadTest, IndexesReadBackAsSqliteWroteThem) {
  TempDir dir;
  for (const std::uint32_t page_size : {1024u, 4096u}) {
  SCOPED_TRACE(page_size);
  const std::string path = dir.file("i" + std::to_string(page_size) + ".db");
  {
    OracleDb db(path);
    // Every 10th key is longer than an index cell can hold on the page
    // (X = 231 at 1024, 1002 at 4096): index cells with overflow, leaf and
    // interior.
    db.exec("PRAGMA page_size=" + std::to_string(page_size) +
            "; CREATE TABLE t(a INTEGER PRIMARY KEY, b TEXT);"
            "CREATE INDEX t_b ON t(b);"
            "WITH RECURSIVE n(i) AS (SELECT 1 UNION ALL SELECT i + 1 FROM n WHERE i < 3000)"
            " INSERT INTO t SELECT i, printf('key %06d %s', (i * 7919) % 3000,"
            "   hex(randomblob(CASE WHEN i % 10 = 0 THEN 300 + i % 1500 ELSE i % 40 END))) FROM n;");
  }
  std::map<std::int64_t, std::string> rows;
  {
    OracleDb db(path);
    for (const auto& row : db.query("SELECT a, b FROM t")) rows[std::stoll(row[0])] = row[1];
  }
  Opened opened(path);
  Pager& pager = *opened.pager;
  std::size_t entries = 0;
  std::string previous;
  const Status scanned = btree::scan_index(
      pager, static_cast<PageNumber>(root_of(pager, "t_b")), [&](const std::string& payload) {
        const std::vector<Value> entry = decode(payload);
        if (entry.size() != 2) return Status(StatusCode::kCorrupt, "entry");
        EXPECT_EQ(rows.at(entry[1].integer), entry[0].bytes);
        EXPECT_LE(previous, entry[0].bytes);  // BINARY order
        previous = entry[0].bytes;
        ++entries;
        return Status::Ok();
      });
  ASSERT_TRUE(scanned.ok()) << scanned.to_string();
  EXPECT_EQ(entries, rows.size());
  }
}

// The overflow arithmetic matches SQLite's for both kinds of b-tree.
TEST(BtreeReadTest, LocalPayloadSizes) {
  // U = 4096: table leaf X = 4061, index X = 1002, M = 489, U - 4 = 4092.
  EXPECT_EQ(btree::local_payload_size(4061, 4096, true), 4061u);   // fits: all local
  EXPECT_EQ(btree::local_payload_size(1002, 4096, false), 1002u);
  // Just over X: K = M + (P - M) % 4092 = P > X, so M stays local.
  EXPECT_EQ(btree::local_payload_size(4062, 4096, true), 489u);
  EXPECT_EQ(btree::local_payload_size(1003, 4096, false), 489u);
  // One overflow page plus 100 bytes: K = 489 + 100 = 589 <= X stays local.
  EXPECT_EQ(btree::local_payload_size(4092 + 489 + 100, 4096, true), 589u);
  EXPECT_EQ(btree::local_payload_size(4092 + 489 + 100, 4096, false), 589u);
  // K exactly X still stays local (K <= X).
  EXPECT_EQ(btree::local_payload_size(489 + 3572 + 4092, 4096, true), 4061u);
}

// --- Schema --------------------------------------------------------------------------

TEST(SchemaTest, ReadsTheSchemaSqliteWrote) {
  TempDir dir;
  const std::string path = dir.file("s.db");
  {
    OracleDb db(path);
    db.exec("CREATE TABLE a(x INTEGER PRIMARY KEY, y TEXT UNIQUE);"
            "CREATE TABLE b(z);"
            "CREATE INDEX b_z ON b(z COLLATE NOCASE DESC);");
  }
  Opened opened(path);
  const Result<std::vector<SchemaEntry>> schema = read_schema(*opened.pager);
  ASSERT_TRUE(schema.ok());
  std::map<std::string, SchemaEntry> by_name;
  for (const SchemaEntry& e : schema.value()) by_name[e.name] = e;
  ASSERT_EQ(by_name.size(), 4u);
  EXPECT_EQ(by_name.at("a").type, "table");
  EXPECT_EQ(by_name.at("sqlite_autoindex_a_1").type, "index");
  EXPECT_EQ(by_name.at("sqlite_autoindex_a_1").sql, "");  // NULL in the file
  EXPECT_EQ(by_name.at("sqlite_autoindex_a_1").table_name, "a");
  EXPECT_EQ(by_name.at("b_z").sql, "CREATE INDEX b_z ON b(z COLLATE NOCASE DESC)");
  EXPECT_GT(by_name.at("b").root_page, 1);
  const Result<sqlite_format::Writability> w = classify_file(*opened.pager);
  ASSERT_TRUE(w.ok());
  EXPECT_TRUE(w.value().writable) << w.value().reason;
}

// sqlite_schema rows SQLite reads although it never writes them so (found by
// the conformance corpus, M3-15): SQL stored as a BLOB, SQL with a NUL (the
// rest is not read: here it would make the table WITHOUT ROWID). Read as
// SQLite reads them, and the file is read-only.
TEST(SchemaTest, IrregularSchemaRowsReadAsSqliteReadsThem) {
  TempDir dir;
  const std::string path = dir.file("irregular.db");
  {
    OracleDb db(path);
    db.exec("CREATE TABLE b(x); INSERT INTO b VALUES (1);"
            "CREATE TABLE n(x); INSERT INTO n VALUES (2);"
            "PRAGMA writable_schema = ON;"
            "UPDATE sqlite_schema SET sql = CAST(sql AS BLOB) WHERE name = 'b';"
            "UPDATE sqlite_schema SET sql = sql || char(0) || ' WITHOUT ROWID' WHERE name = 'n';"
            "PRAGMA writable_schema = OFF;");
  }
  {
    OracleDb db(path);  // SQLite reads all three as before
    EXPECT_EQ(db.query("SELECT x FROM b").at(0).at(0), "1");
    EXPECT_EQ(db.query("SELECT x FROM n").at(0).at(0), "2");
    EXPECT_EQ(db.query("SELECT typeof(sql) FROM sqlite_schema WHERE name = 'b'").at(0).at(0), "blob");
  }
  Opened opened(path);
  const Result<std::vector<SchemaEntry>> schema = read_schema(*opened.pager);
  ASSERT_TRUE(schema.ok()) << schema.status().to_string();
  std::map<std::string, SchemaEntry> by_name;
  for (const SchemaEntry& e : schema.value()) by_name[e.name] = e;
  ASSERT_EQ(by_name.size(), 2u);
  EXPECT_EQ(by_name.at("b").sql, "CREATE TABLE b(x)");
  EXPECT_EQ(by_name.at("n").sql, "CREATE TABLE n(x)");  // up to the NUL
  for (const auto& entry : by_name) EXPECT_TRUE(entry.second.irregular) << entry.first;
  for (const char* table : {"b", "n"}) {
    long long rows = 0;
    ASSERT_TRUE(btree::scan_table(*opened.pager, static_cast<PageNumber>(by_name.at(table).root_page),
                                  [&](std::int64_t, const std::string&) {
                                    ++rows;
                                    return Status::Ok();
                                  })
                    .ok());
    EXPECT_EQ(rows, 1) << table;
  }
  const Result<sqlite_format::Writability> w = classify_file(*opened.pager);
  ASSERT_TRUE(w.ok());
  EXPECT_FALSE(w.value().writable);
  EXPECT_NE(w.value().reason.find("irregular"), std::string::npos) << w.value().reason;
}
// Spec §8: schema objects outside the subset make the file read-only.
TEST(SchemaTest, UnsupportedSchemaObjectsMakeTheFileReadOnly) {
  TempDir dir;
  int n = 0;
  const auto reason = [&](const std::string& sql) {
    const std::string path = dir.file("c" + std::to_string(n++) + ".db");
    {
      OracleDb db(path);
      db.exec("CREATE TABLE t(a INTEGER PRIMARY KEY, b TEXT, c INT);" + sql);
    }
    Opened opened(path);
    const Result<sqlite_format::Writability> w = classify_file(*opened.pager);
    if (!w.ok()) return "error: " + w.status().to_string();
    return w.value().writable ? std::string("writable") : w.value().reason;
  };
  EXPECT_EQ(reason(""), "writable");
  EXPECT_EQ(reason("CREATE INDEX i ON t(b, c DESC);"), "writable");
  EXPECT_EQ(reason("CREATE UNIQUE INDEX IF NOT EXISTS \"i x\" ON t([b] COLLATE RTRIM);"), "writable");
  EXPECT_EQ(reason("CREATE TRIGGER tr AFTER INSERT ON t BEGIN SELECT 1; END;"), "trigger tr");
  EXPECT_EQ(reason("CREATE VIEW v AS SELECT b FROM t;"), "view v");
  EXPECT_EQ(reason("CREATE TABLE w(k PRIMARY KEY, v) WITHOUT ROWID;"), "WITHOUT ROWID table w");
  EXPECT_EQ(reason("CREATE TABLE s(k INTEGER) STRICT;"), "STRICT table s");
  EXPECT_EQ(reason("CREATE TABLE g(a INT, b INT GENERATED ALWAYS AS (a * 2));"), "generated column in g");
  EXPECT_EQ(reason("CREATE TABLE g2(a INT, b INT AS (a + 1));"), "generated column in g2");
  EXPECT_EQ(reason("CREATE INDEX e ON t(b || c);"), "index on an expression: e");
  EXPECT_EQ(reason("CREATE INDEX e2 ON t(lower(b));"), "index on an expression: e2");
  EXPECT_EQ(reason("CREATE INDEX p ON t(b) WHERE c > 0;"), "partial index p");
  // Constants and unknown names are expressions to SQLite.
  EXPECT_EQ(reason("CREATE INDEX k ON t(NULL);"), "index on an expression: k");
  EXPECT_EQ(reason("CREATE INDEX k2 ON t(TRUE);"), "index on an expression: k2");
  // (The oracle is built with SQLITE_DQS=0, so this one goes in directly.)
  EXPECT_EQ(reason("PRAGMA writable_schema=ON;"
                   "INSERT INTO sqlite_schema VALUES('index','k3','t',0,"
                   "'CREATE INDEX k3 ON t(\"nosuchcol\")');"),
            "index on an expression: k3");
  EXPECT_EQ(reason("CREATE INDEX q ON t(\"B\", [c]);"), "writable");  // quoted column names
  // Root pages: page 1 is sqlite_schema's, and roots are not shared.
  EXPECT_EQ(reason("PRAGMA writable_schema=ON;"
                   "INSERT INTO sqlite_schema VALUES('table','x','x',1,'CREATE TABLE x(a)');"),
            "invalid root page for x");
  EXPECT_EQ(reason("PRAGMA writable_schema=ON;"
                   "INSERT INTO sqlite_schema SELECT 'table','y','y',rootpage,'CREATE TABLE y(a)'"
                   " FROM sqlite_schema WHERE name='t';"),
            "invalid root page for y");
  // Objects SQLite cannot create here without extensions are written into
  // sqlite_schema directly; only the classification reads them.
  EXPECT_EQ(reason("PRAGMA writable_schema=ON;"
                   "INSERT INTO sqlite_schema VALUES('table','v','v',0,"
                   "'CREATE VIRTUAL TABLE v USING fts5(x)');"),
            "virtual table v");
  EXPECT_EQ(reason("PRAGMA writable_schema=ON;"
                   "INSERT INTO sqlite_schema VALUES('index','u','t',0,"
                   "'CREATE INDEX u ON t(b COLLATE icu_ru)');"),
            "collation in index u");
  EXPECT_EQ(reason("PRAGMA writable_schema=ON;"
                   "INSERT INTO sqlite_schema VALUES('table','q','q',0,"
                   "'CREATE TABLE q(a TEXT COLLATE my UNIQUE)');"),
            "collation in q");
  // A collation on a column alone, or only in a key, is enough.
  EXPECT_EQ(reason("PRAGMA writable_schema=ON;"
                   "INSERT INTO sqlite_schema VALUES('table','q2','q2',0,'CREATE TABLE q2(a TEXT COLLATE my)');"),
            "collation in q2");
  EXPECT_EQ(reason("PRAGMA writable_schema=ON;"
                   "INSERT INTO sqlite_schema VALUES('table','q3','q3',0,"
                   "'CREATE TABLE q3(a TEXT, UNIQUE(a COLLATE my))');"),
            "collation in q3");
  // Tables whose text SQLite would refuse to load.
  EXPECT_EQ(reason("PRAGMA writable_schema=ON;"
                   "INSERT INTO sqlite_schema VALUES('table','r','r',0,'CREATE TABLE r(a, UNIQUE(nosuch))');"),
            "unrecognised table definition");
  EXPECT_EQ(reason("PRAGMA writable_schema=ON;"
                   "INSERT INTO sqlite_schema VALUES('table','x2','x2',0,'CREATE TEMP TABLE x2(a)');"),
            "temporary table in the file");
  // An index listed before a table whose text does not parse.
  EXPECT_EQ(reason("PRAGMA writable_schema=ON;"
                   "INSERT INTO sqlite_schema VALUES('index','ri','r',0,'CREATE INDEX ri ON r(a)');"
                   "INSERT INTO sqlite_schema VALUES('table','r','r',0,'CREATE TABLE r(a');"),
            "index on an unknown table: ri");
}

// --- Damaged b-trees -----------------------------------------------------------------

// Builds a database with SQLite, damages one byte of a b-tree page, and
// returns what a full scan of table t gives.
StatusCode scan_after(const TempDir& dir, const std::string& name, std::size_t page_offset,
                      std::vector<unsigned char> bytes, PageNumber page = 0) {
  const std::string path = dir.file(name);
  {
    OracleDb db(path);
    db.exec("PRAGMA page_size=1024; CREATE TABLE t(a INTEGER PRIMARY KEY, b);"
            "WITH RECURSIVE n(i) AS (SELECT 1 UNION ALL SELECT i + 1 FROM n WHERE i < 400)"
            " INSERT INTO t SELECT i, printf('%0100d', i) FROM n;");
  }
  PageNumber root = 0;
  {
    Opened opened(path);
    root = static_cast<PageNumber>(root_of(*opened.pager, "t"));
  }
  test_support::overwrite_file(path, std::size_t{(page != 0 ? page : root) - 1} * 1024 + page_offset,
                               bytes);
  Opened opened(path);
  return btree::scan_table(*opened.pager, root, [](std::int64_t, const std::string&) {
           return Status::Ok();
         }).code();
}

TEST(BtreeReadTest, DamagedPagesAreCorrupt) {
  TempDir dir;
  EXPECT_EQ(scan_after(dir, "ok.db", 0, {0x05}), StatusCode::kOk);  // root is interior already
  EXPECT_EQ(scan_after(dir, "type.db", 0, {0x07}), StatusCode::kCorrupt);         // bad type
  EXPECT_EQ(scan_after(dir, "index.db", 0, {0x02}), StatusCode::kCorrupt);        // index page
  EXPECT_EQ(scan_after(dir, "cells.db", 3, {0xFF, 0xFF}), StatusCode::kCorrupt);  // cell count
  EXPECT_EQ(scan_after(dir, "pointer.db", 12, {0x00, 0x01}), StatusCode::kCorrupt);  // pointer
  EXPECT_EQ(scan_after(dir, "child.db", 8, {0x00, 0x00, 0x00, 0x00}), StatusCode::kCorrupt);
}

// Creates the standard test database and returns its path and t's root.
std::pair<std::string, PageNumber> standard_database(const TempDir& dir, const std::string& name) {
  const std::string path = dir.file(name);
  {
    OracleDb db(path);
    db.exec("PRAGMA page_size=1024; CREATE TABLE t(a INTEGER PRIMARY KEY, b);"
            "CREATE TABLE one(a INTEGER PRIMARY KEY, b); INSERT INTO one VALUES (1, 'x');"
            "CREATE INDEX one_b ON one(b);"
            "WITH RECURSIVE n(i) AS (SELECT 1 UNION ALL SELECT i + 1 FROM n WHERE i < 400)"
            " INSERT INTO t SELECT i, printf('%0100d', i) FROM n;");
  }
  Opened opened(path);
  return {path, static_cast<PageNumber>(root_of(*opened.pager, "t"))};
}

// A page's layout is checked once while the pager caches it: the cached
// bytes never change, so later reads skip the check (M4.5-9).
TEST(BtreeReadTest, ACachedPageIsCheckedOnce) {
  TempDir dir;
  const auto db = standard_database(dir, "once.db");
  Opened opened(db.first);
  EXPECT_EQ(opened.pager->cache_stats().checked_hits, 0u);
  ASSERT_TRUE(btree::read_page(*opened.pager, db.second).ok());
  EXPECT_EQ(opened.pager->cache_stats().checked_hits, 0u);  // the first read checks
  ASSERT_TRUE(btree::read_page(*opened.pager, db.second).ok());
  ASSERT_TRUE(btree::read_page(*opened.pager, db.second).ok());
  EXPECT_EQ(opened.pager->cache_stats().checked_hits, 2u);
  // The skipped check gives the same page.
  const btree::Page page = btree::read_page(*opened.pager, db.second).value();
  EXPECT_EQ(page.number, db.second);
  EXPECT_FALSE(page.is_leaf());
  EXPECT_GT(page.cell_count, 0u);
}

// A page that fails its check is never marked: every read reports it.
TEST(BtreeReadTest, ACorruptPageIsCorruptOnEveryRead) {
  TempDir dir;
  const auto db = standard_database(dir, "again.db");
  PageNumber leaf = 0;
  {
    Opened opened(db.first);
    const btree::Page root = btree::read_page(*opened.pager, db.second).value();
    leaf = btree::read_cell(root, 0, opened.pager->usable_size()).value().left_child;
  }
  std::vector<unsigned char> pointer(2);
  sqlite_format::put_be(8, 2, pointer.data());  // a cell pointer inside the page header
  test_support::overwrite_file(db.first, std::size_t{leaf - 1} * 1024 + 8, pointer);
  Opened opened(db.first);
  for (int i = 0; i < 3; ++i) {
    EXPECT_EQ(btree::read_page(*opened.pager, leaf).status().code(), StatusCode::kCorrupt);
  }
  EXPECT_EQ(opened.pager->cache_stats().checked_hits, 0u);
}

// A page being written (dirty) loses its mark whenever modify() gives it
// out, since the writer may change it then (M4.5-14): the next read checks
// it again, and later reads until the next modify() do not. Once written,
// the new bytes are checked again before being trusted.
TEST(BtreeReadTest, AChangedPageIsCheckedAgain) {
  TempDir dir;
  const auto db = standard_database(dir, "changed.db");
  OsVfs vfs;
  const std::unique_ptr<File> file = std::move(vfs.open(db.first, {false, false})).value();  // writable
  PagerOptions options;
  options.trust_written_pages = false;  // what a writer leaves is checked on the next read
  const std::unique_ptr<Pager> pager = std::move(Pager::open(*file, options)).value();
  const auto hits = [&] { return pager->cache_stats().checked_hits; };
  ASSERT_TRUE(btree::read_page(*pager, db.second).ok());
  ASSERT_TRUE(btree::read_page(*pager, db.second).ok());
  ASSERT_EQ(hits(), 1u);
  std::vector<std::uint8_t>* bytes = pager->modify(db.second).value();
  ASSERT_TRUE(btree::read_page(*pager, db.second).ok());  // the dirty copy: checked
  EXPECT_EQ(hits(), 1u);
  ASSERT_TRUE(btree::read_page(*pager, db.second).ok());  // unchanged since: not again
  EXPECT_EQ(hits(), 2u);
  const std::vector<std::uint8_t> saved = *bytes;
  bytes = pager->modify(db.second).value();  // a change to come: the mark goes
  sqlite_format::put_be(8, 2, bytes->data() + 12);  // its first cell pointer into the header
  EXPECT_EQ(btree::read_page(*pager, db.second).status().code(), StatusCode::kCorrupt);
  EXPECT_EQ(btree::read_page(*pager, db.second).status().code(), StatusCode::kCorrupt);  // never marked
  bytes = pager->modify(db.second).value();
  *bytes = saved;
  pager->keep_checked(db.second);  // without trust_written_pages: no effect
  ASSERT_TRUE(btree::read_page(*pager, db.second).ok());
  EXPECT_EQ(hits(), 2u);
  const Status flushed = pager->flush();
  ASSERT_TRUE(flushed.ok()) << flushed.to_string();
  ASSERT_TRUE(btree::read_page(*pager, db.second).ok());  // written: read and checked anew
  EXPECT_EQ(hits(), 2u);
  ASSERT_TRUE(btree::read_page(*pager, db.second).ok());
  EXPECT_EQ(hits(), 3u);
}

// With trust_written_pages (Release builds), a writer's change that keeps
// a checked page sound (keep_checked) keeps the mark: the next read does
// not check the page again. A change without keep_checked still does.
TEST(BtreeReadTest, AWriterCanVouchForAPageItKeptSound) {
  TempDir dir;
  const auto db = standard_database(dir, "vouched.db");
  OsVfs vfs;
  const std::unique_ptr<File> file = std::move(vfs.open(db.first, {false, false})).value();  // writable
  PagerOptions options;
  options.trust_written_pages = true;
  const std::unique_ptr<Pager> pager = std::move(Pager::open(*file, options)).value();
  const auto hits = [&] { return pager->cache_stats().checked_hits; };
  ASSERT_TRUE(btree::read_page(*pager, db.second).ok());
  std::vector<std::uint8_t>* bytes = pager->modify(db.second).value();
  pager->keep_checked(db.second);
  ASSERT_TRUE(btree::read_page(*pager, db.second).ok());
  EXPECT_EQ(hits(), 1u);  // trusted
  bytes = pager->modify(db.second).value();  // not vouched for
  sqlite_format::put_be(8, 2, bytes->data() + 12);
  EXPECT_EQ(btree::read_page(*pager, db.second).status().code(), StatusCode::kCorrupt);
  EXPECT_EQ(hits(), 1u);
}

// A page's mark as a dirty copy ends with the copy: a flush (file or WAL
// commit) or a discard drops every dirty page, and the next dirty copy of
// the page is checked again. And mark_checked with bytes other than the
// dirty copy (the cache's, read before modify) marks nothing.
TEST(BtreeReadTest, ADirtyMarkEndsWithItsCopy) {
  TempDir dir;
  for (const char* end : {"flush", "discard", "wal"}) {
    SCOPED_TRACE(end);
    const auto db = standard_database(dir, std::string(end) + ".db");
    OsVfs vfs;
    StorageOptions options;
    options.pager.trust_written_pages = true;
    std::unique_ptr<File> file;
    std::unique_ptr<Pager> owned;
    Storage storage;
    Pager* pager = nullptr;
    if (std::string(end) == "wal") {
      {
        OracleDb wal(db.first);
        wal.exec("PRAGMA journal_mode=WAL");
      }
      storage = std::move(open_storage(vfs, db.first, options)).value();
      ASSERT_NE(storage.wal, nullptr);
      pager = storage.pager.get();
    } else {
      file = std::move(vfs.open(db.first, {false, false})).value();
      owned = std::move(Pager::open(*file, options.pager)).value();
      pager = owned.get();
    }
    const auto hits = [&] { return pager->cache_stats().checked_hits; };
    const PageRef cached = pager->page(db.second).value();
    std::vector<std::uint8_t>* bytes = pager->modify(db.second).value();
    pager->mark_checked(db.second, cached);  // the cache's bytes, not the dirty copy: no mark
    ASSERT_TRUE(btree::read_page(*pager, db.second).ok());  // checked, marked
    const std::size_t before = hits();
    ASSERT_TRUE(btree::read_page(*pager, db.second).ok());
    ASSERT_EQ(hits(), before + 1);
    if (std::string(end) == "discard") {
      pager->discard();
    } else {
      ASSERT_TRUE(pager->flush().ok());
    }
    bytes = pager->modify(db.second).value();  // a new dirty copy
    sqlite_format::put_be(8, 2, bytes->data() + 12);  // its first cell pointer into the header
    EXPECT_EQ(btree::read_page(*pager, db.second).status().code(), StatusCode::kCorrupt) << "no mark carried over";
    EXPECT_EQ(hits(), before + 1);
    pager->discard();
  }
}

// mark_checked with bytes other than the dirty copy marks nothing: the
// cache's bytes, held from before modify(), say nothing of the copy.
TEST(BtreeReadTest, AMarkForOtherBytesDoesNotMarkTheDirtyCopy) {
  TempDir dir;
  const auto db = standard_database(dir, "other.db");
  OsVfs vfs;
  const std::unique_ptr<File> file = std::move(vfs.open(db.first, {false, false})).value();  // writable
  const std::unique_ptr<Pager> pager = std::move(Pager::open(*file)).value();
  const PageRef cached = pager->page(db.second).value();
  std::vector<std::uint8_t>* bytes = pager->modify(db.second).value();
  sqlite_format::put_be(8, 2, bytes->data() + 12);
  pager->mark_checked(db.second, cached);
  EXPECT_EQ(btree::read_page(*pager, db.second).status().code(), StatusCode::kCorrupt);
  EXPECT_EQ(pager->cache_stats().checked_hits, 0u);
}

// A check of a page's dirty copy says nothing of the committed bytes the
// cache holds: after a discard a damaged committed page is still damaged.
TEST(BtreeReadTest, ACheckOfADirtyCopyDoesNotMarkTheCachedPage) {
  TempDir dir;
  const auto db = standard_database(dir, "dirty.db");
  PageNumber leaf = 0;
  PageNumber other = 0;
  {
    Opened opened(db.first);
    const btree::Page root = btree::read_page(*opened.pager, db.second).value();
    leaf = btree::read_cell(root, 0, opened.pager->usable_size()).value().left_child;
    other = btree::read_cell(root, 1, opened.pager->usable_size()).value().left_child;
  }
  std::vector<unsigned char> pointer(2);
  sqlite_format::put_be(8, 2, pointer.data());  // a cell pointer inside the page header
  test_support::overwrite_file(db.first, std::size_t{leaf - 1} * 1024 + 8, pointer);
  OsVfs vfs;
  const std::unique_ptr<File> file = std::move(vfs.open(db.first, {false, false})).value();  // writable
  const std::unique_ptr<Pager> pager = std::move(Pager::open(*file)).value();
  EXPECT_EQ(btree::read_page(*pager, leaf).status().code(), StatusCode::kCorrupt);  // now cached
  const std::vector<std::uint8_t> sound = *pager->page(other).value();
  *pager->modify(leaf).value() = sound;  // a sound dirty copy
  ASSERT_TRUE(btree::read_page(*pager, leaf).ok());
  pager->discard();
  EXPECT_EQ(btree::read_page(*pager, leaf).status().code(), StatusCode::kCorrupt);
  EXPECT_EQ(pager->cache_stats().checked_hits, 0u);
}

// A cell pointer into the free gap between the pointer array and the cell
// content area is corrupt, even where the bytes there might parse.
TEST(BtreeReadTest, ACellPointerOutsideTheContentAreaIsCorrupt) {
  TempDir dir;
  const auto db = standard_database(dir, "gap.db");
  PageNumber leaf = 0;
  std::size_t gap = 0;
  {
    Opened opened(db.first);
    const btree::Page root = btree::read_page(*opened.pager, db.second).value();
    leaf = btree::read_cell(root, 0, opened.pager->usable_size()).value().left_child;
    const btree::Page page = btree::read_page(*opened.pager, leaf).value();
    const std::size_t content = sqlite_format::get_be(page.bytes->data() + 5, 2);
    gap = 8 + 2 * std::size_t{page.cell_count};  // just after the pointer array
    ASSERT_LT(gap, content);
  }
  std::vector<unsigned char> pointer(2);
  sqlite_format::put_be(gap, 2, pointer.data());
  test_support::overwrite_file(db.first, std::size_t{leaf - 1} * 1024 + 8, pointer);
  Opened opened(db.first);
  EXPECT_EQ(btree::read_page(*opened.pager, leaf).status().code(), StatusCode::kCorrupt);
}

// Rowids out of order inside a leaf are corrupt.
TEST(BtreeReadTest, RowidsOutOfOrderAreCorrupt) {
  TempDir dir;
  const auto db = standard_database(dir, "order.db");
  PageNumber leaf = 0;
  std::vector<unsigned char> swapped(4);
  {
    Opened opened(db.first);
    const btree::Page root = btree::read_page(*opened.pager, db.second).value();
    leaf = btree::read_cell(root, 0, opened.pager->usable_size()).value().left_child;
    const std::uint8_t* p = btree::read_page(*opened.pager, leaf).value().bytes->data() + 8;
    swapped = {p[2], p[3], p[0], p[1]};  // the first two cell pointers swapped
  }
  test_support::overwrite_file(db.first, std::size_t{leaf - 1} * 1024 + 8, swapped);
  Opened opened(db.first);
  EXPECT_EQ(btree::scan_table(*opened.pager, db.second, [](std::int64_t, const std::string&) {
              return Status::Ok();
            }).code(),
            StatusCode::kCorrupt);
}

// Two cells of a leaf with the same rowid are corrupt, read in either
// direction (M4.5-6b reads descending as well).
TEST(BtreeReadTest, EqualRowidsAreCorruptInEitherDirection) {
  TempDir dir;
  const auto db = standard_database(dir, "equal.db");
  PageNumber leaf = 0;
  std::size_t second = 0;
  std::int64_t first_rowid = 0;
  {
    Opened opened(db.first);
    const btree::Page root = btree::read_page(*opened.pager, db.second).value();
    leaf = btree::read_cell(root, 0, opened.pager->usable_size()).value().left_child;
    const btree::Page page = btree::read_page(*opened.pager, leaf).value();
    const btree::Cell c0 = btree::read_cell(page, 0, opened.pager->usable_size()).value();
    const btree::Cell c1 = btree::read_cell(page, 1, opened.pager->usable_size()).value();
    ASSERT_LT(c0.rowid, 128);  // one-byte rowid varints, after a one-byte payload size
    ASSERT_LT(c1.rowid, 128);
    ASSERT_LT(c1.payload_size, 128u);
    first_rowid = c0.rowid;
    second = sqlite_format::get_be(page.bytes->data() + 8 + 2, 2);
  }
  test_support::overwrite_file(db.first, std::size_t{leaf - 1} * 1024 + second + 1,
                               {static_cast<unsigned char>(first_rowid)});  // cell 1's rowid := cell 0's
  Opened opened(db.first);
  const auto visit = [](std::int64_t, std::string&) { return Status::Ok(); };
  for (const bool reverse : {false, true}) {
    SCOPED_TRACE(reverse ? "descending" : "ascending");
    const std::int64_t from = reverse ? std::numeric_limits<std::int64_t>::max() : std::numeric_limits<std::int64_t>::min();
    EXPECT_EQ(btree::scan_table_from(*opened.pager, db.second, from, visit, nullptr, reverse).code(), StatusCode::kCorrupt);
  }
}

// A table read as an index, or an index as a table, is corrupt, also for a
// one-entry tree where nothing else would notice.
TEST(BtreeReadTest, TheWrongKindOfTreeIsCorrupt) {
  TempDir dir;
  const auto db = standard_database(dir, "kind.db");
  Opened opened(db.first);
  const PageNumber table = static_cast<PageNumber>(root_of(*opened.pager, "one"));
  const PageNumber index = static_cast<PageNumber>(root_of(*opened.pager, "one_b"));
  EXPECT_EQ(btree::scan_table(*opened.pager, index, [](std::int64_t, const std::string&) {
              return Status::Ok();
            }).code(),
            StatusCode::kCorrupt);
  EXPECT_EQ(btree::scan_index(*opened.pager, table, [](const std::string&) { return Status::Ok(); })
                .code(),
            StatusCode::kCorrupt);
  EXPECT_EQ(btree::find_row(*opened.pager, index, 1).status().code(), StatusCode::kCorrupt);
}

// A non-root page without cells is corrupt, as in SQLite.
TEST(BtreeReadTest, AnEmptyChildPageIsCorrupt) {
  TempDir dir;
  const auto db = standard_database(dir, "empty.db");
  PageNumber leaf = 0;
  {
    Opened opened(db.first);
    const btree::Page root = btree::read_page(*opened.pager, db.second).value();
    leaf = btree::read_cell(root, 0, opened.pager->usable_size()).value().left_child;
  }
  test_support::overwrite_file(db.first, std::size_t{leaf - 1} * 1024 + 3, {0, 0});  // no cells
  Opened opened(db.first);
  EXPECT_EQ(btree::scan_table(*opened.pager, db.second, [](std::int64_t, const std::string&) {
              return Status::Ok();
            }).code(),
            StatusCode::kCorrupt);
}

// find_row has no visited set: the depth limit ends a cycle.
TEST(BtreeReadTest, FindRowEndsACycleAtTheDepthLimit) {
  TempDir dir;
  const auto db = standard_database(dir, "findcycle.db");
  std::vector<unsigned char> pointer(4);
  sqlite_format::put_be(db.second, 4, pointer.data());
  test_support::overwrite_file(db.first, std::size_t{db.second - 1} * 1024 + 8, pointer);
  Opened opened(db.first);
  EXPECT_EQ(btree::find_row(*opened.pager, db.second, 1000000).status().code(), StatusCode::kCorrupt);
}

// A row in a subtree outside the range its parent's keys give it is
// corrupt even when the rows are in order: built by hand, a root with key
// 10, a left leaf {1, 5} and a right leaf {7, 20} (7 belongs on the left).
TEST(BtreeReadTest, ARowBelowItsSubtreesLowerBoundIsCorrupt) {
  const std::uint32_t size = 512;
  std::vector<std::uint8_t> image(4 * size, 0);
  sqlite_format::DatabaseHeader h = sqlite_format::new_database_header(size, 0);
  h.page_count = 4;
  const auto header = sqlite_format::encode_header(h);
  std::copy(header.begin(), header.end(), image.begin());
  // Page 1: an empty table leaf (sqlite_schema). Page 2: interior root.
  image[100] = 13;
  sqlite_format::put_be(size, 2, image.data() + 100 + 5);
  const auto leaf = [&](PageNumber page, std::initializer_list<int> rowids) {
    std::uint8_t* p = image.data() + (page - 1) * size;
    p[0] = 13;
    std::size_t content = size;
    std::size_t i = 0;
    for (const int rowid : rowids) {
      // Cell: payload size 2, rowid, record {header 2, type 1? no: NULL}.
      const std::uint8_t cell[] = {2, static_cast<std::uint8_t>(rowid), 2, 0};
      content -= sizeof cell;
      std::copy(std::begin(cell), std::end(cell), p + content);
      sqlite_format::put_be(content, 2, p + 8 + 2 * i++);
    }
    sqlite_format::put_be(i, 2, p + 3);
    sqlite_format::put_be(content, 2, p + 5);
  };
  std::uint8_t* root = image.data() + size;
  root[0] = 5;
  sqlite_format::put_be(1, 2, root + 3);
  sqlite_format::put_be(size - 5, 2, root + 5);
  sqlite_format::put_be(4, 4, root + 8);                 // right child: page 4
  sqlite_format::put_be(size - 5, 2, root + 12);
  sqlite_format::put_be(3, 4, root + size - 5);          // left child: page 3
  root[size - 1] = 10;                                   // key 10
  leaf(3, {1, 5});
  leaf(4, {7, 20});
  MemoryVfs vfs;
  auto file = std::move(vfs.open("db", {true, false})).value();
  ASSERT_TRUE(file->write_at(0, ByteView(image.data(), image.size())).ok());
  auto pager = std::move(Pager::open(*file)).value();
  EXPECT_EQ(btree::scan_table(*pager, 2, [](std::int64_t, const std::string&) {
              return Status::Ok();
            }).code(),
            StatusCode::kCorrupt);
  // M4.5-6b, FR-DUR-05: the reverse path also checks the right child's
  // exclusive lower bound. Seeking to the separator skips that child.
  std::vector<std::int64_t> seen;
  const auto visit = [&](std::int64_t id, const std::string&) {
    seen.push_back(id);
    return Status::Ok();
  };
  EXPECT_EQ(btree::scan_table_from(*pager, 2, 20, visit, nullptr, true).code(), StatusCode::kCorrupt);
  EXPECT_EQ(seen, (std::vector<std::int64_t>{20}));
  seen.clear();
  EXPECT_TRUE(btree::scan_table_from(*pager, 2, 10, visit, nullptr, true).ok());
  EXPECT_EQ(seen, (std::vector<std::int64_t>{5, 1}));
  // With 7 changed to 17 the tree is valid and all four rows are read.
  image[3 * size + size - 4 + 1] = 17;
  ASSERT_TRUE(file->write_at(0, ByteView(image.data(), image.size())).ok());
  auto fixed = std::move(Pager::open(*file)).value();
  std::vector<std::int64_t> rows;
  ASSERT_TRUE(btree::scan_table(*fixed, 2, [&](std::int64_t rowid, const std::string&) {
                rows.push_back(rowid);
                return Status::Ok();
              }).ok());
  EXPECT_EQ(rows, (std::vector<std::int64_t>{1, 5, 17, 20}));
}

// A tiny file whose cell claims a huge payload is CORRUPT before anything
// is allocated for it.
TEST(BtreeReadTest, AHugePayloadClaimIsCorruptBeforeAllocating) {
  TempDir dir;
  const auto db = standard_database(dir, "huge.db");
  PageNumber leaf = 0;
  std::size_t cell_at = 0;
  {
    Opened opened(db.first);
    const btree::Page root = btree::read_page(*opened.pager, db.second).value();
    leaf = btree::read_cell(root, 0, opened.pager->usable_size()).value().left_child;
    // The cell lowest in the page (the last pointer), so that the bytes
    // after its first four are still on the page.
    const btree::Page page = btree::read_page(*opened.pager, leaf).value();
    cell_at = sqlite_format::get_be(page.bytes->data() + 8 + 2 * (page.cell_count - 1), 2);
  }
  // A payload size of 2^24 - 1 (a 4-byte varint over the cell's first
  // bytes): far more than this database of a few dozen 1 KiB pages holds.
  // read_page would refuse such a page (the claimed cell overlaps the next
  // one), so the claim is made in a copy of a valid page, to check that
  // read_payload bounds the size by itself too.
  Opened opened(db.first);
  btree::Page page = btree::read_page(*opened.pager, leaf).value();
  auto patched = std::make_shared<std::vector<std::uint8_t>>(*page.bytes);
  const std::uint8_t claim[] = {0x87, 0xFF, 0xFF, 0x7F};
  std::copy(std::begin(claim), std::end(claim), patched->begin() + static_cast<std::ptrdiff_t>(cell_at));
  page.bytes = patched;
  const Result<btree::Cell> cell =
      btree::read_cell(page, static_cast<std::uint16_t>(page.cell_count - 1), opened.pager->usable_size());
  ASSERT_TRUE(cell.ok()) << cell.status().to_string();
  ASSERT_EQ(cell.value().payload_size, (std::uint64_t{1} << 24) - 1);
  const Status status = btree::read_payload(*opened.pager, cell.value()).status();
  EXPECT_EQ(status.code(), StatusCode::kCorrupt);
  // Refused by the size bound, before reserving memory or walking a chain.
  EXPECT_NE(status.to_string().find("overflow chain longer than the database"), std::string::npos)
      << status.to_string();
}

// A child pointer back to the root is a cycle: CORRUPT, not a hang.
TEST(BtreeReadTest, ACycleIsCorruptNotAHang) {
  TempDir dir;
  const std::string path = dir.file("cycle.db");
  {
    OracleDb db(path);
    db.exec("PRAGMA page_size=1024; CREATE TABLE t(a INTEGER PRIMARY KEY, b);"
            "WITH RECURSIVE n(i) AS (SELECT 1 UNION ALL SELECT i + 1 FROM n WHERE i < 400)"
            " INSERT INTO t SELECT i, printf('%0100d', i) FROM n;");
  }
  PageNumber root = 0;
  {
    Opened opened(path);
    root = static_cast<PageNumber>(root_of(*opened.pager, "t"));
  }
  std::vector<unsigned char> pointer(4);
  sqlite_format::put_be(root, 4, pointer.data());
  test_support::overwrite_file(path, std::size_t{root - 1} * 1024 + 8, pointer);  // right child
  Opened opened(path);
  EXPECT_EQ(btree::scan_table(*opened.pager, root, [](std::int64_t, const std::string&) {
              return Status::Ok();
            }).code(),
            StatusCode::kCorrupt);
}

// A truncated overflow chain is CORRUPT.
TEST(BtreeReadTest, ABrokenOverflowChainIsCorrupt) {
  TempDir dir;
  const std::string path = dir.file("overflow.db");
  {
    OracleDb db(path);
    db.exec("PRAGMA page_size=1024; CREATE TABLE t(a INTEGER PRIMARY KEY, b);"
            "INSERT INTO t VALUES (1, randomblob(5000));");
  }
  PageNumber root = 0;
  PageNumber first_overflow = 0;
  {
    Opened opened(path);
    root = static_cast<PageNumber>(root_of(*opened.pager, "t"));
    const Result<btree::Page> page = btree::read_page(*opened.pager, root);
    ASSERT_TRUE(page.ok());
    const Result<btree::Cell> cell = btree::read_cell(page.value(), 0, opened.pager->usable_size());
    ASSERT_TRUE(cell.ok());
    first_overflow = cell.value().first_overflow;
    ASSERT_NE(first_overflow, 0u);
  }
  test_support::overwrite_file(path, std::size_t{first_overflow - 1} * 1024, {0, 0, 0, 0});
  Opened opened(path);
  EXPECT_EQ(btree::scan_table(*opened.pager, root, [](std::int64_t, const std::string&) {
              return Status::Ok();
            }).code(),
            StatusCode::kCorrupt);
}


// --- Page structure checks (roadmap M3-8c; SQLite's btreeComputeFreeSpace) -------

std::size_t be16(const std::vector<unsigned char>& b, std::size_t at) {
  return static_cast<std::size_t>(sqlite_format::get_be(b.data() + at, 2));
}
void put16(std::vector<unsigned char>& b, std::size_t at, std::size_t v) {
  sqlite_format::put_be(v, 2, b.data() + at);
}

// The first leaf of t after SQLite deleted row 3, which leaves a freeblock
// among the cells; `change` edits the page image before it is read.
StatusCode leaf_after(const TempDir& dir, const std::string& name,
                      const std::function<void(std::vector<unsigned char>&)>& change, int deleted_row = 3) {
  const auto db = standard_database(dir, name);
  {
    OracleDb sqlite(db.first);
    sqlite.exec("PRAGMA secure_delete=OFF; DELETE FROM t WHERE a = " + std::to_string(deleted_row) + ";");
  }
  PageNumber leaf = 0;
  {
    Opened opened(db.first);
    const btree::Page root = btree::read_page(*opened.pager, db.second).value();
    leaf = btree::read_cell(root, 0, opened.pager->usable_size()).value().left_child;
  }
  const std::vector<unsigned char> file = test_support::read_file(db.first);
  std::vector<unsigned char> page(file.begin() + static_cast<std::ptrdiff_t>((leaf - 1) * 1024),
                                  file.begin() + static_cast<std::ptrdiff_t>(leaf * 1024));
  change(page);
  test_support::overwrite_file(db.first, std::size_t{leaf - 1} * 1024, page);
  Opened opened(db.first);
  return btree::read_page(*opened.pager, leaf).status().code();
}

TEST(BtreePageCheckTest, PagesSqliteWritesWithFreeblocksAreAccepted) {
  TempDir dir;
  EXPECT_EQ(leaf_after(dir, "ok.db", [](std::vector<unsigned char>& p) {
              EXPECT_NE(be16(p, 1), 0u);  // the deleted row left a freeblock
            }),
            StatusCode::kOk);
}

// The checks must not refuse what SQLite writes: freeblocks left by
// deletes on leaf, interior and index pages and on page 1 (a dropped
// table's schema row), empty pages, and 65536-byte pages, whose empty
// content area is stored as 0.
TEST(BtreePageCheckTest, EverythingSqliteWritesIsAccepted) {
  TempDir dir;
  for (const int page_size : {1024, 65536}) {
    SCOPED_TRACE("page size " + std::to_string(page_size));
    const std::string path = dir.file("all" + std::to_string(page_size) + ".db");
    {
      OracleDb db(path);
      db.exec("PRAGMA page_size=" + std::to_string(page_size) + "; PRAGMA secure_delete=OFF;"
              "CREATE TABLE t(a INTEGER PRIMARY KEY, b TEXT, c BLOB);"
              "CREATE INDEX t_b ON t(b); CREATE UNIQUE INDEX t_c ON t(c);"
              "CREATE TABLE gone(x); CREATE TABLE empty(y); CREATE INDEX empty_y ON empty(y);"
              "WITH RECURSIVE n(i) AS (SELECT 1 UNION ALL SELECT i + 1 FROM n WHERE i < 3000)"
              " INSERT INTO t SELECT i, printf('%0*d', 20 + i % 300, i), CAST(i AS BLOB) || randomblob(i % 50) FROM n;"
              "DELETE FROM t WHERE a % 7 = 0 OR (a > 1000 AND a < 1400);"
              "UPDATE t SET b = b || 'x' WHERE a % 11 = 0;"
              "DROP TABLE gone;");
      ASSERT_EQ(db.integrity_check(), "ok");
    }
    Opened opened(path);
    const Result<std::vector<SchemaEntry>> schema = read_schema(*opened.pager);
    ASSERT_TRUE(schema.ok()) << schema.status().to_string();
    for (const SchemaEntry& e : schema.value()) {
      const PageNumber root = static_cast<PageNumber>(e.root_page);
      const Status status =
          e.type == "table"
              ? btree::scan_table(*opened.pager, root, [](std::int64_t, const std::string&) { return Status::Ok(); })
              : btree::scan_index(*opened.pager, root, [](const std::string&) { return Status::Ok(); });
      EXPECT_TRUE(status.ok()) << e.name << ": " << status.to_string();
    }
  }
}

TEST(BtreePageCheckTest, DamagedFreeblockChainsAreCorrupt) {
  TempDir dir;
  // Smaller than 4 bytes.
  EXPECT_EQ(leaf_after(dir, "small.db", [](std::vector<unsigned char>& p) { put16(p, be16(p, 1) + 2, 3); }),
            StatusCode::kCorrupt);
  // Before the cell content area.
  EXPECT_EQ(leaf_after(dir, "before.db", [](std::vector<unsigned char>& p) { put16(p, 1, be16(p, 5) - 1); }),
            StatusCode::kCorrupt);
  // Too close to the end of the page to hold its own header.
  EXPECT_EQ(leaf_after(dir, "end.db", [](std::vector<unsigned char>& p) { put16(p, 1, 1021); }),
            StatusCode::kCorrupt);
  // Not in ascending order: the freeblock points back at itself.
  EXPECT_EQ(leaf_after(dir, "order.db", [](std::vector<unsigned char>& p) { put16(p, be16(p, 1), be16(p, 1)); }),
            StatusCode::kCorrupt);
  // Running past the end of the page.
  EXPECT_EQ(leaf_after(dir, "past.db", [](std::vector<unsigned char>& p) {
              put16(p, be16(p, 1) + 2, 1024 - be16(p, 1) + 1);
            }),
            StatusCode::kCorrupt);
  // In the free gap before the content area (where nothing else is), a
  // valid 4-byte freeblock leading to the real one.
  EXPECT_EQ(leaf_after(dir, "gap.db", [](std::vector<unsigned char>& p) {
              const std::size_t gap = 8 + 2 * be16(p, 3) + 4;
              ASSERT_LT(gap + 4, be16(p, 5));
              put16(p, gap, be16(p, 1));  // next: the real freeblock
              put16(p, gap + 2, 4);
              put16(p, 1, gap);
            }),
            StatusCode::kCorrupt);
  // The last thing on the page (row 1, stored at the end) running one byte
  // past it.
  EXPECT_EQ(leaf_after(
                dir, "tail.db",
                [](std::vector<unsigned char>& p) {
                  const std::size_t block = be16(p, 1);
                  ASSERT_EQ(block + be16(p, block + 2), 1024u);  // it ends the page
                  put16(p, block + 2, be16(p, block + 2) + 1);
                },
                1),
            StatusCode::kCorrupt);
  // Covering the cells after it.
  EXPECT_EQ(leaf_after(dir, "cover.db", [](std::vector<unsigned char>& p) {
              put16(p, be16(p, 1) + 2, 1024 - be16(p, 1));
            }),
            StatusCode::kCorrupt);
}

TEST(BtreePageCheckTest, CellPointersMustLeaveRoomForACell) {
  TempDir dir;
  // SQLite allows a cell to start at most 4 bytes before the end.
  EXPECT_EQ(leaf_after(dir, "last.db", [](std::vector<unsigned char>& p) { put16(p, 8, 1021); }),
            StatusCode::kCorrupt);
}

TEST(BtreePageCheckTest, OverlappingCellsAreCorrupt) {
  TempDir dir;
  EXPECT_EQ(leaf_after(dir, "same.db", [](std::vector<unsigned char>& p) { put16(p, 10, be16(p, 8)); }),
            StatusCode::kCorrupt);
  // A 2-byte cell (empty payload) counts as 4 bytes, so a cell 2 bytes
  // after it overlaps it.
  EXPECT_EQ(leaf_after(dir, "short.db", [](std::vector<unsigned char>& p) {
              const std::size_t first = be16(p, 8);
              p[first] = 0x00;      // payload size 0
              p[first + 1] = 0x01;  // rowid 1
              put16(p, 10, first + 2);
            }),
            StatusCode::kCorrupt);
  // A pointer into the middle of another cell.
  EXPECT_EQ(leaf_after(dir, "middle.db", [](std::vector<unsigned char>& p) { put16(p, 10, be16(p, 8) + 6); }),
            StatusCode::kCorrupt);
}

TEST(BtreePageCheckTest, MoreFreeSpaceThanThePageIsCorrupt) {
  TempDir dir;
  const auto db = standard_database(dir, "frag.db");
  PageNumber one = 0;
  {
    Opened opened(db.first);
    one = static_cast<PageNumber>(root_of(*opened.pager, "one"));  // a leaf with one small row
  }
  // Fragmented bytes that, with the free gap, add up to more than the page.
  test_support::overwrite_file(db.first, std::size_t{one - 1} * 1024 + 7, {255});
  Opened opened(db.first);
  EXPECT_EQ(btree::read_page(*opened.pager, one).status().code(), StatusCode::kCorrupt);
}

}  // namespace
}  // namespace sqlite_mt
