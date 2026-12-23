// Writing table b-trees (roadmap M3-8; docs/file_format/spec.md §3, §4, §7;
// FR-FMT-02, FR-FMT-06): every file sqlite-mt writes is opened by the pinned
// SQLite, which must find it intact (PRAGMA integrity_check) and read the
// same rows; a property test compares with a reference map.

#include "storage/btree_write.h"

#include "format/database_header.h"
#include "format/sqlite_codec.h"
#include "storage/btree.h"
#include "storage/pager.h"
#include "storage/schema.h"
#include "support/seed.h"
#include "support/sqlite_oracle.h"
#include "vfs/os_vfs.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <random>
#include <stdexcept>
#include <string>
#include <vector>

namespace sqlite_mt {
namespace {

using sqlite_format::Value;
using test_support::OracleDb;
using test_support::TempDir;

// A pager on a writable file.
struct Writer {
  OsVfs vfs;
  std::unique_ptr<File> file;
  std::unique_ptr<Pager> pager;
  explicit Writer(const std::string& path, const PagerOptions& options = PagerOptions()) {
    Result<std::unique_ptr<File>> f = vfs.open(path, {true, false});
    if (!f.ok()) throw std::runtime_error("open: " + f.status().to_string());
    file = std::move(f).value();
    Result<std::unique_ptr<Pager>> p = Pager::open(*file, options);
    if (!p.ok()) throw std::runtime_error("pager: " + p.status().to_string());
    pager = std::move(p).value();
  }
};

std::string row_record(const std::string& b) {
  return sqlite_format::encode_record({Value::null(), Value::of_text(b)});
}

ByteView view(const std::string& s) {
  return ByteView(reinterpret_cast<const std::uint8_t*>(s.data()), s.size());
}

TableDefinition btree_table(Pager& pager, const std::string& name) {
  Result<TableDefinition> t = table_definition(pager, name);
  if (!t.ok()) throw std::runtime_error("table: " + t.status().to_string());
  return std::move(t).value();
}

void require_ok(const Status& status, const char* what) {
  if (!status.ok()) throw std::runtime_error(std::string(what) + ": " + status.to_string());
}

// A value of `size` bytes that encodes `rowid` (so mismatches are visible).
std::string value_for(std::int64_t rowid, std::size_t size) {
  std::string value = std::to_string(rowid) + ":";
  while (value.size() < size) value += static_cast<char>('a' + (value.size() * 7 + rowid) % 26);
  value.resize(size);
  return value;
}

// What SQLite sees in table t: integrity check result and rowid -> b.
struct SqliteView {
  std::string integrity;
  std::map<std::int64_t, std::string> rows;
};
SqliteView sqlite_view(const std::string& path) {
  OracleDb db(path);
  SqliteView view;
  view.integrity = db.integrity_check();
  for (const auto& row : db.query("SELECT rowid, b FROM t")) view.rows[std::stoll(row[0])] = row[1];
  return view;
}

const char* kCreateT = "CREATE TABLE t(a INTEGER PRIMARY KEY, b TEXT)";

// A new database written only by sqlite-mt, with rows of every size from a
// few bytes to several overflow pages: SQLite finds it intact and reads the
// same rows.
TEST(BtreeWriteTest, ANewDatabaseIsValidForSqlite) {
  TempDir dir;
  const std::string path = dir.file("new.db");
  std::map<std::int64_t, std::string> expected;
  {
    Writer w(path);
    const Result<PageNumber> root = btree::create_table_in_schema(*w.pager, "t", kCreateT);
    ASSERT_TRUE(root.ok()) << root.status().to_string();
    for (std::int64_t rowid = 1; rowid <= 1500; ++rowid) {
      const std::size_t size = rowid % 100 == 0 ? 9000 + rowid : 10 + (rowid * 37) % 400;
      expected[rowid] = value_for(rowid, size);
      require_ok(btree::insert_row(*w.pager, root.value(), rowid, view(row_record(expected[rowid]))),
                 "insert");
    }
    require_ok(w.pager->flush(), "flush");
  }
  const SqliteView seen = sqlite_view(path);
  EXPECT_EQ(seen.integrity, "ok");
  EXPECT_EQ(seen.rows, expected);
  OracleDb db(path);
  EXPECT_EQ(db.query("SELECT sql FROM sqlite_schema WHERE name='t'").at(0).at(0), kCreateT);
}

// A database SQLite created, then changed by sqlite-mt: inserts, updates
// (some growing into overflow) and deletes. Shrinking out of overflow is
// covered by the random test.
TEST(BtreeWriteTest, ChangesToASqliteDatabaseKeepItValid) {
  TempDir dir;
  const std::string path = dir.file("existing.db");
  {
    OracleDb db(path);
    db.exec(std::string("PRAGMA page_size=1024;") + kCreateT + ";"
            "WITH RECURSIVE n(i) AS (SELECT 1 UNION ALL SELECT i + 1 FROM n WHERE i < 800)"
            " INSERT INTO t SELECT i, printf('%0150d', i) FROM n;");
  }
  std::map<std::int64_t, std::string> expected = sqlite_view(path).rows;
  {
    Writer w(path);
    require_ok(btree::table_is_writable(*w.pager, "t"), "writable");
    PageNumber root = 0;
    const Result<std::vector<SchemaEntry>> schema = read_schema(*w.pager);  // kept alive
    ASSERT_TRUE(schema.ok());
    for (const SchemaEntry& e : schema.value()) {
      if (e.name == "t") root = static_cast<PageNumber>(e.root_page);
    }
    ASSERT_NE(root, 0u);
    for (std::int64_t rowid = 1; rowid <= 800; rowid += 3) {  // deletes
      const Result<bool> deleted = btree::delete_row(*w.pager, root, rowid);
      ASSERT_TRUE(deleted.ok()) << rowid << ": " << deleted.status().to_string();
      ASSERT_TRUE(deleted.value()) << rowid;
      expected.erase(rowid);
    }
    for (std::int64_t rowid = 2; rowid <= 800; rowid += 5) {  // updates, some into overflow
      expected[rowid] = value_for(rowid, rowid % 10 == 0 ? 3000 : 20);
      require_ok(btree::insert_row(*w.pager, root, rowid, view(row_record(expected[rowid]))), "update");
    }
    for (std::int64_t rowid = 801; rowid <= 1200; ++rowid) {  // appends
      expected[rowid] = value_for(rowid, 60);
      require_ok(btree::insert_row(*w.pager, root, rowid, view(row_record(expected[rowid]))), "insert");
    }
    EXPECT_FALSE(btree::delete_row(*w.pager, root, 1).value());  // already gone
    require_ok(w.pager->flush(), "flush");
  }
  const SqliteView seen = sqlite_view(path);
  EXPECT_EQ(seen.integrity, "ok");
  EXPECT_EQ(seen.rows, expected);
}

// Deleting every row collapses the tree to an empty root and puts its pages
// on the freelist; inserting again reuses them instead of growing the file.
TEST(BtreeWriteTest, DeletingEverythingFreesPagesForReuse) {
  TempDir dir;
  const std::string path = dir.file("collapse.db");
  Writer w(path);
  require_ok(w.pager->initialize(512), "initialize");
  const PageNumber root = btree::create_table_in_schema(*w.pager, "t", kCreateT).value();
  for (std::int64_t rowid = 1; rowid <= 400; ++rowid) {
    require_ok(btree::insert_row(*w.pager, root, rowid, view(row_record(value_for(rowid, 80)))), "insert");
  }
  require_ok(w.pager->flush(), "flush");
  const PageNumber grown = w.pager->page_count();
  ASSERT_GT(grown, 50u);
  for (std::int64_t rowid = 400; rowid >= 1; --rowid) {
    ASSERT_TRUE(btree::delete_row(*w.pager, root, rowid).value()) << rowid;
  }
  require_ok(w.pager->flush(), "flush");
  EXPECT_EQ(sqlite_view(path).integrity, "ok");
  EXPECT_EQ(sqlite_view(path).rows.size(), 0u);
  EXPECT_GT(w.pager->header().freelist_count, grown - 10);
  for (std::int64_t rowid = 1; rowid <= 400; ++rowid) {
    require_ok(btree::insert_row(*w.pager, root, rowid, view(row_record(value_for(rowid, 80)))), "insert");
  }
  require_ok(w.pager->flush(), "flush");
  EXPECT_EQ(w.pager->page_count(), grown);  // all from the freelist
  EXPECT_EQ(sqlite_view(path).integrity, "ok");
}

// Deleting in ascending order and a range from the middle empties interior
// pages on both sides of their siblings (the left-child and right-child
// merge paths), on a tree at least three levels deep.
TEST(BtreeWriteTest, DeletingAscendingAndMiddleRangesKeepsTheTreeValid) {
  TempDir dir;
  for (const bool ascending : {true, false}) {
    SCOPED_TRACE(ascending ? "ascending" : "middle range");
    const std::string path = dir.file(ascending ? "asc.db" : "middle.db");
    Writer w(path);
    require_ok(w.pager->initialize(512), "initialize");
    const PageNumber root = btree::create_table_in_schema(*w.pager, "t", kCreateT).value();
    std::map<std::int64_t, std::string> model;
    for (std::int64_t rowid = 1; rowid <= 3000; ++rowid) {
      model[rowid] = value_for(rowid, 60);
      require_ok(btree::insert_row(*w.pager, root, rowid, view(row_record(model[rowid]))), "insert");
    }
    require_ok(w.pager->flush(), "flush");
    const std::int64_t first = ascending ? 1 : 700;
    const std::int64_t last = ascending ? 2990 : 2300;
    for (std::int64_t rowid = first; rowid <= last; ++rowid) {
      ASSERT_TRUE(btree::delete_row(*w.pager, root, rowid).value()) << rowid;
      model.erase(rowid);
      if (rowid % 500 == 0) {
        require_ok(w.pager->flush(), "flush");
        const SqliteView seen = sqlite_view(path);
        ASSERT_EQ(seen.integrity, "ok") << rowid;
        ASSERT_EQ(seen.rows, model) << rowid;
      }
    }
    require_ok(w.pager->flush(), "flush");
    const SqliteView seen = sqlite_view(path);
    EXPECT_EQ(seen.integrity, "ok");
    EXPECT_EQ(seen.rows, model);
    // Hundreds of freed pages: the freelist needs several trunks, and
    // reinserting takes leaves and then trunks from it.
    EXPECT_GT(w.pager->header().freelist_count, 200u);
    const PageNumber pages = w.pager->page_count();
    for (std::int64_t rowid = first; rowid <= last; ++rowid) {
      require_ok(btree::insert_row(*w.pager, root, rowid, view(row_record(value_for(rowid, 60)))), "insert");
    }
    require_ok(w.pager->flush(), "flush");
    // Freed pages were taken first; splits in the middle leave pages half
    // full, so a few more may be needed than were freed.
    EXPECT_LT(w.pager->header().freelist_count, 10u);
    EXPECT_LE(w.pager->page_count(), pages + pages / 10);
    EXPECT_EQ(sqlite_view(path).integrity, "ok");
  }
}

// Many tables on small pages: sqlite_schema's root (page 1, with the
// header before its cells) splits, and dropping the tables again shrinks
// and collapses it; SQLite checks every step.
TEST(BtreeWriteTest, ManyTablesSplitAndCollapsePageOne) {
  TempDir dir;
  const std::string path = dir.file("tables.db");
  Writer w(path);
  require_ok(w.pager->initialize(512), "initialize");
  const auto check = [&](int step) -> int {
    require_ok(w.pager->flush(), "flush");
    OracleDb db(path);
    EXPECT_EQ(db.integrity_check(), "ok") << "step " << step;
    return std::stoi(db.query("SELECT count(*) FROM sqlite_schema").at(0).at(0));
  };
  for (int i = 0; i < 60; ++i) {
    const std::string name = "table_with_a_long_name_" + std::to_string(i);
    const PageNumber root = btree::create_table_in_schema(
        *w.pager, name, "CREATE TABLE " + name + "(a INTEGER PRIMARY KEY, b TEXT)").value();
    require_ok(btree::insert_row(*w.pager, root, 1, view(row_record(name))), "insert");
    if (i % 10 == 9) {
      EXPECT_EQ(check(i), i + 1);
    }
  }
  const Result<PageRef> page1 = w.pager->page(1);
  ASSERT_TRUE(page1.ok());
  EXPECT_EQ((*page1.value())[100], 5) << "sqlite_schema's root should have split";
  for (int i = 59; i >= 0; --i) {
    require_ok(btree::drop_table_in_schema(*w.pager, "TABLE_WITH_A_LONG_NAME_" + std::to_string(i)),
               "drop");  // names compare without case
    if (i % 10 == 0) {
      EXPECT_EQ(check(i), i);
    }
  }
  EXPECT_EQ((*w.pager->page(1).value())[100], 13);  // back to one leaf
  EXPECT_EQ(w.pager->header().freelist_count + 1, w.pager->page_count());  // all freed
}

TEST(BtreeWriteTest, SchemaNamesAreCheckedWhenCreating) {
  TempDir dir;
  Writer w(dir.file("names.db"));
  require_ok(btree::create_table_in_schema(*w.pager, "t", kCreateT).status(), "create");
  EXPECT_EQ(btree::create_table_in_schema(*w.pager, "T", "CREATE TABLE T(x)").status().code(),
            StatusCode::kConstraint);
  EXPECT_EQ(btree::create_table_in_schema(*w.pager, "sqlite_mine", "CREATE TABLE sqlite_mine(x)").status().code(),
            StatusCode::kMisuse);
  EXPECT_EQ(btree::drop_table_in_schema(*w.pager, "missing").code(), StatusCode::kNotFound);
  EXPECT_EQ(w.pager->initialize(1000).code(), StatusCode::kMisuse);
}

// Page 1 may be an interior root with no cells and only a right child
// (SQLite leaves it so when the child does not fit beside the header).
// Deleting the child's last row leaves an empty leaf root, as SQLite would.
TEST(BtreeWriteTest, AnEmptyInteriorPageOneLosingItsLastRowBecomesALeaf) {
  TempDir dir;
  const std::string path = dir.file("emptyroot.db");
  const std::uint32_t size = 512;
  std::vector<std::uint8_t> image(2 * size, 0);
  sqlite_format::DatabaseHeader h = sqlite_format::new_database_header(size, 0);
  h.page_count = 2;
  const auto header = sqlite_format::encode_header(h);
  std::copy(header.begin(), header.end(), image.begin());
  image[100] = 5;                                    // interior, no cells
  sqlite_format::put_be(size, 2, image.data() + 105);  // empty content area
  sqlite_format::put_be(2, 4, image.data() + 108);     // right child: page 2
  // Page 2: a leaf with one sqlite_schema-shaped row (rowid 1).
  const std::string record = sqlite_format::encode_record(
      {Value::of_text("table"), Value::of_text("x"), Value::of_text("x"), Value::of_integer(0),
       Value::of_text("CREATE TABLE x(a)")});
  std::vector<std::uint8_t> cell = {static_cast<std::uint8_t>(record.size()), 1};
  cell.insert(cell.end(), record.begin(), record.end());
  std::uint8_t* leaf = image.data() + size;
  leaf[0] = 13;
  sqlite_format::put_be(1, 2, leaf + 3);
  sqlite_format::put_be(size - cell.size(), 2, leaf + 5);
  sqlite_format::put_be(size - cell.size(), 2, leaf + 8);
  std::copy(cell.begin(), cell.end(), leaf + size - cell.size());
  {
    OsVfs vfs;
    auto file = std::move(vfs.open(path, {true, false})).value();
    ASSERT_TRUE(file->write_at(0, ByteView(image.data(), image.size())).ok());
  }
  Writer w(path);
  ASSERT_TRUE(btree::delete_row(*w.pager, 1, 1).value());
  EXPECT_EQ((*w.pager->page(1).value())[100], 13);
  require_ok(w.pager->flush(), "flush");
  OracleDb db(path);
  EXPECT_EQ(db.query("SELECT count(*) FROM sqlite_schema").at(0).at(0), "0");
}

// A damaged overflow chain never puts a page that is in use on the freelist.
TEST(BtreeWriteTest, ADamagedOverflowChainFreesNothing) {
  TempDir dir;
  const std::string path = dir.file("chain.db");
  PageNumber root = 0;
  PageNumber first_overflow = 0;
  {
    Writer w(path);
    require_ok(w.pager->initialize(1024), "initialize");
    root = btree::create_table_in_schema(*w.pager, "t", kCreateT).value();
    require_ok(btree::insert_row(*w.pager, root, 1, view(row_record(value_for(1, 5000)))), "insert");
    require_ok(w.pager->flush(), "flush");
    const btree::Page page = btree::read_page(*w.pager, root).value();
    first_overflow = btree::read_cell(page, 0, w.pager->usable_size()).value().first_overflow;
  }
  // The second overflow page now points back to the first: a loop.
  std::vector<unsigned char> back(4);
  sqlite_format::put_be(first_overflow, 4, back.data());
  test_support::overwrite_file(path, std::size_t{first_overflow} * 1024, back);
  Writer w(path);
  const std::uint32_t free_before = w.pager->header().freelist_count;
  EXPECT_EQ(btree::delete_row(*w.pager, root, 1).status().code(), StatusCode::kCorrupt);
  EXPECT_EQ(w.pager->header().freelist_count, free_before);
  w.pager->discard();
}

// Random inserts, updates and deletes against a reference map, on small
// and default pages, flushed and checked by SQLite along the way.
// SQLITE_MT_SEED replays one seed.
TEST(BtreeWriteTest, RandomChangesMatchTheReferenceModel) {
  TempDir dir;
  std::uint64_t first = 1;
  std::uint64_t count = 6;
  const std::string variable = test_support::seed_variable();
  if (!variable.empty()) {
    std::string error;
    const std::optional<std::uint64_t> seed = test_support::parse_seed(variable, &error);
    ASSERT_TRUE(seed.has_value()) << error;
    first = *seed;
    count = 1;
  }
  for (std::uint64_t seed = first; seed < first + count; ++seed) {
    const std::uint32_t page_size = seed % 2 == 0 ? 512 : 4096;
    SCOPED_TRACE("seed " + std::to_string(seed) + ", page size " + std::to_string(page_size));
    const std::string path = dir.file("random" + std::to_string(seed) + ".db");
    std::mt19937_64 rng(seed);
    std::map<std::int64_t, std::string> model;
    Writer w(path);
    require_ok(w.pager->initialize(page_size), "initialize");
    const PageNumber root = btree::create_table_in_schema(*w.pager, "t", kCreateT).value();
    for (int step = 1; step <= 3000; ++step) {
      const std::int64_t rowid = static_cast<std::int64_t>(rng() % 700) - 50;  // negatives too
      const int op = static_cast<int>(rng() % 10);
      if (op < 6) {
        const std::size_t size = rng() % 20 == 0 ? 2000 + rng() % 6000 : rng() % 300;
        model[rowid] = value_for(rowid, size);
        require_ok(btree::insert_row(*w.pager, root, rowid, view(row_record(model[rowid]))), "insert");
      } else {
        const bool existed = btree::delete_row(*w.pager, root, rowid).value();
        EXPECT_EQ(existed, model.erase(rowid) == 1) << "step " << step;
      }
      if (step % 1000 == 0) {
        require_ok(w.pager->flush(), "flush");
        const SqliteView seen = sqlite_view(path);
        ASSERT_EQ(seen.integrity, "ok") << "step " << step;
        ASSERT_EQ(seen.rows, model) << "step " << step;
      }
    }
    // And our own reader agrees.
    std::map<std::int64_t, std::string> read;
    require_ok(btree::scan_table(*w.pager, root, [&](std::int64_t rowid, const std::string& payload) {
                 read[rowid] = sqlite_format::decode_record(
                                   reinterpret_cast<const std::uint8_t*>(payload.data()), payload.size())
                                   .value()[1].bytes;
                 return Status::Ok();
               }),
               "scan");
    EXPECT_EQ(read, model);
  }
}

// With trust_written_pages, the writer vouches for the pages it changes
// (M4.5-14): a leaf changed in place, or stored whole, is not checked again
// on the next read; and the pages it leaves are still ones SQLite accepts,
// with the reference model's rows.
TEST(BtreeWriteTest, TrustedWritesLeaveSoundPages) {
  TempDir dir;
  for (const bool trust : {true, false}) {
    SCOPED_TRACE(trust ? "trusted" : "checked");
    const std::string path = dir.file(trust ? "trusted.db" : "checked.db");
    PagerOptions options;
    options.trust_written_pages = trust;
    Writer w(path, options);
    require_ok(w.pager->initialize(1024), "initialize");
    const PageNumber root = btree::create_table_in_schema(*w.pager, "t", kCreateT).value();
    std::mt19937_64 rng(5);
    std::map<std::int64_t, std::string> model;
    for (int step = 1; step <= 2000; ++step) {
      const std::int64_t rowid = static_cast<std::int64_t>(rng() % 400);
      if (rng() % 4 != 0) {
        model[rowid] = value_for(rowid, rng() % 20 == 0 ? 1500 : rng() % 120);
        require_ok(btree::insert_row(*w.pager, root, rowid, view(row_record(model[rowid]))), "insert");
      } else {
        EXPECT_EQ(btree::delete_row(*w.pager, root, rowid).value(), model.erase(rowid) == 1);
      }
      if (step % 500 == 0) {
        require_ok(w.pager->flush(), "flush");
        const SqliteView seen = sqlite_view(path);
        ASSERT_EQ(seen.integrity, "ok") << step;
        ASSERT_EQ(seen.rows, model) << step;
      }
    }
    // The last leaf after a change through each path: read once more, it is
    // a checked hit only if the writer is trusted (and was checked then).
    const auto last_leaf = [&] {
      btree::Page page = btree::read_page(*w.pager, root).value();
      while (!page.is_leaf()) page = btree::read_page(*w.pager, page.right_child).value();
      return page.number;
    };
    const auto leaf_hit = [&](PageNumber leaf) {
      const std::size_t before = w.pager->cache_stats().checked_hits;
      EXPECT_TRUE(btree::read_page(*w.pager, leaf).ok());
      return w.pager->cache_stats().checked_hits - before;
    };
    // The last leaf is found (and read) before each change, and read once
    // after it: modify() took its mark, so only the writer's vouching brings
    // it back.
    require_ok(btree::insert_row(*w.pager, root, 1001, view(row_record(value_for(1001, 2000)))), "overflow row");
    PageNumber leaf = last_leaf();
    require_ok(btree::insert_row(*w.pager, root, 1000, view(row_record("x"))), "in place");
    EXPECT_EQ(leaf_hit(leaf), trust ? 1u : 0u) << "a cell placed in place";
    leaf = last_leaf();
    require_ok(btree::insert_row(*w.pager, root, 1000, view(row_record("z"))), "same size");
    EXPECT_EQ(leaf_hit(leaf), trust ? 1u : 0u) << "a cell written over";
    leaf = last_leaf();
    ASSERT_TRUE(btree::delete_row(*w.pager, root, 1000).value());
    EXPECT_EQ(leaf_hit(leaf), trust ? 1u : 0u) << "a cell removed";
    leaf = last_leaf();
    require_ok(btree::insert_row(*w.pager, root, 1001, view(row_record(value_for(1002, 2000)))), "general");
    ASSERT_EQ(last_leaf(), leaf);  // no split: the old row's room took the new one
    leaf = last_leaf();
    require_ok(btree::insert_row(*w.pager, root, 1001, view(row_record(value_for(1003, 2000)))), "general");
    EXPECT_EQ(leaf_hit(leaf), trust ? 1u : 0u) << "a page stored whole (an overflow row replaced)";
    require_ok(w.pager->flush(), "flush");
    const SqliteView seen = sqlite_view(path);
    EXPECT_EQ(seen.integrity, "ok");
  }
}

// An interior table cell whose key a file stores in a longer varint than
// the shortest (SQLite reads it so) keeps its bytes when its page is
// rewritten (M4.5-14's review: the cell was cut to the shortest length, so
// a rebuilt page overlapped its cells).
TEST(BtreeWriteTest, ALongKeyVarintSurvivesARewrittenInteriorPage) {
  TempDir dir;
  const std::string path = dir.file("longkey.db");
  {
    OracleDb db(path);
    db.exec("PRAGMA page_size=1024; CREATE TABLE t(a INTEGER PRIMARY KEY, b TEXT);"
            "WITH RECURSIVE n(i) AS (SELECT 1 UNION ALL SELECT i + 1 FROM n WHERE i < 60)"
            " INSERT INTO t SELECT i, printf('%050d', i) FROM n;");
  }
  PageNumber root = 0;
  std::vector<std::pair<PageNumber, std::int64_t>> cells;
  PageNumber right = 0;
  {
    Writer w(path);
    root = btree_table(*w.pager, "t").root;
    const btree::Page page = btree::read_page(*w.pager, root).value();
    ASSERT_FALSE(page.is_leaf());
    for (std::uint16_t i = 0; i < page.cell_count; ++i) {
      const btree::Cell cell = btree::read_cell(page, i, w.pager->usable_size()).value();
      cells.emplace_back(cell.left_child, cell.rowid);
    }
    right = page.right_child;
  }
  ASSERT_GE(cells.size(), 2u);
  // The root again, each key in a 2-byte varint (0x80 | high bits, low 7 bits).
  std::vector<unsigned char> image(1024, 0);
  image[0] = 5;
  sqlite_format::put_be(cells.size(), 2, image.data() + 3);
  sqlite_format::put_be(right, 4, image.data() + 8);
  std::size_t content = 1024;
  for (std::size_t i = 0; i < cells.size(); ++i) {
    ASSERT_LT(cells[i].second, 128);
    content -= 6;
    sqlite_format::put_be(cells[i].first, 4, image.data() + content);
    image[content + 4] = 0x80;
    image[content + 5] = static_cast<unsigned char>(cells[i].second);
    sqlite_format::put_be(content, 2, image.data() + 12 + 2 * i);
  }
  sqlite_format::put_be(content, 2, image.data() + 5);
  test_support::overwrite_file(path, std::size_t{root - 1} * 1024, image);
  ASSERT_EQ(sqlite_view(path).integrity, "ok");  // SQLite reads it

  PagerOptions trusted;
  trusted.trust_written_pages = true;
  std::map<std::int64_t, std::string> model = sqlite_view(path).rows;
  {
    Writer w(path, trusted);
    // Enough rows at the end to split the last leaf: the root is rewritten.
    for (std::int64_t rowid = 61; rowid <= 120; ++rowid) {
      model[rowid] = value_for(rowid, 50);
      require_ok(btree::insert_row(*w.pager, root, rowid, view(row_record(model[rowid]))), "insert");
    }
    require_ok(w.pager->flush(), "flush");
  }
  Writer check(path);  // checked from the file again
  ASSERT_TRUE(btree::read_page(*check.pager, root).ok());
  const SqliteView seen = sqlite_view(path);
  EXPECT_EQ(seen.integrity, "ok");
  EXPECT_EQ(seen.rows, model);
}

// Dropping a tree frees every page it used, overflow pages included.
TEST(BtreeWriteTest, DroppingATreeFreesAllItsPages) {
  TempDir dir;
  const std::string path = dir.file("drop.db");
  Writer w(path);
  require_ok(w.pager->initialize(1024), "initialize");
  require_ok(btree::create_table_in_schema(*w.pager, "t", kCreateT).status(), "create");
  require_ok(w.pager->flush(), "flush");
  const PageNumber before = w.pager->page_count();
  const PageNumber root = btree::create_table(*w.pager).value();
  for (std::int64_t rowid = 1; rowid <= 300; ++rowid) {
    require_ok(btree::insert_row(*w.pager, root, rowid, view(row_record(value_for(rowid, rowid % 50 == 0 ? 5000 : 90)))),
               "insert");
  }
  const PageNumber used = w.pager->page_count() - before;
  require_ok(btree::drop_tree(*w.pager, root), "drop");
  EXPECT_EQ(w.pager->header().freelist_count, used);
  require_ok(w.pager->flush(), "flush");
  EXPECT_EQ(sqlite_view(path).integrity, "ok");
}

// discard() drops every change since the last flush.
TEST(BtreeWriteTest, DiscardDropsUnflushedChanges) {
  TempDir dir;
  const std::string path = dir.file("discard.db");
  Writer w(path);
  const PageNumber root = btree::create_table_in_schema(*w.pager, "t", kCreateT).value();
  require_ok(btree::insert_row(*w.pager, root, 1, view(row_record("kept"))), "insert");
  require_ok(w.pager->flush(), "flush");
  const PageNumber pages = w.pager->page_count();
  for (std::int64_t rowid = 2; rowid <= 500; ++rowid) {
    require_ok(btree::insert_row(*w.pager, root, rowid, view(row_record(value_for(rowid, 200)))), "insert");
  }
  const std::uint32_t cookie = w.pager->header().schema_cookie;
  const std::uint32_t free_pages = w.pager->header().freelist_count;
  require_ok(btree::create_table_in_schema(*w.pager, "u", "CREATE TABLE u(x)").status(), "create");
  for (std::int64_t rowid = 2; rowid <= 300; ++rowid) {
    ASSERT_TRUE(btree::delete_row(*w.pager, root, rowid).value());  // pages to the freelist
  }
  ASSERT_NE(w.pager->header().schema_cookie, cookie);
  ASSERT_TRUE(w.pager->has_changes());
  w.pager->discard();
  EXPECT_FALSE(w.pager->has_changes());
  EXPECT_EQ(w.pager->page_count(), pages);
  EXPECT_EQ(w.pager->header().schema_cookie, cookie);
  EXPECT_EQ(w.pager->header().freelist_count, free_pages);
  const SqliteView seen = sqlite_view(path);
  EXPECT_EQ(seen.integrity, "ok");
  EXPECT_EQ(seen.rows, (std::map<std::int64_t, std::string>{{1, "kept"}}));
}

// The header tells other readers what changed (spec §2): every flush bumps
// the change counter and keeps the page count valid; a schema change bumps
// the schema cookie, so SQLite connections reload their schema.
TEST(BtreeWriteTest, TheHeaderRecordsEveryChange) {
  TempDir dir;
  const std::string path = dir.file("header.db");
  Writer w(path);
  const PageNumber root = btree::create_table_in_schema(*w.pager, "t", kCreateT).value();
  require_ok(w.pager->flush(), "flush");
  const auto field = [&](std::size_t offset) {
    return test_support::read_be(test_support::read_file(path), offset, 4);
  };
  const std::uint64_t counter = field(24);
  const std::uint64_t cookie = field(40);
  EXPECT_EQ(field(92), counter);  // version-valid-for: the page count is valid
  EXPECT_EQ(field(96), Pager::kWriterVersion);
  require_ok(btree::insert_row(*w.pager, root, 1, view(row_record("x"))), "insert");
  require_ok(w.pager->flush(), "flush");
  EXPECT_EQ(field(24), counter + 1);
  EXPECT_EQ(field(92), counter + 1);
  EXPECT_EQ(field(40), cookie);  // rows only: schema unchanged
  EXPECT_EQ(field(28), w.pager->page_count());
  require_ok(btree::create_table_in_schema(*w.pager, "u", "CREATE TABLE u(x)").status(), "create");
  require_ok(w.pager->flush(), "flush");
  EXPECT_EQ(field(40), cookie + 1);
  EXPECT_EQ(field(24), counter + 2);
}

// A new page is never the lock-byte page: allocating past it skips it (a
// 1 GiB file on the real file system; sparse where the file system allows).
TEST(BtreeWriteTest, AllocationSkipsTheLockBytePage) {
  TempDir dir;
  const std::string path = dir.file("big.db");
  const std::uint32_t page_size = 65536;
  const PageNumber lock_page = sqlite_format::lock_byte_page(page_size);
  OsVfs vfs;
  auto file = std::move(vfs.open(path, {true, false})).value();
  sqlite_format::DatabaseHeader h = sqlite_format::new_database_header(page_size, 0);
  h.page_count = lock_page - 1;
  std::vector<std::uint8_t> page1(page_size, 0);
  const auto header = sqlite_format::encode_header(h);
  std::copy(header.begin(), header.end(), page1.begin());
  page1[100] = 13;
  ASSERT_TRUE(file->write_at(0, ByteView(page1.data(), page1.size())).ok());
  if (!file->truncate(std::uint64_t{lock_page - 1} * page_size).ok()) {
    GTEST_SKIP() << "cannot make a 1 GiB file here";
  }
  auto pager = std::move(Pager::open(*file)).value();
  EXPECT_EQ(pager->allocate().value(), lock_page + 1);
  EXPECT_EQ(pager->page_count(), lock_page + 1);
  pager->discard();
}

// Tables with indexes are written (M3-8b); a file with an index sqlite-mt
// cannot maintain (here an expression index) is read-only, as are files in
// other encodings; unknown tables are not written.
TEST(BtreeWriteTest, WhatMayNotBeWrittenIsRefused) {
  TempDir dir;
  const std::string indexed = dir.file("indexed.db");
  {
    OracleDb db(indexed);
    db.exec("CREATE TABLE t(a INTEGER PRIMARY KEY, b TEXT UNIQUE); CREATE TABLE u(x);");
  }
  {
    Writer w(indexed);
    EXPECT_TRUE(btree::table_is_writable(*w.pager, "t").ok());
    EXPECT_TRUE(btree::table_is_writable(*w.pager, "u").ok());
    EXPECT_EQ(btree::table_is_writable(*w.pager, "nope").code(), StatusCode::kNotFound);
  }
  {
    OracleDb db(indexed);
    db.exec("CREATE INDEX t_e ON t(b || 'x');");
  }
  {
    Writer w(indexed);
    EXPECT_EQ(btree::table_is_writable(*w.pager, "t").code(), StatusCode::kUnsupported);
    EXPECT_EQ(btree::table_is_writable(*w.pager, "u").code(), StatusCode::kUnsupported);
  }
  const std::string utf16 = dir.file("utf16.db");
  {
    OracleDb db(utf16);
    db.exec("PRAGMA encoding='UTF-16le'; CREATE TABLE u(x);");
  }
  Writer w(utf16);
  EXPECT_EQ(btree::table_is_writable(*w.pager, "u").code(), StatusCode::kUnsupported);
  EXPECT_EQ(w.pager->allocate().status().code(), StatusCode::kUnsupported);
  EXPECT_EQ(w.pager->modify(1).status().code(), StatusCode::kUnsupported);
}


// --- Format hardening (roadmap M3-8c) ---------------------------------------------

// SQLite gives every cell at least 4 bytes (fillInCell, cellSizePtr). A
// cell with an empty payload is 2 bytes plus 2 bytes of padding; rewriting
// its page must keep the padding, or SQLite finds cells overlapping.
TEST(BtreeWriteTest, CellsShorterThanFourBytesKeepTheirPadding) {
  TempDir dir;
  const std::string path = dir.file("padded.db");
  {
    OracleDb db(path);
    db.exec("PRAGMA page_size=1024; CREATE TABLE t(a); INSERT INTO t(rowid, a) VALUES (1, x'0102'), (2, 2), (3, 3);");
  }
  const PageNumber root = 2;  // t's root, a leaf, in a new database
  // Row 1's cell (6 bytes: sizes, then the record 02 10 01 02) becomes an
  // empty payload: 2 bytes, padded to 4, and 2 bytes of fragmentation.
  const std::vector<unsigned char> file = test_support::read_file(path);
  const std::size_t page = std::size_t{root - 1} * 1024;
  const std::size_t cell = test_support::read_be(file, page + 8, 2);
  ASSERT_EQ(file[page + cell], 4u);  // payload size 4
  test_support::overwrite_file(path, page + cell, {0x00, 0x01, 0x00, 0x00});
  test_support::overwrite_file(path, page + 7, {static_cast<unsigned char>(file[page + 7] + 2)});
  {
    OracleDb db(path);
    ASSERT_EQ(db.integrity_check(), "ok");  // a page SQLite accepts
  }
  {
    Writer w(path);
    require_ok(btree::insert_row(*w.pager, root, 4, view(row_record("four"))), "insert");
    require_ok(w.pager->flush(), "flush");
    OracleDb db(path);
    EXPECT_EQ(db.integrity_check(), "ok");
    EXPECT_EQ(db.query("SELECT a IS NULL FROM t WHERE rowid = 1").at(0).at(0), "1");  // the empty record
    EXPECT_EQ(db.query("SELECT count(*) FROM t").at(0).at(0), "4");
  }
  // sqlite-mt also reads the row (no columns, so a is NULL): an index over
  // it is built, and the row can be deleted.
  Writer w(path);
  require_ok(btree::create_index_in_schema(*w.pager, "t_a", "t", "CREATE INDEX t_a ON t(a)").status(), "index");
  const TableDefinition t = btree_table(*w.pager, "t");
  ASSERT_TRUE(btree::erase_row(*w.pager, t, 1).value());
  require_ok(w.pager->flush(), "flush");
  OracleDb db(path);
  EXPECT_EQ(db.integrity_check(), "ok");
  EXPECT_EQ(db.query("SELECT count(*) FROM t").at(0).at(0), "3");
}

// Where each row's cell sits on a leaf, and the leaf's freeblocks
// (offset, size) and fragment count.
struct LeafLayout {
  std::map<std::int64_t, std::size_t> cells;
  std::vector<std::pair<std::size_t, std::size_t>> freeblocks;
  std::size_t content = 0;
  unsigned fragments = 0;
};
LeafLayout leaf_layout(Pager& pager, PageNumber number) {
  const btree::Page page = btree::read_page(pager, number).value();
  EXPECT_TRUE(page.is_leaf());
  const std::uint8_t* base = page.bytes->data();
  const std::uint8_t* header = base + page.header_offset;
  LeafLayout layout;
  for (std::uint16_t i = 0; i < page.cell_count; ++i) {
    const std::int64_t rowid = btree::read_cell(page, i, pager.usable_size()).value().rowid;
    layout.cells[rowid] = sqlite_format::get_be(header + 8 + 2 * std::size_t{i}, 2);
  }
  for (std::size_t block = sqlite_format::get_be(header + 1, 2); block != 0;
       block = sqlite_format::get_be(base + block, 2)) {
    layout.freeblocks.emplace_back(block, sqlite_format::get_be(base + block + 2, 2));
  }
  layout.content = sqlite_format::get_be(header + 5, 2);
  layout.fragments = header[7];
  return layout;
}

// A row inserted, replaced or deleted changes only its own cell: the other
// cells stay where they are, a deleted cell becomes a freeblock (merged with
// freeblocks next to it), and one at the start of the content area widens
// the gap instead (M4.5-10, as SQLite's insertCell and dropCell).
TEST(BtreeWriteTest, ChangesInALeafMoveNoOtherCell) {
  TempDir dir;
  const std::string path = dir.file("inplace.db");
  Writer w(path);
  require_ok(w.pager->initialize(4096), "initialize");
  const PageNumber root = btree::create_table_in_schema(*w.pager, "t", kCreateT).value();
  std::map<std::int64_t, std::string> model;
  const auto put = [&](std::int64_t rowid, std::size_t size) {
    model[rowid] = value_for(rowid, size);
    require_ok(btree::insert_row(*w.pager, root, rowid, view(row_record(model[rowid]))), "insert");
  };
  const auto erase = [&](std::int64_t rowid) {
    ASSERT_TRUE(btree::delete_row(*w.pager, root, rowid).value());
    model.erase(rowid);
  };
  for (std::int64_t rowid = 1; rowid <= 9; ++rowid) {
    if (rowid != 5) put(rowid, 40);
  }
  require_ok(w.pager->flush(), "flush");
  const LeafLayout before = leaf_layout(*w.pager, root);
  const std::size_t size = before.cells.at(2) - before.cells.at(3);  // cells of one size, one after another
  ASSERT_GT(size, 40u);

  put(5, 40);  // in the middle of the rowids, at the low end of the content area
  LeafLayout now = leaf_layout(*w.pager, root);
  for (const auto& cell : before.cells) EXPECT_EQ(now.cells.at(cell.first), cell.second) << cell.first;
  EXPECT_EQ(now.cells.at(5), before.content - size);
  EXPECT_TRUE(now.freeblocks.empty());

  erase(3);
  now = leaf_layout(*w.pager, root);
  ASSERT_EQ(now.freeblocks.size(), 1u);
  EXPECT_EQ(now.freeblocks[0], std::make_pair(before.cells.at(3), size));
  erase(2);  // just above 3's block: joins it
  erase(4);  // just below: takes it in
  now = leaf_layout(*w.pager, root);
  ASSERT_EQ(now.freeblocks.size(), 1u);
  EXPECT_EQ(now.freeblocks[0], std::make_pair(before.cells.at(4), 3 * size));
  for (const std::int64_t rowid : {1, 6, 7, 8, 9}) EXPECT_EQ(now.cells.at(rowid), before.cells.at(rowid)) << rowid;

  const std::size_t content = now.content;
  erase(5);  // the cell at the start of the content area: the gap widens
  now = leaf_layout(*w.pager, root);
  EXPECT_EQ(now.content, content + size);
  EXPECT_EQ(now.freeblocks.size(), 1u);

  // A replacement of the same size, other bytes: written over the old cell.
  // (Removed and placed again, row 9's cell, at the start of the content
  // area, would widen the gap and come back from the end of rows 2 to 4's
  // freeblock instead.)
  model[9] = std::string(40, 'z');
  require_ok(btree::insert_row(*w.pager, root, 9, view(row_record(model[9]))), "replace");
  now = leaf_layout(*w.pager, root);
  EXPECT_EQ(now.cells.at(9), before.cells.at(9));
  EXPECT_EQ(now.content, content + size);
  ASSERT_EQ(now.freeblocks.size(), 1u);
  EXPECT_EQ(now.freeblocks[0], std::make_pair(before.cells.at(4), 3 * size));

  // A larger replacement: the old cell becomes a freeblock (too small for the
  // new one), and the new cell comes from the end of the first freeblock that
  // fits, rows 2 to 4's (as SQLite's pageFindSlot), not from the gap.
  put(7, 80);
  now = leaf_layout(*w.pager, root);
  ASSERT_EQ(now.freeblocks.size(), 2u);
  EXPECT_EQ(now.freeblocks[0], std::make_pair(before.cells.at(7), size));
  const std::size_t grown = now.freeblocks[1].second;  // what rows 2 to 4's block kept
  EXPECT_EQ(now.freeblocks[1].first, before.cells.at(4));
  EXPECT_EQ(now.cells.at(7), before.cells.at(4) + grown);
  EXPECT_EQ(now.content, content + size);  // the gap untouched
  for (const std::int64_t rowid : {1, 6, 8, 9}) EXPECT_EQ(now.cells.at(rowid), before.cells.at(rowid)) << rowid;

  require_ok(w.pager->flush(), "flush");
  const SqliteView seen = sqlite_view(path);
  EXPECT_EQ(seen.integrity, "ok");
  EXPECT_EQ(seen.rows, model);
}

// A page SQLite wrote: rows 1 to 6 of one size, row 3 deleted and written
// again `shorter` bytes shorter, which SQLite puts in the freeblock row 3
// left, counting the bytes left over as a fragment.
std::string fragmented_database(const TempDir& dir, const std::string& name, std::size_t shorter) {
  const std::string path = dir.file(name);
  const std::string forty(40, 'x');
  OracleDb db(path);
  db.exec(std::string(kCreateT) + ";");
  for (int rowid = 1; rowid <= 6; ++rowid) {
    db.exec("INSERT INTO t VALUES (" + std::to_string(rowid) + ", '" + forty + "')");
  }
  db.exec("DELETE FROM t WHERE a = 3; INSERT INTO t VALUES (3, '" + forty.substr(shorter) + "')");
  return path;
}

// Freeing the cells on both sides of a fragment takes it back into one
// freeblock, in either order (the block before it joins, or the block after
// it is taken in), for fragments of 2 and 3 bytes (3 is the most SQLite's
// freeSpace absorbs), as SQLite's freeSpace does.
TEST(BtreeWriteTest, FreeingNextToAFragmentTakesItBack) {
  TempDir dir;
  for (const std::size_t shorter : {std::size_t{2}, std::size_t{3}}) {
    for (const bool row_3_first : {true, false}) {
      SCOPED_TRACE("fragment " + std::to_string(shorter) + (row_3_first ? ", row 3 first" : ", row 2 first"));
      const std::string path = fragmented_database(
          dir, "fragment" + std::to_string(shorter) + (row_3_first ? "a" : "b") + ".db", shorter);
      Writer w(path);
      const PageNumber root = btree_table(*w.pager, "t").root;
      const LeafLayout before = leaf_layout(*w.pager, root);
      ASSERT_EQ(before.fragments, shorter);
      ASSERT_TRUE(before.freeblocks.empty());
      const std::size_t size = before.cells.at(1) - before.cells.at(2);
      ASSERT_EQ(before.cells.at(3), before.cells.at(2) - size);  // in row 3's old place

      ASSERT_TRUE(btree::delete_row(*w.pager, root, row_3_first ? 3 : 2).value());
      LeafLayout now = leaf_layout(*w.pager, root);
      ASSERT_EQ(now.freeblocks.size(), 1u);
      EXPECT_EQ(now.freeblocks[0], row_3_first ? std::make_pair(before.cells.at(3), size - shorter)
                                               : std::make_pair(before.cells.at(2), size));
      EXPECT_EQ(now.fragments, shorter);
      ASSERT_TRUE(btree::delete_row(*w.pager, root, row_3_first ? 2 : 3).value());
      now = leaf_layout(*w.pager, root);
      ASSERT_EQ(now.freeblocks.size(), 1u);
      EXPECT_EQ(now.freeblocks[0], std::make_pair(before.cells.at(3), 2 * size));
      EXPECT_EQ(now.fragments, 0u);

      require_ok(w.pager->flush(), "flush");
      const SqliteView seen = sqlite_view(path);
      EXPECT_EQ(seen.integrity, "ok");
      EXPECT_EQ(seen.rows.size(), 4u);
      EXPECT_EQ(seen.rows.count(2) + seen.rows.count(3), 0u);
    }
  }
}

// A page SQLite wrote: rows 1 to 6 of 40 characters, then `deleted` gone
// (SQLite leaves their cells as freeblocks, merged where they touch).
std::string database_with_freeblocks(const TempDir& dir, const std::string& name, const std::string& deleted) {
  const std::string path = dir.file(name);
  OracleDb db(path);
  db.exec(std::string(kCreateT) + ";");
  for (int rowid = 1; rowid <= 6; ++rowid) {
    db.exec("INSERT INTO t VALUES (" + std::to_string(rowid) + ", '" + std::string(40, 'x') + "')");
  }
  db.exec("DELETE FROM t WHERE a IN (" + deleted + ")");
  return path;
}

// A new row takes its space from a freeblock before the gap (SQLite's
// allocateSpace and pageFindSlot): from the end of the block; a block left
// with 3 bytes or less leaves the list and the rest counts as fragment
// bytes, unless the page already counts more than 57 (it may hold at most
// 60), when the row goes to the gap and the block stays.
TEST(BtreeWriteTest, AnInsertTakesAFreeblockBeforeTheGap) {
  struct Case {
    std::size_t length;     // of the new row's text (40 fills the block exactly)
    unsigned fragments;     // the page's count before, written into its header
    bool takes_block;       // the cell goes to the block (else to the gap)
  };
  const Case cases[] = {{30, 0, true}, {36, 0, true}, {37, 0, true}, {38, 0, true}, {38, 57, true}, {38, 58, false}};
  TempDir dir;
  int n = 0;
  for (const Case& c : cases) {
    SCOPED_TRACE("text " + std::to_string(c.length) + ", fragments " + std::to_string(c.fragments));
    const std::string path = database_with_freeblocks(dir, "freeblock" + std::to_string(n++) + ".db", "3");
    PageNumber root = 0;
    {
      Writer w(path);
      root = btree_table(*w.pager, "t").root;
    }
    if (c.fragments != 0) {
      test_support::overwrite_file(path, std::size_t{root - 1} * 4096 + 7, {static_cast<unsigned char>(c.fragments)});
    }
    Writer w(path);
    const LeafLayout before = leaf_layout(*w.pager, root);
    ASSERT_EQ(before.freeblocks.size(), 1u);
    const std::size_t block = before.freeblocks[0].first;
    const std::size_t block_size = before.freeblocks[0].second;
    const std::size_t left = 40 - c.length;  // the cell is that much shorter than the block
    require_ok(btree::insert_row(*w.pager, root, 10, view(row_record(std::string(c.length, 'y')))), "insert");
    const LeafLayout now = leaf_layout(*w.pager, root);
    if (!c.takes_block) {
      EXPECT_EQ(now.freeblocks, before.freeblocks);
      EXPECT_LT(now.cells.at(10), before.content);
      EXPECT_EQ(now.fragments, c.fragments);
    } else if (left >= 4) {  // the block stays, smaller; the cell at its end
      ASSERT_EQ(now.freeblocks.size(), 1u);
      EXPECT_EQ(now.freeblocks[0], std::make_pair(block, left));
      EXPECT_EQ(now.cells.at(10), block + left);
      EXPECT_EQ(now.fragments, c.fragments);
      EXPECT_EQ(now.content, before.content);
    } else {  // the whole block: the cell, then `left` fragment bytes
      EXPECT_TRUE(now.freeblocks.empty());
      EXPECT_EQ(now.cells.at(10), block);
      EXPECT_EQ(now.cells.at(2) - block, block_size);
      EXPECT_EQ(now.fragments, c.fragments + left);
      EXPECT_EQ(now.content, before.content);
    }
    if (c.fragments == 0) {  // the others count fragment bytes the page does not have
      require_ok(w.pager->flush(), "flush");
      const SqliteView seen = sqlite_view(path);
      EXPECT_EQ(seen.integrity, "ok");
      EXPECT_EQ(seen.rows.size(), 6u);
    }
  }
}

// The first freeblock that fits is used, not the best fitting one: rows 4
// and 5 leave a block of two cells, first in the list (lower offset); row 2
// one of a cell, closer in size to the new row.
TEST(BtreeWriteTest, AnInsertTakesTheFirstFreeblockThatFits) {
  TempDir dir;
  const std::string path = database_with_freeblocks(dir, "firstfit.db", "2, 4, 5");
  Writer w(path);
  const PageNumber root = btree_table(*w.pager, "t").root;
  const LeafLayout before = leaf_layout(*w.pager, root);
  ASSERT_EQ(before.freeblocks.size(), 2u);
  ASSERT_GT(before.freeblocks[0].second, before.freeblocks[1].second);
  require_ok(btree::insert_row(*w.pager, root, 10, view(row_record(std::string(30, 'y')))), "insert");
  const LeafLayout now = leaf_layout(*w.pager, root);
  ASSERT_EQ(now.freeblocks.size(), 2u);
  EXPECT_EQ(now.freeblocks[1], before.freeblocks[1]);
  EXPECT_EQ(now.freeblocks[0].first, before.freeblocks[0].first);
  EXPECT_EQ(now.cells.at(10), before.freeblocks[0].first + now.freeblocks[0].second);
  require_ok(w.pager->flush(), "flush");
  EXPECT_EQ(sqlite_view(path).integrity, "ok");
}

// A replacement that no longer fits its full leaf: the old cell is removed
// in place, and the general path inserts the new one into the page without
// it (here splitting the root). The row is there once, with its new value.
TEST(BtreeWriteTest, AGrownRowOnAFullLeafGoesThroughTheGeneralPath) {
  TempDir dir;
  const std::string path = dir.file("full.db");
  Writer w(path);
  require_ok(w.pager->initialize(4096), "initialize");
  const PageNumber root = btree::create_table_in_schema(*w.pager, "t", kCreateT).value();
  std::map<std::int64_t, std::string> model;
  for (std::int64_t rowid = 1;; ++rowid) {
    model[rowid] = value_for(rowid, 100);
    require_ok(btree::insert_row(*w.pager, root, rowid, view(row_record(model[rowid]))), "insert");
    const btree::Page page = btree::read_page(*w.pager, root).value();
    ASSERT_TRUE(page.is_leaf());
    const LeafLayout layout = leaf_layout(*w.pager, root);
    if (layout.content - (8 + 2 * layout.cells.size()) < 150) break;  // nearly full
  }
  const LeafLayout full = leaf_layout(*w.pager, root);
  ASSERT_TRUE(full.freeblocks.empty());
  model[1] = value_for(1, 400);  // more than the freed cell and the gap together
  require_ok(btree::insert_row(*w.pager, root, 1, view(row_record(model[1]))), "replace");
  EXPECT_FALSE(btree::read_page(*w.pager, root).value().is_leaf());  // split
  require_ok(w.pager->flush(), "flush");
  const SqliteView seen = sqlite_view(path);
  EXPECT_EQ(seen.integrity, "ok");
  EXPECT_EQ(seen.rows, model);
}

// A row with an overflow chain replaced by one without: the chain's pages go
// to the freelist once.
TEST(BtreeWriteTest, ReplacingAnOverflowRowFreesItsChainOnce) {
  TempDir dir;
  const std::string path = dir.file("chain.db");
  Writer w(path);
  require_ok(w.pager->initialize(4096), "initialize");
  const PageNumber root = btree::create_table_in_schema(*w.pager, "t", kCreateT).value();
  for (std::int64_t rowid = 1; rowid <= 5; ++rowid) {
    require_ok(btree::insert_row(*w.pager, root, rowid, view(row_record(value_for(rowid, 50)))), "insert");
  }
  require_ok(btree::insert_row(*w.pager, root, 3, view(row_record(value_for(3, 20000)))), "overflow");
  require_ok(w.pager->flush(), "flush");
  const std::uint64_t free_before = sqlite_format::get_be(w.pager->page(1).value()->data() + 36, 4);
  require_ok(btree::insert_row(*w.pager, root, 3, view(row_record(value_for(3, 60)))), "replace");
  require_ok(w.pager->flush(), "flush");
  const std::uint64_t free_after = sqlite_format::get_be(w.pager->page(1).value()->data() + 36, 4);
  const std::size_t payload = row_record(value_for(3, 20000)).size();
  const std::size_t local = btree::local_payload_size(payload, 4096, true);
  const std::size_t chain = (payload - local + 4091) / 4092;  // 4,092 bytes an overflow page
  ASSERT_GT(chain, 1u);
  EXPECT_EQ(free_after - free_before, chain);
  const SqliteView seen = sqlite_view(path);
  EXPECT_EQ(seen.integrity, "ok");
  EXPECT_EQ(seen.rows.at(3), value_for(3, 60));
}

// A page whose header counts fewer fragment bytes than freeing finds is
// damaged: the delete reports CORRUPT, as SQLite's freeSpace does.
TEST(BtreeWriteTest, AnUndercountedFragmentIsCorrupt) {
  TempDir dir;
  const std::string path = fragmented_database(dir, "undercount.db", 2);
  PageNumber root = 0;
  {
    Writer w(path);
    root = btree_table(*w.pager, "t").root;
  }
  test_support::overwrite_file(path, std::size_t{root - 1} * 4096 + 7, {0});  // 2 fragment bytes, counted 0
  Writer w(path);
  ASSERT_TRUE(btree::delete_row(*w.pager, root, 3).value());
  const Result<bool> deleted = btree::delete_row(*w.pager, root, 2);
  EXPECT_EQ(deleted.status().code(), StatusCode::kCorrupt);
}

// Freed bytes are zeroed: a deleted row's text, and the old text of a
// replaced row, are not left on the page.
TEST(BtreeWriteTest, ADeletedRowLeavesNoBytesBehind) {
  TempDir dir;
  const std::string path = dir.file("zeroed.db");
  {
    Writer w(path);
    require_ok(w.pager->initialize(4096), "initialize");
    const PageNumber root = btree::create_table_in_schema(*w.pager, "t", kCreateT).value();
    require_ok(btree::insert_row(*w.pager, root, 1, view(row_record("old-text-of-row-one"))), "insert");
    require_ok(btree::insert_row(*w.pager, root, 2, view(row_record("secret-to-forget"))), "insert");
    require_ok(btree::insert_row(*w.pager, root, 3, view(row_record("keep-this-row"))), "insert");
    require_ok(w.pager->flush(), "flush");
    ASSERT_TRUE(btree::delete_row(*w.pager, root, 2).value());
    // Row 1's cell is not at the start of the content area: freed, it joins
    // row 2's freeblock, and the shorter new cell comes from that block's end.
    require_ok(btree::insert_row(*w.pager, root, 1, view(row_record("new-one"))), "replace");
    require_ok(w.pager->flush(), "flush");
  }
  const std::vector<unsigned char> file = test_support::read_file(path);
  const std::string bytes(file.begin(), file.end());
  EXPECT_EQ(bytes.find("secret-to-forget"), std::string::npos);
  EXPECT_EQ(bytes.find("old-text-of-row-one"), std::string::npos);
  EXPECT_NE(bytes.find("keep-this-row"), std::string::npos);
  EXPECT_NE(bytes.find("new-one"), std::string::npos);
  EXPECT_EQ(sqlite_view(path).integrity, "ok");
}

// A page holding many short (padded) cells is split by their padded size:
// counting them without padding would overfill a page.
TEST(BtreeWriteTest, ShortCellsAreSplitByTheirPaddedSize) {
  TempDir dir;
  const std::string path = dir.file("short.db");
  {
    OracleDb db(path);
    db.exec("PRAGMA page_size=1024; CREATE TABLE t(a);"
            "WITH RECURSIVE n(i) AS (SELECT 1 UNION ALL SELECT i + 1 FROM n WHERE i < 100)"
            " INSERT INTO t(rowid, a) SELECT i, x'0102' FROM n;");
  }
  // Every cell (6 bytes) becomes an empty payload: 2 bytes, padded to 4,
  // and 2 bytes of fragmentation each.
  const PageNumber root = 2;
  const std::size_t page = std::size_t{root - 1} * 1024;
  std::vector<unsigned char> file = test_support::read_file(path);
  const std::size_t cells = test_support::read_be(file, page + 3, 2);
  ASSERT_EQ(cells, 100u);  // all on the root leaf
  for (std::size_t i = 0; i < cells; ++i) {
    const std::size_t cell = test_support::read_be(file, page + 8 + 2 * i, 2);
    test_support::overwrite_file(path, page + cell, {0x00, static_cast<unsigned char>(i + 1), 0x00, 0x00});
  }
  test_support::overwrite_file(path, page + 7, {200});
  {
    OracleDb db(path);
    ASSERT_EQ(db.integrity_check(), "ok");
  }
  Writer w(path);
  for (std::int64_t rowid = 101; rowid <= 160; ++rowid) {
    require_ok(btree::insert_row(*w.pager, root, rowid, view(row_record(value_for(rowid, 40)))), "insert");
  }
  require_ok(w.pager->flush(), "flush");
  OracleDb db(path);
  EXPECT_EQ(db.integrity_check(), "ok");
  EXPECT_EQ(db.query("SELECT count(*) FROM t").at(0).at(0), "160");
}

// A row's payload must be a record SQLite accepts: its integrity check
// reports a header size below 2 (no columns) as "Bad cell header size".
TEST(BtreeWriteTest, PayloadsThatAreNotRecordsAreRefused) {
  TempDir dir;
  Writer w(dir.file("records.db"));
  require_ok(w.pager->initialize(1024), "initialize");
  const PageNumber root = btree::create_table(*w.pager).value();
  const std::string empty;
  const std::string no_columns(1, '\x01');
  const std::string header_only(1, '\x02');         // header size 2 in a 1-byte payload
  const std::string short_header("\x03\x01", 2);    // header size 3 in a 2-byte payload
  for (const std::string* payload : {&empty, &no_columns, &header_only, &short_header}) {
    EXPECT_EQ(btree::insert_row(*w.pager, root, 1, view(*payload)).code(), StatusCode::kMisuse);
  }
  require_ok(btree::insert_row(*w.pager, root, 1, view(row_record("x"))), "a record");
  w.pager->discard();
}

// Rows are limited to SQLite's SQLITE_MAX_LENGTH, so SQLite can read every
// row sqlite-mt writes (it reports SQLITE_TOOBIG above it).
TEST(BtreeWriteTest, RowsAreLimitedToSqlitesMaximumLength) {
  EXPECT_EQ(btree::kMaxRecordSize, 1000000000u);
  TempDir dir;
  Writer w(dir.file("limit.db"));
  require_ok(w.pager->initialize(1024), "initialize");
  const PageNumber root = btree::create_table(*w.pager).value();
  // A view one byte over the limit over a small buffer: the size is refused
  // before any byte past the record header is read.
  const std::string record = row_record("x");
  const ByteView too_big(reinterpret_cast<const std::uint8_t*>(record.data()), btree::kMaxRecordSize + 1);
  EXPECT_EQ(btree::insert_row(*w.pager, root, 1, too_big).code(), StatusCode::kLimitExceeded);
  w.pager->discard();
}

}  // namespace
}  // namespace sqlite_mt
