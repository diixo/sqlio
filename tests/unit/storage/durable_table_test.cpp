// Durable tables (roadmap M3-12a; ADR-0002 M3, ADR-0001): a table b-tree as
// the base of a VersionedTable. The latest committed version is on disk
// (SQLite reads it), older versions that open snapshots need stay in memory,
// and garbage collection hands keys back to the base without causing false
// conflicts.

#include "storage/durable_table.h"

#include "format/sqlite_codec.h"
#include "storage/btree.h"
#include "storage/rowid.h"
#include "storage/storage.h"
#include "support/sqlite_oracle.h"
#include "support/storage_test_util.h"
#include "transaction/transaction_manager.h"
#include "vfs/os_vfs.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <limits>
#include <map>
#include <memory>
#include <new>
#include <random>
#include <string>
#include <thread>
#include <vector>

namespace sqlite_mt {
namespace {

using sqlite_format::Value;
using test_support::OracleDb;
using test_support::TempDir;
using test_support::require_ok;

std::string record(const std::string& b) { return sqlite_format::encode_record({Value::null(), Value::of_text(b)}); }

std::string text_of(const std::string& payload) {
  const auto values = sqlite_format::decode_record(reinterpret_cast<const std::uint8_t*>(payload.data()), payload.size());
  if (!values.ok() || values.value().size() < 2) throw std::runtime_error("not a row record");
  return values.value()[1].bytes;
}

std::string key(std::int64_t rowid) { return encode_rowid(rowid); }

// A SQLite database with t(a INTEGER PRIMARY KEY, b TEXT) holding rows
// 1..rows as "v<i>", opened through open_storage.
struct Fixture {
  TempDir dir;
  std::string path;
  OsVfs vfs;
  Storage storage;
  std::unique_ptr<VersionedTable> t;
  TransactionManager manager;

  explicit Fixture(int rows = 300, const std::string& extra_sql = "") {
    path = dir.file("durable.db");
    {
      OracleDb db(path);
      db.exec("PRAGMA page_size=1024; CREATE TABLE t(a INTEGER PRIMARY KEY, b TEXT);"
              "WITH RECURSIVE n(i) AS (SELECT 1 UNION ALL SELECT i + 1 FROM n WHERE i < " + std::to_string(rows) +
              ") INSERT INTO t SELECT i, 'v' || i FROM n;" + extra_sql);
    }
    StorageOptions options;
    options.pager.autocheckpoint_frames = 0;
    storage = test_support::open_or_throw(vfs, path, options);
    t = open_durable_table(*storage.pager, "t").value();
  }
  // Makes everything committed so far durable (M3-12b does it at commit).
  void flush() { require_ok(storage.pager->flush(), "flush"); }
  // Commits and makes the commit durable before the next one.
  void commit(Transaction& txn) {
    require_ok(manager.commit(txn), "commit");
    flush();
  }
  std::string sqlite_value(std::int64_t rowid) {
    flush();
    const std::string copy = dir.file("copy" + std::to_string(++copies) + ".db");
    std::filesystem::copy_file(path, copy);
    if (std::filesystem::exists(path + "-wal")) std::filesystem::copy_file(path + "-wal", copy + "-wal");
    OracleDb db(copy);
    EXPECT_EQ(db.integrity_check(), "ok");
    const auto rows = db.query("SELECT b FROM t WHERE a = " + std::to_string(rowid));
    return rows.empty() ? "<none>" : rows.at(0).at(0);
  }
  int copies = 0;
  // A copy of the database (flushed first) for SQLite, which the storage's
  // exclusive lock keeps out of the original.
  std::string sqlite_copy() {
    flush();
    const std::string copy = dir.file("copy" + std::to_string(++copies) + ".db");
    std::filesystem::copy_file(path, copy);
    if (std::filesystem::exists(path + "-wal")) std::filesystem::copy_file(path + "-wal", copy + "-wal");
    return copy;
  }
};

std::string get_text(Transaction& txn, VersionedTable& t, std::int64_t rowid) {
  const Result<Lookup> found = txn.get(t, key(rowid));
  if (!found.ok()) throw std::runtime_error("get: " + found.status().to_string());
  return found.value().found ? text_of(found.value().value) : "<none>";
}

std::vector<std::pair<std::int64_t, std::string>> scan_all(Transaction& txn, VersionedTable& t, std::size_t batch) {
  std::vector<std::pair<std::int64_t, std::string>> rows;
  KeyRange range = KeyRange::all();
  for (;;) {
    const Result<VersionedTable::ScanBatch> b = txn.scan(t, range, batch);
    if (!b.ok()) throw std::runtime_error("scan: " + b.status().to_string());
    for (const auto& row : b.value().rows) rows.emplace_back(decode_rowid(row.key).value(), text_of(row.value));
    if (!b.value().more) break;
    range = range.resume_after(b.value().resume_key);
  }
  return rows;
}

// --- Reading -----------------------------------------------------------------------

TEST(DurableTableTest, ReadsTheTableSqliteWrote) {
  Fixture f;
  auto txn = f.manager.begin();
  EXPECT_EQ(get_text(*txn, *f.t, 5), "v5");
  EXPECT_EQ(get_text(*txn, *f.t, 301), "<none>");
  const auto rows = scan_all(*txn, *f.t, 7);
  ASSERT_EQ(rows.size(), 300u);
  for (std::size_t i = 0; i < rows.size(); ++i) {
    EXPECT_EQ(rows[i].first, static_cast<std::int64_t>(i + 1));
    EXPECT_EQ(rows[i].second, "v" + std::to_string(i + 1));
  }
  EXPECT_EQ(f.t->key_count(), 0u);  // nothing in memory: the base serves every row
}

// An old snapshot scans past many keys the base has but it cannot see
// (inserted after it): the base gives at most max_rows + 256 keys at a
// time, so a batch can end at the base's last key without a visible row,
// and the scan must resume there.
TEST(DurableTableTest, ScansGoOnPastKeysTheSnapshotCannotSee) {
  Fixture f(100);
  auto old = f.manager.begin();
  {
    auto w = f.manager.begin();
    for (std::int64_t r = -400; r <= -1; ++r) w->put(*f.t, key(r), record("later"));  // before rows 1..100
    f.commit(*w);
  }
  const auto rows = scan_all(*old, *f.t, 10);
  ASSERT_EQ(rows.size(), 100u);
  EXPECT_EQ(rows.front().first, 1);
  auto now = f.manager.begin();
  EXPECT_EQ(scan_all(*now, *f.t, 10).size(), 500u);
}

TEST(DurableTableTest, ScanFromARowidReadsOnlyWhatFollows) {
  Fixture f(500);
  const PageNumber root = 2;
  std::vector<std::int64_t> seen;
  bool stop = false;
  require_ok(btree::scan_table_from(*f.storage.pager, root, 250,
                                    [&](std::int64_t rowid, const std::string&) {
                                      seen.push_back(rowid);
                                      if (seen.size() == 10) stop = true;
                                      return Status::Ok();
                                    },
                                    &stop),
             "scan");
  ASSERT_EQ(seen.size(), 10u);
  EXPECT_EQ(seen.front(), 250);
  EXPECT_EQ(seen.back(), 259);
}

// M4.5-6b, FR-TX-03/07: the latest base has a long invisible suffix and
// lacks a row the snapshot still sees. Resume even after an empty batch.
TEST(DurableTableTest, ReverseCursorMergesOldVersionsAndOwnWrites) {
  Fixture f(100);
  auto old = f.manager.begin();
  auto w = f.manager.begin();
  for (int i = 101; i <= 500; ++i) w->put(*f.t, key(i), record("later"));
  w->erase(*f.t, key(99));
  w->put(*f.t, key(97), record("changed"));
  f.commit(*w);
  old->put(*f.t, key(98), record("own"));
  old->erase(*f.t, key(96));
  old->put(*f.t, key(501), record("new"));
  KeyRange range = KeyRange::from(key(95));
  range.reverse = true;
  auto cursor = std::move(old->open_cursor(*f.t, range)).value();
  std::vector<std::string> seen;
  for (int i = 0; i < 20 && !cursor->exhausted(); ++i) {
    const auto part = cursor->next(2);
    ASSERT_TRUE(part.ok()) << part.status().to_string();
    for (const auto& row : part.value().rows) seen.push_back(text_of(row.value));
  }
  EXPECT_TRUE(cursor->exhausted());
  EXPECT_EQ(seen, (std::vector<std::string>{"new", "v100", "v99", "own", "v97", "v95"}));
}

// Range bounds are any byte strings (a scan resumes after a key with an end
// of key + '\0'): scans of the base give exactly what the in-memory table
// with the same rows gives, for random bounds of every length, inclusive
// and exclusive, at the edges of the key space too.
TEST(DurableTableTest, BaseScansMatchTheInMemoryTableForAnyBounds) {
  Fixture f(0);
  TransactionManager& manager = f.manager;
  VersionedTable memory;
  std::vector<std::int64_t> rowids = {std::numeric_limits<std::int64_t>::min() + 1, -300, -1, 0, 1, 2, 255, 256,
                                      65535, 65536, std::numeric_limits<std::int64_t>::max() - 1};
  rowids.push_back(std::numeric_limits<std::int64_t>::min());
  rowids.push_back(std::numeric_limits<std::int64_t>::max());
  for (int i = 0; i < 80; ++i) rowids.push_back(i * 37 - 1000);
  {
    auto w = manager.begin();
    for (const std::int64_t r : rowids) {
      w->put(*f.t, key(r), record("x" + std::to_string(r)));
      w->put(memory, key(r), record("x" + std::to_string(r)));
    }
    require_ok(manager.commit(*w), "commit");
  }
  manager.collect_garbage({f.t.get()});  // the base serves every row
  ASSERT_EQ(f.t->key_count(), 0u);
  std::mt19937_64 rng(11);
  const auto random_bound = [&]() {
    std::string b(rng() % 13, '\0');
    for (char& c : b) c = static_cast<char>(rng() % 4 == 0 ? (rng() % 2 ? 0x00 : 0xFF) : rng() % 256);
    if (rng() % 3 == 0 && b.size() >= 8) {  // near a real key
      const std::string k = key(rowids[rng() % rowids.size()]);
      std::copy(k.begin(), k.end(), b.begin());
    }
    return b;
  };
  auto txn = manager.begin();
  for (int i = 0; i < 400; ++i) {
    KeyRange range;
    if (rng() % 4 != 0) {
      range.start = random_bound();
      range.start_inclusive = rng() % 2 == 0;
    }
    if (rng() % 4 != 0) range.end = random_bound();
    const std::size_t batch = 1 + rng() % 9;
    std::vector<std::string> from_base;
    std::vector<std::string> from_memory;
    for (auto* out : {&from_base, &from_memory}) {
      VersionedTable& table = out == &from_base ? *f.t : memory;
      KeyRange r = range;
      for (;;) {
        const Result<VersionedTable::ScanBatch> b = txn->scan(table, r, batch);
        ASSERT_TRUE(b.ok()) << b.status().to_string();
        for (const auto& row : b.value().rows) out->push_back(row.key);
        if (!b.value().more) break;
        r = r.resume_after(b.value().resume_key);
      }
    }
    ASSERT_EQ(from_base, from_memory) << "range " << i;
    range.reverse = true;
    std::reverse(from_memory.begin(), from_memory.end());
    std::vector<std::string> backwards;
    for (std::size_t j = 0; j <= rowids.size(); ++j) {
      const auto b = txn->scan(*f.t, range, batch);
      ASSERT_TRUE(b.ok()) << b.status().to_string();
      for (const auto& row : b.value().rows) backwards.push_back(row.key);
      if (!b.value().more) break;
      ASSERT_LT(j, rowids.size()) << "scan did not advance";
      range = range.resume_after(b.value().resume_key);
    }
    ASSERT_EQ(backwards, from_memory) << "reverse range " << i;
  }
}

// --- Committing --------------------------------------------------------------------

// A commit changes the b-tree (SQLite reads the new rows), while a snapshot
// taken before it keeps reading the old ones from memory.
TEST(DurableTableTest, CommitsReachTheFileAndOldSnapshotsKeepTheirRows) {
  Fixture f;
  auto old = f.manager.begin();
  auto w = f.manager.begin();
  w->put(*f.t, key(5), record("new5"));
  w->erase(*f.t, key(6));
  require_ok(w->insert(*f.t, key(1000), record("v1000")), "insert");
  f.commit(*w);
  EXPECT_EQ(f.sqlite_value(5), "new5");
  EXPECT_EQ(f.sqlite_value(6), "<none>");
  EXPECT_EQ(f.sqlite_value(1000), "v1000");
  EXPECT_EQ(get_text(*old, *f.t, 5), "v5");
  EXPECT_EQ(get_text(*old, *f.t, 6), "v6");
  EXPECT_EQ(get_text(*old, *f.t, 1000), "<none>");
  EXPECT_EQ(scan_all(*old, *f.t, 11).size(), 300u);
  auto now = f.manager.begin();
  EXPECT_EQ(get_text(*now, *f.t, 5), "new5");
  EXPECT_EQ(scan_all(*now, *f.t, 11).size(), 300u);  // one deleted, one added
}

// Once no snapshot needs a key's older versions, garbage collection removes
// its chain and the base serves it again.
TEST(DurableTableTest, GarbageCollectionHandsKeysBackToTheBase) {
  Fixture f;
  for (int i = 0; i < 5; ++i) {
    auto w = f.manager.begin();
    w->put(*f.t, key(10 + i), record("u" + std::to_string(i)));
    w->erase(*f.t, key(100 + i));
    f.commit(*w);
  }
  EXPECT_GT(f.t->key_count(), 0u);
  f.manager.collect_garbage({f.t.get()});
  EXPECT_EQ(f.t->key_count(), 0u);
  auto r = f.manager.begin();
  EXPECT_EQ(get_text(*r, *f.t, 12), "u2");
  EXPECT_EQ(get_text(*r, *f.t, 102), "<none>");
  EXPECT_EQ(scan_all(*r, *f.t, 13).size(), 295u);
}

// A transaction that read a version whose chain is collected before its
// commit (the base then serves that same version) commits without a
// conflict, for point reads and for scans.
TEST(DurableTableTest, NoFalseConflictAfterACollection) {
  Fixture f;
  {
    auto w = f.manager.begin();
    w->put(*f.t, key(5), record("c5"));
    f.commit(*w);
  }
  auto a = f.manager.begin();
  EXPECT_EQ(get_text(*a, *f.t, 5), "c5");  // the chain's version
  EXPECT_EQ(scan_all(*a, *f.t, 50).size(), 300u);
  f.manager.collect_garbage({f.t.get()});
  EXPECT_EQ(f.t->key_count(), 0u);  // a's snapshot is not older than the version
  a->put(*f.t, key(7), record("a7"));
  const Status committed = f.manager.commit(*a);
  EXPECT_TRUE(committed.ok()) << committed.to_string();
}

// Real conflicts are still caught: a value read from the base and changed
// since, and a phantom in a scanned range.
TEST(DurableTableTest, RealConflictsAreStillCaught) {
  Fixture f;
  auto a = f.manager.begin();
  EXPECT_EQ(get_text(*a, *f.t, 5), "v5");  // from the base
  {
    auto b = f.manager.begin();
    b->put(*f.t, key(5), record("b5"));
    f.commit(*b);
  }
  a->put(*f.t, key(8), record("a8"));
  EXPECT_EQ(f.manager.commit(*a).code(), StatusCode::kConflict);

  auto c = f.manager.begin();
  const Result<VersionedTable::ScanBatch> batch = c->scan(*f.t, KeyRange::between(key(400), key(500)), 10);
  ASSERT_TRUE(batch.ok());
  EXPECT_TRUE(batch.value().rows.empty());
  {
    auto d = f.manager.begin();
    require_ok(d->insert(*f.t, key(450), record("phantom")), "insert");
    f.commit(*d);
  }
  c->put(*f.t, key(9), record("c9"));
  EXPECT_EQ(f.manager.commit(*c).code(), StatusCode::kConflict);
}

// Scans in small batches merge the base and the chains correctly at every
// snapshot: deletes, inserts and updates, before and after.
TEST(DurableTableTest, ScansMergeTheBaseAndTheChains) {
  Fixture f(60);
  std::map<std::int64_t, std::string> model;
  for (int i = 1; i <= 60; ++i) model[i] = "v" + std::to_string(i);
  std::vector<std::pair<std::unique_ptr<Transaction>, std::map<std::int64_t, std::string>>> snapshots;
  std::mt19937_64 rng(7);
  for (int round = 0; round < 12; ++round) {
    snapshots.emplace_back(f.manager.begin(), model);
    auto w = f.manager.begin();
    for (int op = 0; op < 8; ++op) {
      const std::int64_t rowid = static_cast<std::int64_t>(rng() % 90) + 1;
      if (rng() % 3 == 0) {
        w->erase(*f.t, key(rowid));
        model.erase(rowid);
      } else {
        const std::string value = "r" + std::to_string(round) + "_" + std::to_string(op);
        w->put(*f.t, key(rowid), record(value));
        model[rowid] = value;
      }
    }
    f.commit(*w);
    if (round % 4 == 3) f.manager.collect_garbage({f.t.get()});
  }
  snapshots.emplace_back(f.manager.begin(), model);
  for (std::size_t s = 0; s < snapshots.size(); ++s) {
    SCOPED_TRACE("snapshot " + std::to_string(s));
    for (const std::size_t batch : {std::size_t{1}, std::size_t{3}, std::size_t{100}}) {
      const auto rows = scan_all(*snapshots[s].first, *f.t, batch);
      const std::vector<std::pair<std::int64_t, std::string>> expected(snapshots[s].second.begin(),
                                                                        snapshots[s].second.end());
      EXPECT_EQ(rows, expected) << "batch " << batch;
    }
  }
  OracleDb db(f.sqlite_copy());
  EXPECT_EQ(db.integrity_check(), "ok");
  EXPECT_EQ(std::stoul(db.query("SELECT count(*) FROM t").at(0).at(0)), model.size());
}

// A commit whose base write fails (a value that is not a record) fails
// before getting a timestamp and changes nothing; the next one works.
TEST(DurableTableTest, AFailedBaseWriteChangesNothing) {
  Fixture f;
  auto w = f.manager.begin();
  w->put(*f.t, key(5), record("fine"));
  w->put(*f.t, key(6), "not a record");
  EXPECT_EQ(f.manager.commit(*w).code(), StatusCode::kMisuse);
  auto r = f.manager.begin();
  EXPECT_EQ(get_text(*r, *f.t, 5), "v5");
  EXPECT_EQ(f.sqlite_value(5), "v5");
  auto ok = f.manager.begin();
  ok->put(*f.t, key(5), record("next"));
  f.commit(*ok);
  EXPECT_EQ(f.sqlite_value(5), "next");
}

// --- Row ids -----------------------------------------------------------------------

TEST(DurableTableTest, TheRowidCounterStartsAfterTheLargestRowid) {
  Fixture f;
  auto w = f.manager.begin();
  const Result<std::int64_t> rowid = w->insert_with_new_rowid(*f.t, record("next"));
  ASSERT_TRUE(rowid.ok());
  EXPECT_EQ(rowid.value(), 301);
}

// sqlite_sequence is written by the commits of AUTOINCREMENT tables, under
// their latches, without versions of its own: it is not opened as a table
// (its readers would race those writes and see values before they commit).
TEST(DurableTableTest, SqliteSequenceIsNotOpenedAsATable) {
  TempDir dir;
  const std::string path = dir.file("seq.db");
  {
    OracleDb db(path);
    db.exec("CREATE TABLE s(a INTEGER PRIMARY KEY AUTOINCREMENT, b TEXT); INSERT INTO s(b) VALUES ('x');");
  }
  OsVfs vfs;
  Storage s = test_support::open_or_throw(vfs, path);
  EXPECT_EQ(open_durable_table(*s.pager, "sqlite_sequence").status().code(), StatusCode::kUnsupported);
  EXPECT_EQ(open_durable_table(*s.pager, "SQLITE_Sequence").status().code(), StatusCode::kUnsupported);
  EXPECT_TRUE(open_durable_table(*s.pager, "s").ok());
  require_ok(close_storage(vfs, s, path), "close");
}

// In a UTF-16 database (read-only) the AUTOINCREMENT counter still starts
// after sqlite_sequence's value: its name is UTF-16 too.
TEST(DurableTableTest, SqliteSequenceIsFoundInAUtf16Database) {
  TempDir dir;
  const std::string path = dir.file("utf16.db");
  {
    OracleDb db(path);
    db.exec("PRAGMA encoding = 'UTF-16le';"
            "CREATE TABLE s(a INTEGER PRIMARY KEY AUTOINCREMENT, b TEXT);"
            "WITH RECURSIVE n(i) AS (SELECT 1 UNION ALL SELECT i + 1 FROM n WHERE i < 10)"
            " INSERT INTO s(b) SELECT 'x' FROM n; DELETE FROM s WHERE a > 3;");
  }
  OsVfs vfs;
  Storage s = test_support::open_or_throw(vfs, path);
  EXPECT_FALSE(s.pager->writable());
  std::unique_ptr<VersionedTable> table = open_durable_table(*s.pager, "s").value();
  EXPECT_EQ(table->rowids().next_value(), 11);  // after sqlite_sequence's 10, not max(rowid) 3
  require_ok(close_storage(vfs, s, path), "close");
}

// An AUTOINCREMENT table never reuses a rowid, even of rows deleted at the
// end: the counter starts after sqlite_sequence's value, and commits keep
// sqlite_sequence up to date, as SQLite does.
TEST(DurableTableTest, AutoincrementTablesFollowSqliteSequence) {
  TempDir dir;
  const std::string path = dir.file("auto.db");
  {
    OracleDb db(path);
    db.exec("CREATE TABLE s(a INTEGER PRIMARY KEY AUTOINCREMENT, b TEXT);"
            "WITH RECURSIVE n(i) AS (SELECT 1 UNION ALL SELECT i + 1 FROM n WHERE i < 10)"
            " INSERT INTO s(b) SELECT 'x' FROM n; DELETE FROM s WHERE a > 7;");
  }
  {
    OsVfs vfs;
    Storage s = test_support::open_or_throw(vfs, path);
    std::unique_ptr<VersionedTable> table = open_durable_table(*s.pager, "s").value();
    TransactionManager manager;
    auto w = manager.begin();
    const Result<std::int64_t> rowid = w->insert_with_new_rowid(*table, record("y"));
    ASSERT_TRUE(rowid.ok());
    EXPECT_EQ(rowid.value(), 11);
    require_ok(manager.commit(*w), "commit");
    require_ok(s.pager->flush(), "flush");
    require_ok(close_storage(vfs, s, path), "close");
  }
  OracleDb db(path);
  EXPECT_EQ(db.integrity_check(), "ok");
  EXPECT_EQ(db.query("SELECT seq FROM sqlite_sequence WHERE name = 's'").at(0).at(0), "11");
  db.exec("INSERT INTO s(b) VALUES ('z');");
  EXPECT_EQ(db.query("SELECT max(a) FROM s").at(0).at(0), "12");
}

// --- Refusals ----------------------------------------------------------------------

TEST(DurableTableTest, WhatCannotBeWrittenIsRefused) {
  TempDir dir;
  const std::string path = dir.file("refuse.db");
  {
    OracleDb db(path);
    db.exec("CREATE TABLE indexed(a INTEGER PRIMARY KEY, b TEXT UNIQUE); CREATE TABLE plain(a INTEGER PRIMARY KEY, b);"
            "INSERT INTO plain VALUES (1, 'p');");
  }
  OsVfs vfs;
  {
    Storage s = test_support::open_or_throw(vfs, path);
    EXPECT_EQ(open_durable_table(*s.pager, "indexed").status().code(), StatusCode::kUnsupported);
    EXPECT_EQ(open_durable_table(*s.pager, "nope").status().code(), StatusCode::kNotFound);
    std::unique_ptr<VersionedTable> plain = open_durable_table(*s.pager, "plain").value();
    TransactionManager manager;
    auto w = manager.begin();
    EXPECT_EQ(w->get(*plain, "short").status().code(), StatusCode::kMisuse);  // not an encoded rowid
    require_ok(close_storage(vfs, s, path), "close");
  }
  StorageOptions read_only;
  read_only.read_only = true;
  Storage s = test_support::open_or_throw(vfs, path, read_only);
  std::unique_ptr<VersionedTable> plain = open_durable_table(*s.pager, "plain").value();
  TransactionManager manager;
  auto w = manager.begin();
  EXPECT_EQ(get_text(*w, *plain, 1), "p");
  w->put(*plain, key(2), record("q"));
  EXPECT_EQ(manager.commit(*w).code(), StatusCode::kUnsupported);
}

// --- Failures across tables and commits (found by review) ----------------------------

// A base that runs out of memory while it is written.
class ThrowingBase final : public TableBase {
 public:
  Result<std::optional<std::string>> get(std::string_view) override { return std::optional<std::string>(); }
  Result<Rows> scan(const KeyRange&, std::size_t) override { return Rows(); }
  Status begin_commit() override { return Status::Ok(); }
  Status apply(const StagedWrites&) override { throw std::bad_alloc(); }
  void abandon() noexcept override {}
};

// A commit that runs out of memory after one table's base was written
// drops that base's pending changes: they never reach a reader (even after
// the table's chains are collected) or the file.
TEST(DurableTableTest, RunningOutOfMemoryAfterABaseWriteDropsIt) {
  Fixture f;
  VersionedTable failing(std::make_unique<ThrowingBase>());  // a larger id: prepared after t
  auto w = f.manager.begin();
  w->put(*f.t, key(5), record("never"));
  w->put(failing, key(1), record("x"));
  EXPECT_EQ(f.manager.commit(*w).code(), StatusCode::kNoMemory);
  EXPECT_FALSE(f.storage.pager->has_changes());
  f.manager.collect_garbage({f.t.get()});
  auto r = f.manager.begin();
  EXPECT_EQ(get_text(*r, *f.t, 5), "v5");
  EXPECT_EQ(f.sqlite_value(5), "v5");
}

// While a commit's changes are still pending (not yet durable), the next
// commit is refused before it changes anything, so that its failure could
// never drop the earlier commit's changes with its own.
TEST(DurableTableTest, ACommitWaitsForTheLastOneToBeDurable) {
  Fixture f;
  auto first = f.manager.begin();
  first->put(*f.t, key(5), record("a"));
  require_ok(f.manager.commit(*first), "commit, not made durable");
  auto second = f.manager.begin();
  second->put(*f.t, key(6), record("b"));
  EXPECT_EQ(f.manager.commit(*second).code(), StatusCode::kMisuse);
  EXPECT_EQ(f.sqlite_value(5), "a");  // flushed now: the first commit is all there
  f.manager.collect_garbage({f.t.get()});
  auto r = f.manager.begin();
  EXPECT_EQ(get_text(*r, *f.t, 5), "a");
  EXPECT_EQ(get_text(*r, *f.t, 6), "v6");
}

// A commit that fails on another table never lowers an AUTOINCREMENT
// table's sqlite_sequence: a later commit with a smaller rowid keeps it,
// whether the failing table is written before s (s not written) or after
// it (s written, then its changes dropped).
TEST(DurableTableTest, SqliteSequenceNeverGoesDown) {
  Fixture f(10, "CREATE TABLE s(a INTEGER PRIMARY KEY AUTOINCREMENT, b TEXT); INSERT INTO s(b) VALUES ('x');"
                "CREATE TABLE v(a INTEGER PRIMARY KEY, b TEXT);");
  std::unique_ptr<VersionedTable> s = open_durable_table(*f.storage.pager, "s").value();  // after t
  std::unique_ptr<VersionedTable> v = open_durable_table(*f.storage.pager, "v").value();  // after s
  {
    auto w = f.manager.begin();
    ASSERT_TRUE(w->insert_with_rowid(*s, 100, record("hundred")).ok());  // inserts move sqlite_sequence
    f.commit(*w);
  }
  for (VersionedTable* failing : {f.t.get(), v.get()}) {
    auto w = f.manager.begin();
    w->put(*failing, key(5), "not a record");
    ASSERT_TRUE(w->insert_with_rowid(*s, 120, record("never")).ok());
    EXPECT_EQ(f.manager.commit(*w).code(), StatusCode::kMisuse);
  }
  {
    auto w = f.manager.begin();
    ASSERT_TRUE(w->insert_with_rowid(*s, 50, record("fifty")).ok());
    w->put(*s, key(300), record("put, as an UPDATE writes"));  // not an insert: no sqlite_sequence
    f.commit(*w);
  }
  OracleDb db(f.sqlite_copy());
  EXPECT_EQ(db.query("SELECT seq FROM sqlite_sequence WHERE name = 's'").at(0).at(0), "100");
  EXPECT_EQ(db.query("SELECT count(*) FROM s WHERE a = 120").at(0).at(0), "0");
}

// A read-only transaction whose reads must be validated (it observed a
// key committed after its snapshot) cannot commit once its snapshot has
// expired: a version it read may have been collected, and the base's
// version would then pass validation although the key changed.
TEST(DurableTableTest, AnExpiredValidatedReadOnlyTransactionFails) {
  Fixture f;
  auto reader = f.manager.begin();
  EXPECT_EQ(get_text(*reader, *f.t, 5), "v5");  // from the base
  {
    auto w = f.manager.begin();
    require_ok(w->insert(*f.t, key(2000), record("new")), "insert");
    f.commit(*w);
  }
  EXPECT_EQ(reader->insert(*f.t, key(2000), record("mine")).code(), StatusCode::kConstraint);
  {
    auto w = f.manager.begin();
    w->put(*f.t, key(5), record("changed"));
    f.commit(*w);
  }
  GcLimits limits;
  limits.max_snapshot_lag = 0;
  f.manager.collect_garbage({f.t.get()}, limits);
  EXPECT_TRUE(reader->expired());
  EXPECT_EQ(f.manager.commit(*reader).code(), StatusCode::kSnapshotTooOld);
}

// --- Readers during commits ----------------------------------------------------------

// Readers scan their snapshots, on the written table and on another table
// of the same file, while a writer commits updates (and makes them
// durable): every scan sees all rows, and no value newer than its
// snapshot. A commit of round r starts after next_round is set to r, so a
// reader whose transaction began when next_round was n can see rounds up
// to n only. (Run under TSan in CI.)
TEST(DurableTableTest, ReadersReadTheirSnapshotsWhileCommitsChangeTheBase) {
  Fixture f(200, "CREATE TABLE u(a INTEGER PRIMARY KEY, b TEXT);"
                 "WITH RECURSIVE n(i) AS (SELECT 1 UNION ALL SELECT i + 1 FROM n WHERE i < 150)"
                 " INSERT INTO u SELECT i, 'u' || i FROM n;");
  std::unique_ptr<VersionedTable> u = open_durable_table(*f.storage.pager, "u").value();
  std::atomic<int> next_round{-1};
  std::atomic<bool> stop{false};
  std::atomic<int> bad{0};
  std::atomic<int> scans{0};
  std::vector<std::thread> readers;
  struct Join {
    std::vector<std::thread>& threads;
    std::atomic<bool>& stop;
    ~Join() {
      stop.store(true);
      for (std::thread& t : threads) t.join();
    }
  } join{readers, stop};
  for (int r = 0; r < 4; ++r) {
    readers.emplace_back([&, r] {
      while (!stop.load()) {
        auto txn = f.manager.begin();
        const int limit = next_round.load();
        try {
          if (r % 2 == 0) {
            const auto rows = scan_all(*txn, *f.t, 17);
            if (rows.size() != 200) bad.fetch_add(1);
            for (const auto& row : rows) {
              if (row.second == "v" + std::to_string(row.first)) continue;
              // "w<round>_<rowid>": round <= limit
              const int round = std::stoi(row.second.substr(1, row.second.find('_') - 1));
              if (row.second[0] != 'w' || round > limit) bad.fetch_add(1);
            }
          } else {
            const auto rows = scan_all(*txn, *u, 13);
            if (rows.size() != 150) bad.fetch_add(1);
          }
        } catch (const std::exception&) {
          bad.fetch_add(1);
        }
        f.manager.rollback(*txn);
        scans.fetch_add(1);
      }
    });
  }
  std::mt19937_64 rng(3);
  for (int round = 0; round < 60; ++round) {
    auto w = f.manager.begin();
    for (int i = 0; i < 5; ++i) {
      const std::int64_t rowid = static_cast<std::int64_t>(rng() % 200) + 1;
      w->put(*f.t, key(rowid), record("w" + std::to_string(round) + "_" + std::to_string(rowid)));
    }
    next_round.store(round);
    f.commit(*w);
    if (round % 10 == 9) f.manager.collect_garbage({f.t.get()});
  }
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(60);
  while (scans.load() < 8 && std::chrono::steady_clock::now() < deadline) std::this_thread::yield();
  stop.store(true);
  EXPECT_GE(scans.load(), 8);
  EXPECT_EQ(bad.load(), 0);
  OracleDb db(f.sqlite_copy());
  EXPECT_EQ(db.integrity_check(), "ok");
  EXPECT_EQ(db.query("SELECT count(*) FROM t").at(0).at(0), "200");
}

}  // namespace
}  // namespace sqlite_mt
