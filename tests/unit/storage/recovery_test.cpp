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
#include "vfs/memory_vfs.h"
#include "vfs/os_vfs.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <fstream>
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
  OsVfs vfs;
  EXPECT_EQ(open_storage(vfs, snapshot).status().code(), StatusCode::kIncompatibleFormat);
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
  EXPECT_EQ(open_storage(vfs, "/db/test.db").status().code(), StatusCode::kCorrupt);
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
