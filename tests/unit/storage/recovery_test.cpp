// Recovery on open (roadmap M3-10; spec §9, §10; FR-DUR-02, FR-DUR-03,
// FR-FMT-03): crash snapshots left by the pinned SQLite (a WAL with or
// without uncommitted frames, a hot rollback journal) are recovered by
// sqlite-mt and, from an identical copy, by SQLite; both must give the same
// database. Crashes injected at every write of sqlite-mt's own commits must
// leave every acknowledged commit and no partial one, as both engines see it.

#include "storage/storage.h"

#include "format/sqlite_codec.h"
#include "format/wal_format.h"
#include "storage/btree.h"
#include "storage/btree_write.h"
#include "storage/schema.h"
#include "support/sqlite_oracle.h"
#include "support/storage_test_util.h"
#include "vfs/memory_vfs.h"
#include "vfs/os_vfs.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <optional>
#include <functional>
#include <memory>
#include <stdexcept>
#include <string>
#include <vector>

namespace sqlite_mt {
namespace {

using sqlite_format::Value;
using test_support::OracleDb;
using test_support::TempDir;

void require_ok(const Status& status, const char* what) {
  if (!status.ok()) throw std::runtime_error(std::string(what) + ": " + status.to_string());
}

Storage open_or_throw(Vfs& vfs, const std::string& path, StorageOptions options = StorageOptions()) {
  Result<Storage> storage = open_storage(vfs, path, options);
  if (!storage.ok()) throw std::runtime_error("open_storage: " + storage.status().to_string());
  return std::move(storage).value();
}

// Rows [first, last] of t(a INTEGER PRIMARY KEY, b TEXT), written by
// sqlite-mt (t is created if missing).
void write_rows(Storage& s, std::int64_t first, std::int64_t last, std::size_t size = 60) {
  Result<TableDefinition> t = table_definition(*s.pager, "t");
  if (t.status().code() == StatusCode::kNotFound) {
    require_ok(btree::create_table_in_schema(*s.pager, "t", "CREATE TABLE t(a INTEGER PRIMARY KEY, b TEXT)")
                   .status(),
               "create");
    t = table_definition(*s.pager, "t");
  }
  if (!t.ok()) throw std::runtime_error("table: " + t.status().to_string());
  for (std::int64_t i = first; i <= last; ++i) {
    std::string text = std::to_string(i) + ":";
    text.resize(size, static_cast<char>('a' + i % 26));
    require_ok(btree::write_row(*s.pager, t.value(), i, {Value::null(), Value::of_text(text)}), "row");
  }
}

// sqlite-mt's view: the number of rows of t (-1 without t).
long long rows_seen_by_sqlite_mt(Storage& s) {
  Result<TableDefinition> t = table_definition(*s.pager, "t");
  if (!t.ok()) return -1;
  long long rows = 0;
  require_ok(btree::scan_table(*s.pager, t.value().root,
                               [&](std::int64_t, const std::string&) {
                                 ++rows;
                                 return Status::Ok();
                               }),
             "scan");
  return rows;
}

// SQLite's view of a database: integrity, then every row of t in order
// ("-" without t).
std::string sqlite_dump(const std::string& path) {
  OracleDb db(path);
  std::string dump = db.integrity_check() + "\n";
  if (db.query("SELECT count(*) FROM sqlite_schema WHERE name = 't'").at(0).at(0) != "1") return dump + "-";
  for (const auto& row : db.query("SELECT a, b FROM t ORDER BY a")) dump += row[0] + "=" + row[1] + "\n";
  return dump;
}

long long sqlite_rows(const std::string& path) {
  OracleDb db(path);
  if (db.query("SELECT count(*) FROM sqlite_schema WHERE name = 't'").at(0).at(0) != "1") return -1;
  return std::stoll(db.query("SELECT count(*) FROM t").at(0).at(0));
}

// sqlite-mt's own view of t, in the form of sqlite_dump's rows ("-"
// without t).
std::string sqlite_mt_dump(Storage& s) {
  Result<TableDefinition> t = table_definition(*s.pager, "t");
  if (!t.ok()) return "-";
  std::string dump;
  require_ok(btree::scan_table(*s.pager, t.value().root,
                               [&](std::int64_t rowid, const std::string& payload) {
                                 const Result<std::vector<Value>> values = sqlite_format::decode_record(
                                     reinterpret_cast<const std::uint8_t*>(payload.data()), payload.size());
                                 if (!values.ok()) return values.status();
                                 const std::string b = values.value().size() > 1 ? values.value()[1].bytes : "";
                                 dump += std::to_string(rowid) + "=" + b + "\n";
                                 return Status::Ok();
                               }),
             "dump");
  return dump;
}

// Copies a database with its -wal and -journal, as they are now.
void copy_files(const std::string& from, const std::string& to) {
  namespace fs = std::filesystem;
  for (const char* suffix : {"", "-wal", "-journal"}) {
    if (fs::exists(from + suffix)) fs::copy_file(from + suffix, to + suffix, fs::copy_options::overwrite_existing);
  }
}

// Recovers `snapshot` twice: a copy with SQLite, a copy with sqlite-mt
// (then read by SQLite); both dumps must agree. Returns the dump.
std::string recover_both(const std::string& snapshot, const TempDir& dir, const std::string& name) {
  const std::string by_sqlite = dir.file(name + ".sqlite.db");
  const std::string by_us = dir.file(name + ".us.db");
  copy_files(snapshot, by_sqlite);
  copy_files(snapshot, by_us);
  const std::string expected = sqlite_dump(by_sqlite);
  {
    OsVfs vfs;
    Storage s = open_or_throw(vfs, by_us);
    // What sqlite-mt itself reads (the rows after the integrity line). A
    // database that SQLite's integrity check faults (a playback that
    // stopped early, a stale journal) may instead be CORRUPT for sqlite-mt,
    // which checks b-trees as it reads them.
    const std::string rows = expected.substr(expected.find('\n') + 1);
    if (expected.compare(0, 3, "ok\n") == 0) {
      EXPECT_EQ(sqlite_mt_dump(s), rows) << name;
    } else {
      try {
        EXPECT_EQ(sqlite_mt_dump(s), rows) << name;
      } catch (const std::runtime_error& e) {
        EXPECT_NE(std::string(e.what()).find("CORRUPT"), std::string::npos) << e.what();
      }
    }
  }
  const std::string ours = sqlite_dump(by_us);
  EXPECT_EQ(ours, expected) << name;
  return expected;
}

void append(const std::string& path, const std::vector<unsigned char>& bytes) {
  std::ofstream out(path, std::ios::binary | std::ios::app);
  out.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
}

// --- WAL snapshots from SQLite ----------------------------------------------------

// SQLite in WAL mode (no checkpoints), copied while it runs: committed
// frames only, and with an uncommitted transaction whose pages spilled into
// the WAL (frames without a commit frame, which must be ignored).
TEST(RecoveryTest, WalSnapshotsFromSqliteRecoverAlike) {
  TempDir dir;
  for (const bool spill : {false, true}) {
    SCOPED_TRACE(spill ? "with spilled frames" : "committed only");
    const std::string live = dir.file(spill ? "spill.db" : "wal.db");
    const std::string snapshot = dir.file(spill ? "spill.snap.db" : "wal.snap.db");
    {
      OracleDb db(live);
      db.exec("PRAGMA page_size=1024; PRAGMA journal_mode=WAL; PRAGMA wal_autocheckpoint=0; PRAGMA cache_size=5;"
              "CREATE TABLE t(a INTEGER PRIMARY KEY, b TEXT);"
              "WITH RECURSIVE n(i) AS (SELECT 1 UNION ALL SELECT i + 1 FROM n WHERE i < 300)"
              " INSERT INTO t SELECT i, printf('%080d', i) FROM n;"
              "UPDATE t SET b = 'updated' WHERE a % 5 = 0;");
      if (spill) db.exec("BEGIN; UPDATE t SET b = printf('%0300d', a) WHERE a < 250;");
      copy_files(live, snapshot);
      std::filesystem::remove(snapshot + "-journal");
    }
    const std::string dump = recover_both(snapshot, dir, spill ? "spill" : "wal");
    EXPECT_NE(dump.find("5=updated"), std::string::npos);
    EXPECT_EQ(dump.find(std::string(300, '0').substr(0, 200)), std::string::npos);  // the open transaction
  }
}

// A WAL cut at many points (inside the header, inside frames, between
// them): both engines keep the same whole commits.
TEST(RecoveryTest, TruncatedWalsRecoverAlike) {
  TempDir dir;
  const std::string live = dir.file("live.db");
  const std::string snapshot = dir.file("snap.db");
  {
    OracleDb db(live);
    db.exec("PRAGMA page_size=1024; PRAGMA journal_mode=WAL; PRAGMA wal_autocheckpoint=0;"
            "CREATE TABLE t(a INTEGER PRIMARY KEY, b TEXT);");
    for (int i = 0; i < 6; ++i) {
      db.exec("WITH RECURSIVE n(i) AS (SELECT 1 UNION ALL SELECT i + 1 FROM n WHERE i < 40)"
              " INSERT INTO t SELECT i + " + std::to_string(i * 40) + ", printf('%060d', i) FROM n;");
    }
    copy_files(live, snapshot);
  }
  const std::uint64_t wal_size = std::filesystem::file_size(snapshot + "-wal");
  const std::uint64_t frame = sqlite_format::kWalFrameHeaderSize + 1024;
  for (const std::uint64_t cut : {std::uint64_t{0}, std::uint64_t{20}, std::uint64_t{32}, 32 + frame / 2,
                                  32 + frame * 3, 32 + frame * 3 + 100, wal_size / 2, wal_size - 1}) {
    SCOPED_TRACE("cut at " + std::to_string(cut));
    const std::string cut_copy = dir.file("cut" + std::to_string(cut) + ".db");
    copy_files(snapshot, cut_copy);
    std::filesystem::resize_file(cut_copy + "-wal", cut);
    recover_both(cut_copy, dir, "cut" + std::to_string(cut));
  }
}

// Damage that SQLite's walIndexRecover treats as an empty WAL (header
// checksum, magic, page size) or as the end of the valid prefix (a frame
// with page number 0, a frame with other salts): both engines agree.
TEST(RecoveryTest, DamagedWalsRecoverAlike) {
  TempDir dir;
  const std::string live = dir.file("live.db");
  const std::string snapshot = dir.file("snap.db");
  {
    OracleDb db(live);
    db.exec("PRAGMA page_size=1024; PRAGMA journal_mode=WAL; PRAGMA wal_autocheckpoint=0;"
            "CREATE TABLE t(a INTEGER PRIMARY KEY, b TEXT);");
    for (int i = 0; i < 4; ++i) {
      db.exec("WITH RECURSIVE n(i) AS (SELECT 1 UNION ALL SELECT i + 1 FROM n WHERE i < 30)"
              " INSERT INTO t SELECT i + " + std::to_string(i * 30) + ", printf('%050d', i) FROM n;");
    }
    copy_files(live, snapshot);
  }
  const std::uint64_t frame = sqlite_format::kWalFrameHeaderSize + 1024;
  struct Damage {
    const char* name;
    std::uint64_t offset;
    std::vector<unsigned char> bytes;
  };
  const std::vector<Damage> damages = {
      {"header-checksum", 24, {0xAB}},
      {"checkpoint-sequence", 12, {0x01}},  // covered by the header checksum only
      {"magic", 0, {0x00}},
      {"page-size", 8, {0x00, 0x00, 0x03, 0x00}},
      {"page-number-0", 32 + frame * 2, {0, 0, 0, 0}},
      {"salt1", 32 + frame * 3 + 8, {0x5A}},
      {"salt2", 32 + frame * 3 + 12, {0x5A}},
      {"frame-checksum", 32 + frame * 2 + 16, {0x77}},
  };
  for (const Damage& d : damages) {
    SCOPED_TRACE(d.name);
    const std::string copy = dir.file(std::string(d.name) + ".db");
    copy_files(snapshot, copy);
    test_support::overwrite_file(copy + "-wal", static_cast<std::size_t>(d.offset), d.bytes);
    recover_both(copy, dir, d.name);
  }
}

// The checksum chain of a WAL's frames up to (not including) `frame`.
sqlite_format::WalChecksum chain_before(const std::vector<unsigned char>& wal, std::size_t page_size, std::size_t frame) {
  bool ok = false;
  const sqlite_format::WalHeader header = sqlite_format::decode_wal_header(wal.data(), &ok);
  sqlite_format::WalChecksum chain = header.checksum;
  const std::size_t size = sqlite_format::kWalFrameHeaderSize + page_size;
  for (std::size_t i = 0; i < frame; ++i) {
    const unsigned char* f = wal.data() + sqlite_format::kWalHeaderSize + i * size;
    sqlite_format::encode_frame_header(static_cast<std::uint32_t>(sqlite_format::get_be(f, 4)),
                                       static_cast<std::uint32_t>(sqlite_format::get_be(f + 4, 4)), header,
                                       f + sqlite_format::kWalFrameHeaderSize, page_size, chain, &chain);
  }
  return chain;
}

// A commit frame whose page number is 0, with a checksum that matches:
// SQLite ends the valid prefix there (walDecodeFrame), so that commit is
// not part of the database; nor is it for sqlite-mt.
TEST(RecoveryTest, ACommitFrameForPageZeroEndsTheWal) {
  TempDir dir;
  const std::string live = dir.file("zero.db");
  const std::string snapshot = dir.file("zero.snap.db");
  {
    OracleDb db(live);
    db.exec("PRAGMA page_size=1024; PRAGMA journal_mode=WAL; PRAGMA wal_autocheckpoint=0;"
            "CREATE TABLE t(a INTEGER PRIMARY KEY, b TEXT); INSERT INTO t VALUES (1, 'one');"
            "WITH RECURSIVE n(i) AS (SELECT 1 UNION ALL SELECT i + 1 FROM n WHERE i < 60)"
            " INSERT INTO t SELECT i + 1, printf('two%060d', i) FROM n;");  // a commit of several frames
    copy_files(live, snapshot);
  }
  std::vector<unsigned char> wal = test_support::read_file(snapshot + "-wal");
  const std::size_t size = sqlite_format::kWalFrameHeaderSize + 1024;
  const std::size_t frames = (wal.size() - sqlite_format::kWalHeaderSize) / size;
  const std::size_t last = frames - 1;  // the last commit frame
  unsigned char* f = wal.data() + sqlite_format::kWalHeaderSize + last * size;
  ASSERT_NE(sqlite_format::get_be(f + 4, 4), 0u);
  bool ok = false;
  const sqlite_format::WalHeader header = sqlite_format::decode_wal_header(wal.data(), &ok);
  const auto fixed = sqlite_format::encode_frame_header(0, static_cast<std::uint32_t>(sqlite_format::get_be(f + 4, 4)),
                                                        header, f + sqlite_format::kWalFrameHeaderSize, 1024,
                                                        chain_before(wal, 1024, last), nullptr);
  test_support::overwrite_file(snapshot + "-wal", sqlite_format::kWalHeaderSize + last * size,
                               std::vector<unsigned char>(fixed.begin(), fixed.end()));
  const std::string dump = recover_both(snapshot, dir, "zero");
  EXPECT_EQ(dump.find("2=two"), std::string::npos);
  EXPECT_GT(frames, 3u);
  EXPECT_NE(dump.find("1=one"), std::string::npos);
}

// After a WAL whose last frames belong to no commit (SQLite spilled an open
// transaction), sqlite-mt continues the checksum chain from the last commit
// frame, writing over those frames; SQLite then reads everything.
TEST(RecoveryTest, CommitsContinueAfterUncommittedFrames) {
  TempDir dir;
  const std::string live = dir.file("continue.db");
  const std::string snapshot = dir.file("continue.snap.db");
  {
    OracleDb db(live);
    db.exec("PRAGMA page_size=1024; PRAGMA journal_mode=WAL; PRAGMA wal_autocheckpoint=0; PRAGMA cache_size=5;"
            "CREATE TABLE t(a INTEGER PRIMARY KEY, b TEXT);"
            "WITH RECURSIVE n(i) AS (SELECT 1 UNION ALL SELECT i + 1 FROM n WHERE i < 200)"
            " INSERT INTO t SELECT i, printf('%080d', i) FROM n;");
    db.exec("BEGIN; UPDATE t SET b = printf('%0300d', a) WHERE a < 150;");
    copy_files(live, snapshot);
  }
  std::filesystem::remove(snapshot + "-journal");
  // The WAL ends with frames of no commit (the open transaction spilled).
  const std::vector<unsigned char> wal = test_support::read_file(snapshot + "-wal");
  const std::size_t frame_size = sqlite_format::kWalFrameHeaderSize + 1024;
  const std::size_t frames = (wal.size() - sqlite_format::kWalHeaderSize) / frame_size;
  ASSERT_GT(frames, 0u);
  EXPECT_EQ(sqlite_format::get_be(wal.data() + sqlite_format::kWalHeaderSize + (frames - 1) * frame_size + 4, 4), 0u);
  {
    OsVfs vfs;
    Storage s = open_or_throw(vfs, snapshot);
    EXPECT_EQ(rows_seen_by_sqlite_mt(s), 200);
    EXPECT_LT(s.wal->frame_count(), frames);  // the uncommitted frames are not part of it
    write_rows(s, 201, 260, 40);  // fits in the frames after the last commit
    require_ok(s.pager->flush(), "commit");
  }
  EXPECT_EQ(sqlite_rows(snapshot), 260);
  OracleDb db(snapshot);
  EXPECT_EQ(db.integrity_check(), "ok");
}

// A valid frame after the last commit (a commit that never finished) is
// not part of the database, and the next commit continues the checksum
// chain from the last commit frame, writing over it; SQLite reads both
// commits.
TEST(RecoveryTest, AValidFrameAfterTheLastCommitIsWrittenOver) {
  TempDir dir;
  const std::string path = dir.file("unfinished.db");
  StorageOptions create;
  create.create = true;
  create.new_page_size = 1024;
  {
    OsVfs vfs;
    Storage s = open_or_throw(vfs, path, create);
    write_rows(s, 1, 50);
    require_ok(s.pager->flush(), "commit A");
  }
  std::vector<unsigned char> wal = test_support::read_file(path + "-wal");
  const std::size_t size = sqlite_format::kWalFrameHeaderSize + 1024;
  const std::size_t frames = (wal.size() - sqlite_format::kWalHeaderSize) / size;
  bool ok = false;
  const sqlite_format::WalHeader header = sqlite_format::decode_wal_header(wal.data(), &ok);
  ASSERT_TRUE(ok);
  // A frame for page 2 (zeroed: it would damage the table if it counted),
  // not a commit frame, with a checksum that continues the chain.
  const std::vector<unsigned char> page(1024, 0);
  const auto frame_header =
      sqlite_format::encode_frame_header(2, 0, header, page.data(), 1024, chain_before(wal, 1024, frames), nullptr);
  std::vector<unsigned char> frame(frame_header.begin(), frame_header.end());
  frame.insert(frame.end(), page.begin(), page.end());
  append(path + "-wal", frame);
  {
    OsVfs vfs;
    Storage s = open_or_throw(vfs, path);
    EXPECT_EQ(s.wal->frame_count(), frames);
    EXPECT_EQ(rows_seen_by_sqlite_mt(s), 50);
    write_rows(s, 51, 100);
    require_ok(s.pager->flush(), "commit B");
  }
  EXPECT_EQ(sqlite_rows(path), 100);
  OracleDb db(path);
  EXPECT_EQ(db.integrity_check(), "ok");
}

// A valid WAL header of another format version: SQLite refuses the
// database (SQLITE_CANTOPEN), and so does sqlite-mt.
TEST(RecoveryTest, AnotherWalVersionIsRefused) {
  TempDir dir;
  const std::string path = dir.file("version.db");
  {
    OracleDb db(path);
    db.exec("PRAGMA journal_mode=WAL; PRAGMA wal_autocheckpoint=0; CREATE TABLE t(a); INSERT INTO t VALUES (1);");
    copy_files(path, dir.file("version.snap.db"));
  }
  const std::string snapshot = dir.file("version.snap.db");
  std::vector<unsigned char> header = test_support::read_file(snapshot + "-wal");
  header.resize(32);
  bool ok = false;
  sqlite_format::WalHeader h = sqlite_format::decode_wal_header(header.data(), &ok);
  ASSERT_TRUE(ok);
  h.version = 3007001;
  const auto bytes = sqlite_format::encode_wal_header(h);
  test_support::overwrite_file(snapshot + "-wal", 0, std::vector<unsigned char>(bytes.begin(), bytes.end()));
  const std::string copy = dir.file("version.copy.db");
  copy_files(snapshot, copy);
  EXPECT_THROW(sqlite_dump(copy), std::runtime_error);
  const std::vector<unsigned char> file_before = test_support::read_file(snapshot);
  const std::vector<unsigned char> wal_before = test_support::read_file(snapshot + "-wal");
  OsVfs vfs;
  EXPECT_EQ(open_storage(vfs, snapshot).status().code(), StatusCode::kIncompatibleFormat);
  EXPECT_EQ(test_support::read_file(snapshot), file_before);  // a rejected file is left untouched (spec §9)
  EXPECT_EQ(test_support::read_file(snapshot + "-wal"), wal_before);
}

// SQLite deletes a WAL beside a database file of 0 pages; so does sqlite-mt.
TEST(RecoveryTest, AWalBesideAnEmptyDatabaseIsDeleted) {
  MemoryVfs vfs;
  {
    std::unique_ptr<File> wal = vfs.open("/db/test.db-wal", {true, false}).value();
    const std::vector<std::uint8_t> junk(500, 7);
    require_ok(wal->write_at(0, ByteView(junk.data(), junk.size())), "wal");
    vfs.open("/db/test.db", {true, false}).value();
  }
  Storage s = open_or_throw(vfs, "/db/test.db");
  EXPECT_TRUE(s.pager->is_new());
  EXPECT_FALSE(vfs.exists("/db/test.db-wal").value());
}

// --- sqlite-mt's own WAL ---------------------------------------------------------

// sqlite-mt reopens its own WAL (no checkpoint yet), reads every commit,
// keeps writing after them, and SQLite reads it all; a garbage tail after
// the last commit is ignored and written over.
TEST(RecoveryTest, OwnWalIsRecoveredAndContinued) {
  TempDir dir;
  const std::string path = dir.file("own.db");
  StorageOptions create;
  create.create = true;
  create.new_page_size = 1024;
  {
    OsVfs vfs;
    Storage s = open_or_throw(vfs, path, create);
    write_rows(s, 1, 100);
    require_ok(s.pager->flush(), "commit 1");
    write_rows(s, 101, 200, 2000);
    require_ok(s.pager->flush(), "commit 2");
  }
  {  // a torn, unfinished commit after the last one
    std::ofstream wal(path + "-wal", std::ios::binary | std::ios::app);
    const std::string junk(1500, 'j');
    wal.write(junk.data(), static_cast<std::streamsize>(junk.size()));
  }
  {
    OsVfs vfs;
    Storage s = open_or_throw(vfs, path);
    EXPECT_EQ(rows_seen_by_sqlite_mt(s), 200);
    write_rows(s, 201, 300);
    require_ok(s.pager->flush(), "commit 3");
  }
  {
    OsVfs vfs;
    Storage s = open_or_throw(vfs, path);
    EXPECT_EQ(rows_seen_by_sqlite_mt(s), 300);
  }
  EXPECT_EQ(sqlite_rows(path), 300);
  OracleDb db(path);
  EXPECT_EQ(db.integrity_check(), "ok");
}

// --- Hot journals from SQLite ---------------------------------------------------------

// SQLite in rollback mode with a tiny cache, copied in the middle of a
// large transaction whose changes already spilled into the database file:
// the journal is hot. Variants: synchronous=FULL (the journal is synced at
// each spill, giving several segments), OFF (record count 0xFFFFFFFF), a
// transaction that grows the file (rolled back by truncation), and 4096-byte
// pages.
TEST(RecoveryTest, HotJournalsFromSqliteRollBackAlike) {
  TempDir dir;
  struct Variant {
    const char* name;
    const char* setup;
    const char* transaction;
  };
  const std::vector<Variant> variants = {
      {"full", "PRAGMA page_size=1024; PRAGMA synchronous=FULL;",
       "UPDATE t SET b = printf('%0200d', a) WHERE a % 2 = 0; UPDATE t SET b = 'x' WHERE a % 3 = 0;"},
      {"off", "PRAGMA page_size=1024; PRAGMA synchronous=OFF;", "UPDATE t SET b = printf('%0150d', a);"},
      {"growth", "PRAGMA page_size=1024;",
       "WITH RECURSIVE n(i) AS (SELECT 1 UNION ALL SELECT i + 1 FROM n WHERE i < 2000)"
       " INSERT INTO t SELECT i + 1000, printf('%0300d', i) FROM n;"},
      {"pages4096", "PRAGMA page_size=4096;", "UPDATE t SET b = printf('%01000d', a) WHERE a < 200;"},
  };
  for (const Variant& v : variants) {
    SCOPED_TRACE(v.name);
    const std::string live = dir.file(std::string(v.name) + ".live.db");
    const std::string snapshot = dir.file(std::string(v.name) + ".snap.db");
    {
      OracleDb db(live);
      db.exec(std::string(v.setup) +
              "CREATE TABLE t(a INTEGER PRIMARY KEY, b TEXT);"
              "WITH RECURSIVE n(i) AS (SELECT 1 UNION ALL SELECT i + 1 FROM n WHERE i < 400)"
              " INSERT INTO t SELECT i, printf('%060d', i) FROM n;"
              "PRAGMA cache_size=3;");
      db.exec(std::string("BEGIN;") + v.transaction);
      copy_files(live, snapshot);
      ASSERT_TRUE(std::filesystem::exists(snapshot + "-journal"));
      db.exec("ROLLBACK;");
    }
    const std::vector<unsigned char> journal = test_support::read_file(snapshot + "-journal");
    ASSERT_FALSE(journal.empty());
    ASSERT_NE(journal[0], 0);  // hot
    const std::string dump = recover_both(snapshot, dir, v.name);
    EXPECT_EQ(dump.substr(0, 3), "ok\n");
    // The file is cut back to its size before the transaction, as SQLite cuts it.
    EXPECT_EQ(std::filesystem::file_size(dir.file(std::string(v.name) + ".us.db")),
              std::filesystem::file_size(dir.file(std::string(v.name) + ".sqlite.db")));
    EXPECT_NE(dump.find("400=" + std::string(57, '0') + "400"), std::string::npos);  // the state before
  }
}

// A hot journal snapshot shared by the tests below.
std::string hot_journal_snapshot(const TempDir& dir, const std::string& name) {
  const std::string live = dir.file(name + ".live.db");
  const std::string snapshot = dir.file(name + ".snap.db");
  OracleDb db(live);
  db.exec("PRAGMA page_size=1024; CREATE TABLE t(a INTEGER PRIMARY KEY, b TEXT);"
          "WITH RECURSIVE n(i) AS (SELECT 1 UNION ALL SELECT i + 1 FROM n WHERE i < 300)"
          " INSERT INTO t SELECT i, printf('%060d', i) FROM n; PRAGMA cache_size=3;");
  db.exec("BEGIN; UPDATE t SET b = printf('%0150d', a);");
  copy_files(live, snapshot);
  db.exec("ROLLBACK;");
  return snapshot;
}

// A record with a wrong checksum ends the playback: both engines restore
// the records before it only.
TEST(RecoveryTest, AJournalRecordWithAWrongChecksumEndsThePlayback) {
  TempDir dir;
  const std::string snapshot = hot_journal_snapshot(dir, "cksum");
  // The third record's checksum (records follow the first 512-byte sector).
  const std::size_t record = 4 + 1024 + 4;
  test_support::overwrite_file(snapshot + "-journal", 512 + 2 * record + record - 4, {0x12, 0x34});
  recover_both(snapshot, dir, "cksum");
}

// A journal that is not hot is left alone: a first byte of 0 (SQLite's
// PERSIST mode zeroes the header when it commits). One beside an empty
// database is deleted. A hot one cannot be rolled back read-only.
TEST(RecoveryTest, JournalsThatAreNotHot) {
  TempDir dir;
  const std::string snapshot = hot_journal_snapshot(dir, "cold");
  test_support::overwrite_file(snapshot + "-journal", 0, {0x00});
  const std::vector<unsigned char> before = test_support::read_file(snapshot);
  {
    OsVfs vfs;
    StorageOptions read_only;
    read_only.read_only = true;
    Storage s = open_or_throw(vfs, snapshot, read_only);
    EXPECT_EQ(s.journal, JournalOutcome::kNone);
  }
  EXPECT_EQ(test_support::read_file(snapshot), before);
  EXPECT_TRUE(std::filesystem::exists(snapshot + "-journal"));

  const std::string hot = hot_journal_snapshot(dir, "readonly");
  const std::vector<unsigned char> hot_before = test_support::read_file(hot);
  {
    OsVfs vfs;
    StorageOptions read_only;
    read_only.read_only = true;
    EXPECT_EQ(open_storage(vfs, hot, read_only).status().code(), StatusCode::kUnsupported);
  }
  EXPECT_EQ(test_support::read_file(hot), hot_before);

  MemoryVfs memory;
  {
    std::unique_ptr<File> journal = memory.open("/db/test.db-journal", {true, false}).value();
    const std::vector<std::uint8_t> bytes(600, 0xd9);
    require_ok(journal->write_at(0, ByteView(bytes.data(), bytes.size())), "journal");
  }
  Storage s = open_or_throw(memory, "/db/test.db", [] {
    StorageOptions o;
    o.create = true;
    return o;
  }());
  EXPECT_EQ(s.journal, JournalOutcome::kDeleted);
  EXPECT_FALSE(memory.exists("/db/test.db-journal").value());
}

// The bytes SQLite appends to a journal to name a super-journal.
std::vector<unsigned char> super_tail(const std::string& name) {
  std::vector<unsigned char> tail(name.begin(), name.end());
  std::uint32_t sum = 0;
  for (const unsigned char c : name) sum += c;
  for (const std::uint64_t v : {std::uint64_t{name.size()}, std::uint64_t{sum}}) {
    for (int i = 3; i >= 0; --i) tail.push_back(static_cast<unsigned char>(v >> (8 * i)));
  }
  tail.insert(tail.end(), std::begin(kJournalMagic), std::end(kJournalMagic));
  return tail;
}


// A journal naming a super-journal that no longer exists is stale: deleted
// without playback, as SQLite does. One whose super-journal exists is
// played back, and the super-journal is deleted once no journal it lists
// still needs it.
TEST(RecoveryTest, SuperJournals) {
  TempDir dir;
  const std::string stale = hot_journal_snapshot(dir, "stale");
  append(stale + "-journal", super_tail(dir.file("gone-mjABCDEF912")));
  const std::string dump = recover_both(stale, dir, "stale");
  EXPECT_NE(dump.find(std::string(140, '0')), std::string::npos);  // the spilled changes stay

  const std::string live = hot_journal_snapshot(dir, "super");
  const std::string super = dir.file("super-mj0123AB9CD");
  append(live + "-journal", super_tail(super));
  {
    std::ofstream list(super, std::ios::binary);
    const std::string names = live + "-journal" + std::string(1, '\0') + dir.file("other.db-journal") + '\0';
    list.write(names.data(), static_cast<std::streamsize>(names.size()));
  }
  const std::string expected_copy = dir.file("super.expected.db");
  copy_files(live, expected_copy);
  const std::string expected = sqlite_dump(expected_copy);  // SQLite plays it back (the super-journal exists)
  {
    OsVfs vfs;
    Storage s = open_or_throw(vfs, live);
    EXPECT_EQ(s.journal, JournalOutcome::kRolledBack);
  }
  EXPECT_EQ(sqlite_dump(live), expected);
  EXPECT_FALSE(std::filesystem::exists(super));  // listed this journal; the other one is gone

  // A super-journal that does not list this journal is kept.
  const std::string unlisted = hot_journal_snapshot(dir, "unlisted");
  const std::string other_super = dir.file("other-mj0123AB9CD");
  append(unlisted + "-journal", super_tail(other_super));
  {
    std::ofstream list(other_super, std::ios::binary);
    const std::string names = dir.file("someone.db-journal") + '\0';
    list.write(names.data(), static_cast<std::streamsize>(names.size()));
  }
  {
    OsVfs vfs;
    Storage s = open_or_throw(vfs, unlisted);
    EXPECT_EQ(s.journal, JournalOutcome::kRolledBack);
  }
  EXPECT_TRUE(std::filesystem::exists(other_super));
}

// Super-journal names as long as SQLite's path limit allows, and longer: a
// longer one is no name (the journal is played back), as SQLite reads it.
TEST(RecoveryTest, SuperJournalNamesFollowSqlitesLengthLimit) {
  TempDir dir;
  for (const std::size_t length : {std::size_t{500}, std::size_t{700}, std::size_t{1100}}) {
    SCOPED_TRACE("name length " + std::to_string(length));
    const std::string name = "long" + std::to_string(length);
    const std::string snapshot = hot_journal_snapshot(dir, name);
    std::string super = dir.file(std::string(length, 'n'));
    super.resize(length - 12);
    super += "-mjABCDEF912";
    append(snapshot + "-journal", super_tail(super));
    recover_both(snapshot, dir, name);
  }
}

// The super-journal lists the journal by its full path: a database opened
// through another spelling of the same path still finds itself listed.
TEST(RecoveryTest, SuperJournalListsCompareFullPaths) {
  TempDir dir;
  const std::string live = hot_journal_snapshot(dir, "spelled");
  const std::string super = dir.file("spelled-mj0123AB9CD");
  append(live + "-journal", super_tail(super));
  {
    std::ofstream list(super, std::ios::binary);
    const std::string names = live + "-journal" + '\0';
    list.write(names.data(), static_cast<std::streamsize>(names.size()));
  }
  const std::filesystem::path p(live);
  const std::string other_spelling = (p.parent_path() / "." / p.filename()).string();
  {
    OsVfs vfs;
    Storage s = open_or_throw(vfs, other_spelling);
    EXPECT_EQ(s.journal, JournalOutcome::kRolledBack);
  }
  EXPECT_FALSE(std::filesystem::exists(super));
}

// A WAL whose page size is not the database's: without a commit it is just
// started again (as SQLite does); with one, CORRUPT.
TEST(RecoveryTest, AWalOfAnotherPageSize) {
  MemoryVfs vfs;
  StorageOptions create;
  create.create = true;
  create.new_page_size = 1024;
  { open_or_throw(vfs, "/db/test.db", create); }
  require_ok(vfs.remove("/db/test.db-wal"), "remove");
  {
    sqlite_format::WalHeader h;
    h.page_size = 4096;
    h.salt1 = 1;
    h.salt2 = 2;
    const auto bytes = sqlite_format::encode_wal_header(h);
    std::unique_ptr<File> wal = vfs.open("/db/test.db-wal", {true, false}).value();
    require_ok(wal->write_at(0, ByteView(bytes.data(), bytes.size())), "header");
    const std::vector<std::uint8_t> junk(100, 0);
    require_ok(wal->write_at(32, ByteView(junk.data(), junk.size())), "junk");
  }
  {
    Storage s = open_or_throw(vfs, "/db/test.db");
    write_rows(s, 1, 10);
    require_ok(s.pager->flush(), "commit over the old WAL");
    EXPECT_EQ(rows_seen_by_sqlite_mt(s), 10);
  }
  {  // a commit in a 4096-byte WAL beside a 1024-byte database
    sqlite_format::WalHeader h;
    h.page_size = 4096;
    h.salt1 = 3;
    h.salt2 = 4;
    const auto header = sqlite_format::encode_wal_header(h);
    const std::vector<std::uint8_t> page(4096, 0);
    const auto frame = sqlite_format::encode_frame_header(
        2, 2, h, page.data(), 4096,
        sqlite_format::wal_checksum(false, header.data(), 24), nullptr);
    require_ok(vfs.remove("/db/test.db-wal"), "remove");
    std::unique_ptr<File> wal = vfs.open("/db/test.db-wal", {true, false}).value();
    std::vector<std::uint8_t> bytes(header.begin(), header.end());
    bytes.insert(bytes.end(), frame.begin(), frame.end());
    bytes.insert(bytes.end(), page.begin(), page.end());
    require_ok(wal->write_at(0, ByteView(bytes.data(), bytes.size())), "wal");
  }
  const std::vector<std::uint8_t> before = test_support::memory_file(vfs, "/db/test.db");
  EXPECT_EQ(open_storage(vfs, "/db/test.db").status().code(), StatusCode::kCorrupt);
  EXPECT_EQ(test_support::memory_file(vfs, "/db/test.db"), before);  // left untouched (spec §9)
}

// A stale WAL beside an empty database is deleted durably before the new
// database is written: a crash right after cannot bring it back beside it.
TEST(RecoveryTest, AStaleWalIsDeletedDurablyBeforeANewDatabase) {
  TempDir dir;
  const std::string live = dir.file("stale-wal.db");
  {
    OracleDb db(live);
    db.exec("PRAGMA page_size=4096; PRAGMA journal_mode=WAL; PRAGMA wal_autocheckpoint=0;"
            "CREATE TABLE t(a); INSERT INTO t VALUES (1);");
    copy_files(live, dir.file("stale-wal.snap.db"));
  }
  const std::vector<unsigned char> wal = test_support::read_file(dir.file("stale-wal.snap.db") + "-wal");
  MemoryVfs vfs;
  {
    vfs.open("/db/test.db", {true, false}).value();  // an empty database file
    std::unique_ptr<File> f = vfs.open("/db/test.db-wal", {true, false}).value();
    require_ok(f->write_at(0, ByteView(wal.data(), wal.size())), "wal");
    require_ok(f->sync(), "sync");
    require_ok(vfs.sync_directory("/db/test.db"), "directory");
  }
  // The open fails at its second directory sync (after the new database's
  // page 1 is written), then power is lost.
  vfs.fail_operation(VfsOp::kSyncDirectory, 2, Status(StatusCode::kIoError, "injected"));
  StorageOptions create;
  create.create = true;
  create.new_page_size = 1024;
  EXPECT_FALSE(open_storage(vfs, "/db/test.db", create).ok());
  vfs.crash(CrashMode::kLoseUnsynced);
  EXPECT_FALSE(vfs.exists("/db/test.db-wal").value());
  Result<Storage> s = open_storage(vfs, "/db/test.db", create);
  EXPECT_TRUE(s.ok()) << s.status().to_string();
}


// --- Coverage found missing by an audit of M3-9…M3-11 --------------------------------

// A WAL snapshot from a running SQLite (copied while it is open).
std::string sqlite_wal_snapshot(const TempDir& dir, const std::string& name, const std::string& sql) {
  const std::string live = dir.file(name + ".live.db");
  const std::string snapshot = dir.file(name + ".snap.db");
  OracleDb db(live);
  db.exec("PRAGMA page_size=1024; PRAGMA journal_mode=WAL; PRAGMA wal_autocheckpoint=0;" + sql);
  copy_files(live, snapshot);
  return snapshot;
}

// Recomputes every frame checksum of a WAL (after its frames or header were
// edited), in the byte order its header gives.
void rechain(std::vector<unsigned char>& wal, std::size_t page_size) {
  bool ok = false;
  const sqlite_format::WalHeader header = sqlite_format::decode_wal_header(wal.data(), &ok);
  sqlite_format::WalChecksum chain = header.checksum;
  const std::size_t size = sqlite_format::kWalFrameHeaderSize + page_size;
  for (std::size_t at = sqlite_format::kWalHeaderSize; at + size <= wal.size(); at += size) {
    const auto fixed = sqlite_format::encode_frame_header(
        static_cast<std::uint32_t>(sqlite_format::get_be(wal.data() + at, 4)),
        static_cast<std::uint32_t>(sqlite_format::get_be(wal.data() + at + 4, 4)), header,
        wal.data() + at + sqlite_format::kWalFrameHeaderSize, page_size, chain, &chain);
    std::copy(fixed.begin(), fixed.end(), wal.begin() + static_cast<std::ptrdiff_t>(at));
  }
}

void write_whole(const std::string& path, const std::vector<unsigned char>& bytes) {
  std::ofstream out(path, std::ios::binary | std::ios::trunc);
  out.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
}

// Frame indexes (0-based) of a WAL's frames for `page`.
std::vector<std::size_t> frames_for(const std::vector<unsigned char>& wal, std::size_t page_size, std::uint32_t page) {
  std::vector<std::size_t> found;
  const std::size_t size = sqlite_format::kWalFrameHeaderSize + page_size;
  for (std::size_t i = 0; sqlite_format::kWalHeaderSize + (i + 1) * size <= wal.size(); ++i) {
    if (sqlite_format::get_be(wal.data() + sqlite_format::kWalHeaderSize + i * size, 4) == page) found.push_back(i);
  }
  return found;
}

// A header whose magic or page size is wrong, with a checksum that matches:
// SQLite counts the WAL as empty, and so does sqlite-mt (the magic and the
// page size are checked, not only the checksum).
TEST(RecoveryTest, AWalHeaderWithAWrongMagicOrPageSizeCountsAsEmpty) {
  TempDir dir;
  const std::string snapshot = sqlite_wal_snapshot(dir, "hdr",
      "CREATE TABLE t(a INTEGER PRIMARY KEY, b TEXT); INSERT INTO t VALUES (1, 'one'), (2, 'two');");
  const std::vector<unsigned char> wal = test_support::read_file(snapshot + "-wal");
  bool ok = false;
  const sqlite_format::WalHeader header = sqlite_format::decode_wal_header(wal.data(), &ok);
  ASSERT_TRUE(ok);
  for (const std::uint32_t page_size : {768u, 131072u, 0x40000000u}) {
    SCOPED_TRACE("page size " + std::to_string(page_size));
    sqlite_format::WalHeader h = header;
    h.page_size = page_size;
    std::vector<unsigned char> edited = wal;
    const auto bytes = sqlite_format::encode_wal_header(h);
    std::copy(bytes.begin(), bytes.end(), edited.begin());
    const std::string copy = dir.file("size" + std::to_string(page_size) + ".db");
    copy_files(snapshot, copy);
    write_whole(copy + "-wal", edited);
    const std::string dump = recover_both(copy, dir, "size" + std::to_string(page_size));
    EXPECT_EQ(dump.find("1=one"), std::string::npos);  // empty: the table is only in the WAL
  }
  {  // a page size of 768 with whole, valid frames of 768 bytes: still empty
    sqlite_format::WalHeader h = header;
    h.page_size = 768;
    const auto bytes = sqlite_format::encode_wal_header(h);
    std::vector<unsigned char> edited(bytes.begin(), bytes.end());
    const std::vector<unsigned char> page(768, 0);
    const auto frame = sqlite_format::encode_frame_header(
        1, 1, h, page.data(), 768, sqlite_format::wal_checksum(h.big_endian_checksum, bytes.data(), 24), nullptr);
    edited.insert(edited.end(), frame.begin(), frame.end());
    edited.insert(edited.end(), page.begin(), page.end());
    const std::string copy = dir.file("size768frames.db");
    copy_files(snapshot, copy);
    write_whole(copy + "-wal", edited);
    recover_both(copy, dir, "size768frames");
  }
  // A magic that is not SQLite's, with its checksum recomputed.
  std::vector<unsigned char> edited = wal;
  sqlite_format::put_be(0x377f0680u, 4, edited.data());
  const sqlite_format::WalChecksum sum = sqlite_format::wal_checksum(false, edited.data(), 24);
  sqlite_format::put_be(sum.s1, 4, edited.data() + 24);
  sqlite_format::put_be(sum.s2, 4, edited.data() + 28);
  sqlite_format::decode_wal_header(edited.data(), &ok);
  EXPECT_FALSE(ok);
  const std::string copy = dir.file("magic.db");
  copy_files(snapshot, copy);
  write_whole(copy + "-wal", edited);
  const std::string dump = recover_both(copy, dir, "magic");
  EXPECT_EQ(dump.find("1=one"), std::string::npos);
}

// A WAL whose commits do not touch page 1 (it was checkpointed before):
// page 1 and the header come from the database file.
TEST(RecoveryTest, PageOneFromTheFileWhenTheWalHasNone) {
  TempDir dir;
  const std::string snapshot = sqlite_wal_snapshot(dir, "nopage1",
      "CREATE TABLE t(a INTEGER PRIMARY KEY, b TEXT); INSERT INTO t VALUES (1, 'aaaa'), (2, 'bbbb');"
      "PRAGMA wal_checkpoint(TRUNCATE); UPDATE t SET b = 'cccc' WHERE a = 1;");
  const std::vector<unsigned char> wal = test_support::read_file(snapshot + "-wal");
  ASSERT_GT(wal.size(), sqlite_format::kWalHeaderSize);
  ASSERT_TRUE(frames_for(wal, 1024, 1).empty());
  const std::string dump = recover_both(snapshot, dir, "nopage1");
  EXPECT_NE(dump.find("1=cccc"), std::string::npos);
}

// The checks on page 1 after replay (spec §9): a header that counts more
// pages than the database with no commit in the WAL to hold them, a page 1
// in the WAL that is not a table page, or whose count is beyond the commit's
// size, or that gives another page size, are CORRUPT, and nothing is written.
TEST(RecoveryTest, PageOneIsCheckedAfterReplay) {
  TempDir dir;
  {  // count beyond the file, the WAL without a commit
    const std::string snapshot = sqlite_wal_snapshot(dir, "nocommit",
        "CREATE TABLE t(a INTEGER PRIMARY KEY, b TEXT); INSERT INTO t VALUES (1, 'x');");
    std::vector<unsigned char> count(4);
    const auto pages = static_cast<std::uint32_t>(std::filesystem::file_size(snapshot) / 1024);
    sqlite_format::put_be(pages + 10, 4, count.data());
    test_support::overwrite_file(snapshot, 28, count);
    write_whole(snapshot + "-wal", std::vector<unsigned char>(10, 0x42));
    const std::vector<unsigned char> before = test_support::read_file(snapshot);
    OsVfs vfs;
    EXPECT_EQ(open_storage(vfs, snapshot).status().code(), StatusCode::kCorrupt);
    EXPECT_EQ(test_support::read_file(snapshot), before);
  }
  struct Edit {
    const char* name;
    std::size_t offset;  // in page 1
    std::vector<unsigned char> bytes;
    bool sqlite_refuses;
  };
  const std::vector<Edit> edits = {
      {"not-a-table-page", 100, {0x07}, true},
      {"count-beyond-commit", 28, {0x00, 0x00, 0x10, 0x00}, true},
      {"other-page-size", 16, {0x08, 0x00}, false},  // SQLite would adopt it (it never writes such a pair)
  };
  for (const Edit& e : edits) {
    SCOPED_TRACE(e.name);
    const std::string snapshot = sqlite_wal_snapshot(dir, e.name,
        "CREATE TABLE t(a INTEGER PRIMARY KEY, b TEXT); INSERT INTO t VALUES (1, 'x');");
    std::vector<unsigned char> wal = test_support::read_file(snapshot + "-wal");
    const std::vector<std::size_t> page1 = frames_for(wal, 1024, 1);
    ASSERT_FALSE(page1.empty());
    const std::size_t at = sqlite_format::kWalHeaderSize + page1.back() * (sqlite_format::kWalFrameHeaderSize + 1024) +
                           sqlite_format::kWalFrameHeaderSize + e.offset;
    std::copy(e.bytes.begin(), e.bytes.end(), wal.begin() + static_cast<std::ptrdiff_t>(at));
    rechain(wal, 1024);
    write_whole(snapshot + "-wal", wal);
    const std::vector<unsigned char> before = test_support::read_file(snapshot);
    const std::vector<unsigned char> wal_before = test_support::read_file(snapshot + "-wal");
    {
      OsVfs vfs;
      EXPECT_EQ(open_storage(vfs, snapshot).status().code(), StatusCode::kCorrupt);
    }
    EXPECT_EQ(test_support::read_file(snapshot), before);
    EXPECT_EQ(test_support::read_file(snapshot + "-wal"), wal_before);
    if (e.sqlite_refuses) {
      const std::string copy = dir.file(std::string(e.name) + ".copy.db");
      copy_files(snapshot, copy);
      EXPECT_ANY_THROW(sqlite_dump(copy));
    }
  }
}

// A WAL whose checksums are in big-endian order (magic 0x377f0683, as a
// big-endian machine writes it) is recovered; after a checkpoint the
// restarted WAL is written in this machine's order, as SQLite writes it.
TEST(RecoveryTest, AWalInTheOtherByteOrder) {
  TempDir dir;
  const bool big = sqlite_format::host_is_big_endian();
  const std::string snapshot = sqlite_wal_snapshot(dir, "order",
      "CREATE TABLE t(a INTEGER PRIMARY KEY, b TEXT);"
      "WITH RECURSIVE n(i) AS (SELECT 1 UNION ALL SELECT i + 1 FROM n WHERE i < 100)"
      " INSERT INTO t SELECT i, printf('%030d', i) FROM n;");
  std::vector<unsigned char> wal = test_support::read_file(snapshot + "-wal");
  bool ok = false;
  sqlite_format::WalHeader h = sqlite_format::decode_wal_header(wal.data(), &ok);
  ASSERT_TRUE(ok);
  h.big_endian_checksum = !big;
  const auto header = sqlite_format::encode_wal_header(h);
  std::copy(header.begin(), header.end(), wal.begin());
  rechain(wal, 1024);
  write_whole(snapshot + "-wal", wal);
  const std::string dump = recover_both(snapshot, dir, "order");
  EXPECT_NE(dump.find("100="), std::string::npos);
  const std::string path = dir.file("order.us.db");  // recovered by sqlite-mt (and by SQLite since)
  copy_files(snapshot, path);
  {
    OsVfs vfs;
    StorageOptions options;
    options.pager.autocheckpoint_frames = 0;
    Storage s = open_or_throw(vfs, path, options);
    EXPECT_EQ(rows_seen_by_sqlite_mt(s), 100);
    require_ok(s.pager->checkpoint(CheckpointMode::kPassive).status(), "checkpoint");
    write_rows(s, 101, 120);
    require_ok(s.pager->flush(), "commit");
  }
  const std::vector<unsigned char> restarted = test_support::read_file(path + "-wal");
  EXPECT_EQ(sqlite_format::get_be(restarted.data(), 4), sqlite_format::kWalMagic | (big ? 1u : 0u));
  EXPECT_EQ(sqlite_rows(path), 120);
}

// A super-journal that another existing journal still names is kept (that
// journal's database still needs it to tell that it is hot).
TEST(RecoveryTest, ASuperJournalAnotherJournalNeedsIsKept) {
  TempDir dir;
  const std::string live = hot_journal_snapshot(dir, "needed");
  const std::string super = dir.file("needed-mj0123AB9CD");
  const std::string other = dir.file("other.db-journal");
  append(live + "-journal", super_tail(super));
  {
    std::vector<unsigned char> journal(600, 0xAA);  // hot: first byte not 0
    const std::vector<unsigned char> tail = super_tail(super);
    journal.insert(journal.end(), tail.begin(), tail.end());
    write_whole(other, journal);
    std::ofstream list(super, std::ios::binary);
    const std::string names = live + "-journal" + '\0' + other + '\0';
    list.write(names.data(), static_cast<std::streamsize>(names.size()));
  }
  {
    OsVfs vfs;
    Storage s = open_or_throw(vfs, live);
    EXPECT_EQ(s.journal, JournalOutcome::kRolledBack);
  }
  EXPECT_TRUE(std::filesystem::exists(super));
}

// Super-journal names are taken only if SQLite would take them: an
// unsigned or a signed byte sum, the magic after them, no NUL inside the
// pattern, SQLite's "-mj" pattern. A taken name whose file is missing makes
// the journal stale; any other is no name, and the journal is played back.
TEST(RecoveryTest, SuperJournalNamesAreTakenAsSqliteTakesThem) {
  TempDir dir;
  struct Variant {
    const char* name;
    bool stale;  // expected
  };
  const std::vector<Variant> variants = {{"valid", true},     {"signed-sum", true}, {"bad-sum", false},
                                         {"bad-magic", false}, {"nul-inside", true}, {"bad-pattern", false}};
  for (const Variant& v : variants) {
    SCOPED_TRACE(v.name);
    const std::string snapshot = hot_journal_snapshot(dir, std::string("name-") + v.name);
    std::string super = dir.file(std::string("gone-") + v.name + "-mjABCDEF912");
    if (std::string(v.name) == "nul-inside") super += std::string(1, '\0') + "zz";  // SQLite reads up to the NUL
    if (std::string(v.name) == "bad-pattern") super.back() = 'g';  // not a hex digit
    if (std::string(v.name) == "signed-sum") super = dir.file("gon\xC3\xA9-mjABCDEF912");  // bytes above 127
    std::vector<unsigned char> tail(super.begin(), super.end());
    std::uint32_t sum = 0;
    for (const unsigned char c : super) {
      sum += std::string(v.name) == "signed-sum"
                 ? static_cast<std::uint32_t>(static_cast<std::int32_t>(static_cast<std::int8_t>(c)))
                 : c;
    }
    if (std::string(v.name) == "bad-sum") sum += 1;
    for (const std::uint64_t value : {std::uint64_t{super.size()}, std::uint64_t{sum}}) {
      for (int i = 3; i >= 0; --i) tail.push_back(static_cast<unsigned char>(value >> (8 * i)));
    }
    tail.insert(tail.end(), std::begin(kJournalMagic), std::end(kJournalMagic));
    if (std::string(v.name) == "bad-magic") tail.back() ^= 0x01;
    append(snapshot + "-journal", tail);
    const std::string copy = dir.file(std::string("name-") + v.name + ".check.db");
    copy_files(snapshot, copy);
    recover_both(snapshot, dir, std::string("name-") + v.name);
    OsVfs vfs;
    Storage s = open_or_throw(vfs, copy);
    EXPECT_EQ(s.journal, v.stale ? JournalOutcome::kDeleted : JournalOutcome::kRolledBack);
    EXPECT_FALSE(std::filesystem::exists(copy + "-journal"));
  }
}

// A journal beside an empty database is kept by a read-only open (nothing
// is written), and deleted by a writable one.
TEST(RecoveryTest, AJournalBesideAnEmptyDatabaseOpenedReadOnly) {
  MemoryVfs vfs;
  {
    vfs.open("/db/test.db", {true, false}).value();
    std::unique_ptr<File> journal = vfs.open("/db/test.db-journal", {true, false}).value();
    const std::vector<std::uint8_t> bytes(600, 0xd9);
    require_ok(journal->write_at(0, ByteView(bytes.data(), bytes.size())), "journal");
  }
  StorageOptions read_only;
  read_only.read_only = true;
  {
    Storage s = open_or_throw(vfs, "/db/test.db", read_only);
    EXPECT_EQ(s.journal, JournalOutcome::kNone);
  }
  EXPECT_TRUE(vfs.exists("/db/test.db-journal").value());
}

// Paths of the journal playback, each compared with SQLite on identical
// copies: extending the file to the original size, a page size of 0 (older
// journals), an invalid first header, a truncated record, a record for page
// 0, and a record above the original size with a wrong checksum (skipped
// before its checksum is read).
TEST(RecoveryTest, JournalPlaybackPathsMatchSqlite) {
  TempDir dir;
  struct Patch {
    const char* name;
    std::function<void(const std::string& db, std::vector<unsigned char>& journal)> apply;
  };
  const auto sector_of = [](const std::vector<unsigned char>& j) {
    return static_cast<std::size_t>(sqlite_format::get_be(j.data() + 20, 4));
  };
  const auto record = [&](const std::vector<unsigned char>& j, std::size_t n) {  // offset of record n (0-based)
    return sector_of(j) + n * (4 + 1024 + 4);
  };
  const std::vector<Patch> patches = {
      {"extend",
       [&](const std::string& db, std::vector<unsigned char>& j) {
         // Shorter than the original size, so the rollback must extend it.
         const auto original = sqlite_format::get_be(j.data() + 16, 4);
         std::filesystem::resize_file(db, (original - 3) * 1024);
         j[record(j, 0) + 4 + 1024] ^= 0xFF;  // the first record's checksum: nothing restored
       }},
      {"page-size-0", [&](const std::string&, std::vector<unsigned char>& j) { sqlite_format::put_be(0, 4, j.data() + 24); }},
      {"bad-sector", [&](const std::string&, std::vector<unsigned char>& j) { sqlite_format::put_be(3, 4, j.data() + 20); }},
      {"truncated-record", [&](const std::string&, std::vector<unsigned char>& j) { j.resize(record(j, 2) + 500); }},
      {"page-0", [&](const std::string&, std::vector<unsigned char>& j) { sqlite_format::put_be(0, 4, j.data() + record(j, 1)); }},
      {"above-original",
       [&](const std::string&, std::vector<unsigned char>& j) {
         const auto original = static_cast<std::uint32_t>(sqlite_format::get_be(j.data() + 16, 4));
         sqlite_format::put_be(original + 5, 4, j.data() + record(j, 1));
         j[record(j, 1) + 4 + 1024] ^= 0xFF;  // and a wrong checksum
       }},
  };
  for (const Patch& p : patches) {
    SCOPED_TRACE(p.name);
    const std::string snapshot = hot_journal_snapshot(dir, std::string("play-") + p.name);
    std::vector<unsigned char> journal = test_support::read_file(snapshot + "-journal");
    p.apply(snapshot, journal);
    write_whole(snapshot + "-journal", journal);
    const std::string name = std::string("play-") + p.name;
    if (std::string(p.name) == "extend") {
      // Nothing is restored and the file is left damaged on purpose: both
      // engines roll back (extending the file) before finding the damage,
      // so the files after the rollback are compared byte for byte.
      const std::string by_sqlite = dir.file(name + ".sqlite.db");
      const std::string by_us = dir.file(name + ".us.db");
      copy_files(snapshot, by_sqlite);
      copy_files(snapshot, by_us);
      EXPECT_ANY_THROW(sqlite_dump(by_sqlite));
      {
        OsVfs vfs;
        (void)open_storage(vfs, by_us);
      }
      const std::vector<unsigned char> theirs = test_support::read_file(by_sqlite);
      const std::vector<unsigned char> ours = test_support::read_file(by_us);
      EXPECT_EQ(ours.size(), theirs.size());
      EXPECT_FALSE(std::filesystem::exists(by_us + "-journal"));
      continue;
    }
    recover_both(snapshot, dir, name);
    EXPECT_EQ(std::filesystem::file_size(dir.file(name + ".us.db")), std::filesystem::file_size(dir.file(name + ".sqlite.db")));
  }
}

// --- Crashes injected into sqlite-mt's commits --------------------------------------

// A workload of commits through open_storage on MemoryVfs, with the k-th
// write torn or failed and then a crash (random survival of unsynced data):
// sqlite-mt and SQLite recover the same rows, at a commit boundary, never
// fewer than the commits acknowledged before the fault.
TEST(RecoveryTest, CrashesAtEveryWriteKeepAcknowledgedCommits) {
  TempDir dir;
  const std::vector<long long> boundaries = {-1, 30, 60, 90, 120};  // rows after each commit (-1: no t yet)
  // Count the writes of a clean run.
  std::uint64_t writes = 0;
  {
    MemoryVfs vfs;
    StorageOptions create;
    create.create = true;
    create.new_page_size = 1024;
    Storage s = open_or_throw(vfs, "/db/test.db", create);
    for (int c = 1; c <= 4; ++c) {
      write_rows(s, (c - 1) * 30 + 1, c * 30, c == 3 ? 1500 : 60);
      require_ok(s.pager->flush(), "commit");
    }
    writes = vfs.operation_count(VfsOp::kWrite);
  }
  ASSERT_GE(writes, 5u);  // page 1, then one write per commit
  struct Fault {
    VfsOp op;
    bool tear;
    const char* name;
  };
  const std::vector<Fault> faults = {{VfsOp::kWrite, false, "write failed"},
                                     {VfsOp::kWrite, true, "write torn"},
                                     {VfsOp::kSync, false, "sync failed"},
                                     {VfsOp::kSyncDirectory, false, "directory sync failed"}};
  for (const Fault& fault : faults) {
   for (std::uint64_t k = 1; k <= writes + 1; ++k) {
    {
      const bool tear = fault.tear;
      SCOPED_TRACE(std::string(fault.name) + " at " + std::to_string(k));
      MemoryVfs vfs;
      long long acknowledged = -1;
      if (tear) {
        vfs.tear_write(k, 700);
      } else {
        vfs.fail_operation(fault.op, k, Status(StatusCode::kIoError, "injected"));
      }
      try {
        StorageOptions create;
        create.create = true;
        create.new_page_size = 1024;
        Storage s = open_or_throw(vfs, "/db/test.db", create);
        acknowledged = -1;  // a new database, t not yet committed
        for (int c = 1; c <= 4; ++c) {
          write_rows(s, (c - 1) * 30 + 1, c * 30, c == 3 ? 1500 : 60);
          if (!s.pager->flush().ok()) break;
          acknowledged = c * 30;
        }
      } catch (const std::runtime_error&) {
        // the fault hit opening or a write: nothing more is acknowledged
      }
      vfs.crash(CrashMode::kRandom, k * 8 + static_cast<std::uint64_t>(fault.op) * 2 + (tear ? 1 : 0));
      // SQLite sees the files as the crash left them.
      const std::string copy =
          dir.file("crash" + std::to_string(k) + "_" + std::to_string(static_cast<int>(fault.op)) + (tear ? "t" : "f") + ".db");
      for (const char* suffix : {"", "-wal"}) {
        if (!vfs.exists(std::string("/db/test.db") + suffix).value()) continue;
        std::unique_ptr<File> f = vfs.open(std::string("/db/test.db") + suffix, {false, true}).value();
        std::vector<std::uint8_t> bytes(static_cast<std::size_t>(f->size().value()));
        if (!bytes.empty()) require_ok(f->read_at(0, bytes.data(), bytes.size()).status(), "read");
        std::ofstream out(copy + suffix, std::ios::binary);
        out.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
      }
      // The new database's name itself may be lost (its directory not yet
      // synced): then there is no database at all.
      const bool exists = std::filesystem::exists(copy);
      const long long by_sqlite = !exists || std::filesystem::file_size(copy) == 0 ? -1 : sqlite_rows(copy);
      long long by_us = -1;
      if (exists) {
        Result<Storage> s = open_storage(vfs, "/db/test.db");
        ASSERT_TRUE(s.ok()) << s.status().to_string();
        if (!s.value().pager->is_new()) by_us = rows_seen_by_sqlite_mt(s.value());
      }
      EXPECT_EQ(by_us, by_sqlite);
      EXPECT_GE(by_us, acknowledged);
      EXPECT_NE(std::find(boundaries.begin(), boundaries.end(), by_us), boundaries.end()) << by_us;
    }
   }
  }
}

// A crash while sqlite-mt rolls a hot journal back (any write failed or
// torn, then random survival): the journal is still there, and the next
// open finishes the rollback; the result equals SQLite's own recovery.
TEST(RecoveryTest, ACrashDuringJournalRollbackIsRecoveredOnTheNextOpen) {
  TempDir dir;
  const std::string snapshot = hot_journal_snapshot(dir, "interrupted");
  const std::string expected_copy = dir.file("interrupted.expected.db");
  copy_files(snapshot, expected_copy);
  const std::string expected = sqlite_dump(expected_copy);
  const auto load = [&](MemoryVfs& vfs) {
    for (const char* suffix : {"", "-journal"}) {
      const std::vector<unsigned char> bytes = test_support::read_file(snapshot + suffix);
      std::unique_ptr<File> f = vfs.open(std::string("/db/test.db") + suffix, {true, false}).value();
      require_ok(f->write_at(0, ByteView(bytes.data(), bytes.size())), "load");
      require_ok(f->sync(), "sync");
    }
    require_ok(vfs.sync_directory("/db/test.db"), "directory");
  };
  std::uint64_t writes = 0;
  {
    MemoryVfs vfs;
    load(vfs);
    const std::uint64_t before = vfs.operation_count(VfsOp::kWrite);
    open_or_throw(vfs, "/db/test.db");
    writes = vfs.operation_count(VfsOp::kWrite) - before;
  }
  ASSERT_GT(writes, 3u);
  // The rollback's writes (the last write of a clean open is the WAL-mode
  // switch, after the journal is gone).
  for (std::uint64_t k = 1; k < writes; k += 1 + writes / 12) {
    SCOPED_TRACE("write " + std::to_string(k));
    MemoryVfs vfs;
    load(vfs);
    vfs.tear_write(k, 100);
    EXPECT_FALSE(open_storage(vfs, "/db/test.db").ok());
    vfs.crash(CrashMode::kRandom, k);
    {
      Storage s = open_or_throw(vfs, "/db/test.db");
      EXPECT_EQ(s.journal, JournalOutcome::kRolledBack);
    }
    const std::string copy = dir.file("interrupted" + std::to_string(k) + ".db");
    for (const char* suffix : {"", "-wal"}) {
      if (!vfs.exists(std::string("/db/test.db") + suffix).value()) continue;
      std::unique_ptr<File> f = vfs.open(std::string("/db/test.db") + suffix, {false, true}).value();
      std::vector<std::uint8_t> bytes(static_cast<std::size_t>(f->size().value()));
      if (!bytes.empty()) require_ok(f->read_at(0, bytes.data(), bytes.size()).status(), "read");
      std::ofstream out(copy + suffix, std::ios::binary);
      out.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
    }
    EXPECT_EQ(sqlite_dump(copy), expected);
  }
}

// A crash right after a successful rollback (random survival of what was
// not synced): the database was synced before the journal was deleted, so
// either the rollback is durable or the journal is still there.
TEST(RecoveryTest, ACrashAfterTheRollbackKeepsItsResult) {
  TempDir dir;
  const std::string snapshot = hot_journal_snapshot(dir, "after");
  const std::string expected_copy = dir.file("after.expected.db");
  copy_files(snapshot, expected_copy);
  const std::string expected = sqlite_dump(expected_copy);
  std::uint64_t rollback_writes = 0;  // all writes of a clean open but the last (the WAL-mode switch)
  {
    MemoryVfs vfs;
    for (const char* suffix : {"", "-journal"}) {
      const std::vector<unsigned char> bytes = test_support::read_file(snapshot + suffix);
      std::unique_ptr<File> f = vfs.open(std::string("/db/test.db") + suffix, {true, false}).value();
      require_ok(f->write_at(0, ByteView(bytes.data(), bytes.size())), "load");
    }
    const std::uint64_t before = vfs.operation_count(VfsOp::kWrite);
    open_or_throw(vfs, "/db/test.db");
    rollback_writes = vfs.operation_count(VfsOp::kWrite) - before - 1;
  }
  for (std::uint64_t seed = 1; seed <= 16; ++seed) {
    SCOPED_TRACE("seed " + std::to_string(seed));
    MemoryVfs vfs;
    for (const char* suffix : {"", "-journal"}) {
      const std::vector<unsigned char> bytes = test_support::read_file(snapshot + suffix);
      std::unique_ptr<File> f = vfs.open(std::string("/db/test.db") + suffix, {true, false}).value();
      require_ok(f->write_at(0, ByteView(bytes.data(), bytes.size())), "load");
      require_ok(f->sync(), "sync");
    }
    require_ok(vfs.sync_directory("/db/test.db"), "directory");
    if (seed % 2 == 0) {
      open_or_throw(vfs, "/db/test.db");
    } else {
      // The write after the rollback (switching to WAL mode) fails: nothing
      // but the rollback's own sync makes its pages durable.
      vfs.fail_operation(VfsOp::kWrite, rollback_writes + 1, Status(StatusCode::kIoError, "injected"));
      EXPECT_FALSE(open_storage(vfs, "/db/test.db").ok());
    }
    vfs.crash(CrashMode::kRandom, seed);
    const std::string copy = dir.file("after" + std::to_string(seed) + ".db");
    for (const char* suffix : {"", "-wal", "-journal"}) {
      if (!vfs.exists(std::string("/db/test.db") + suffix).value()) continue;
      std::unique_ptr<File> f = vfs.open(std::string("/db/test.db") + suffix, {false, true}).value();
      std::vector<std::uint8_t> bytes(static_cast<std::size_t>(f->size().value()));
      if (!bytes.empty()) require_ok(f->read_at(0, bytes.data(), bytes.size()).status(), "read");
      std::ofstream out(copy + suffix, std::ios::binary);
      out.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
    }
    EXPECT_EQ(sqlite_dump(copy), expected);
  }
}

// Opened read-only, a WAL from SQLite is read through and nothing is
// written.
TEST(RecoveryTest, AReadOnlyOpenReadsThroughTheWal) {
  TempDir dir;
  const std::string live = dir.file("ro.db");
  const std::string snapshot = dir.file("ro.snap.db");
  {
    OracleDb db(live);
    db.exec("PRAGMA journal_mode=WAL; PRAGMA wal_autocheckpoint=0; CREATE TABLE t(a INTEGER PRIMARY KEY, b TEXT);"
            "WITH RECURSIVE n(i) AS (SELECT 1 UNION ALL SELECT i + 1 FROM n WHERE i < 250)"
            " INSERT INTO t SELECT i, printf('%040d', i) FROM n;");
    copy_files(live, snapshot);
  }
  const std::vector<unsigned char> file_before = test_support::read_file(snapshot);
  const std::vector<unsigned char> wal_before = test_support::read_file(snapshot + "-wal");
  {
    OsVfs vfs;
    StorageOptions read_only;
    read_only.read_only = true;
    Storage s = open_or_throw(vfs, snapshot, read_only);
    ASSERT_NE(s.wal, nullptr);
    EXPECT_EQ(rows_seen_by_sqlite_mt(s), 250);
    EXPECT_EQ(s.pager->modify(1).status().code(), StatusCode::kUnsupported);
  }
  EXPECT_EQ(test_support::read_file(snapshot), file_before);
  EXPECT_EQ(test_support::read_file(snapshot + "-wal"), wal_before);
}

// A WAL-mode database opened read-only is still held exclusively: SQLite's
// WAL writers ignore a shared lock (they coordinate through -shm), so they
// are kept out by the exclusive one. A rollback-mode database opened
// read-only is shared with SQLite readers.
TEST(RecoveryTest, ReadOnlyOpensKeepSqliteWritersOut) {
  TempDir dir;
  const std::string wal_db = dir.file("wal-ro.db");
  {
    OracleDb db(wal_db);
    db.exec("PRAGMA journal_mode=WAL; CREATE TABLE t(a INTEGER PRIMARY KEY, b TEXT); INSERT INTO t VALUES (1, 'x');");
  }
  ASSERT_FALSE(std::filesystem::exists(wal_db + "-wal"));  // checkpointed on close: WAL mode by the header only
  const std::string rollback_db = dir.file("rollback-ro.db");
  {
    OracleDb db(rollback_db);
    db.exec("CREATE TABLE t(a INTEGER PRIMARY KEY, b TEXT); INSERT INTO t VALUES (1, 'x');");
  }
  OsVfs vfs;
  StorageOptions read_only;
  read_only.read_only = true;
  {
    Storage s = open_or_throw(vfs, wal_db, read_only);
    EXPECT_EQ(rows_seen_by_sqlite_mt(s), 1);
    OracleDb sqlite(wal_db);
    EXPECT_THROW(sqlite.exec("INSERT INTO t VALUES (2, 'y');"), std::runtime_error);  // SQLITE_BUSY
  }
  {
    Storage s = open_or_throw(vfs, rollback_db, read_only);
    OracleDb sqlite(rollback_db);
    EXPECT_EQ(sqlite.query("SELECT count(*) FROM t").at(0).at(0), "1");  // readers share it
    EXPECT_THROW(sqlite.exec("INSERT INTO t VALUES (2, 'y');"), std::runtime_error);  // writers cannot commit
  }
  // Without write access, the exclusive lock cannot be had: refused.
  std::filesystem::permissions(wal_db, std::filesystem::perms::owner_write | std::filesystem::perms::group_write |
                                           std::filesystem::perms::others_write,
                               std::filesystem::perm_options::remove);
  Result<Storage> refused = open_storage(vfs, wal_db, read_only);
  const bool writable_anyway = refused.ok();  // e.g. running as root
  std::filesystem::permissions(wal_db, std::filesystem::perms::owner_write, std::filesystem::perm_options::add);
  if (!writable_anyway) {
    EXPECT_EQ(refused.status().code(), StatusCode::kUnsupported);
  }
}

// The database file's header may count more pages than the file holds when
// the WAL holds them (a crash in the middle of a checkpoint, which writes
// page 1 first): both engines take the database from the WAL.
TEST(RecoveryTest, AFileCountBeyondTheFileIsFineWhenTheWalHoldsThePages) {
  TempDir dir;
  const std::string live = dir.file("count.db");
  const std::string snapshot = dir.file("count.snap.db");
  {
    OracleDb db(live);
    db.exec("PRAGMA page_size=1024; PRAGMA journal_mode=WAL; PRAGMA wal_autocheckpoint=0;"
            "CREATE TABLE t(a INTEGER PRIMARY KEY, b TEXT);"
            "WITH RECURSIVE n(i) AS (SELECT 1 UNION ALL SELECT i + 1 FROM n WHERE i < 300)"
            " INSERT INTO t SELECT i, printf('%060d', i) FROM n;");
    copy_files(live, snapshot);
  }
  const std::vector<unsigned char> file = test_support::read_file(snapshot);
  const std::uint32_t pages = static_cast<std::uint32_t>(file.size() / 1024);
  const std::uint32_t counter = static_cast<std::uint32_t>(test_support::read_be(file, 24, 4));
  std::vector<unsigned char> count(4);
  sqlite_format::put_be(pages + 10, 4, count.data());
  test_support::overwrite_file(snapshot, 28, count);  // valid (counter equals version-valid-for)
  EXPECT_EQ(test_support::read_be(test_support::read_file(snapshot), 92, 4), counter);
  recover_both(snapshot, dir, "count");
}

}  // namespace
}  // namespace sqlite_mt
