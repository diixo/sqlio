// Failure paths of WAL commits, checkpoints and close (roadmap M3-9…M3-11;
// spec §10.1, §12): what each failure leaves behind, checked after a crash
// with both engines. Found missing by a coverage audit of those tasks.

#include "format/wal_format.h"
#include "support/storage_test_util.h"
#include "vfs/os_vfs.h"

#include <gtest/gtest.h>

#include <cstdint>
#include <filesystem>
#include <memory>
#include <string>
#include <vector>

namespace sqlite_mt {
namespace {

using namespace test_support;

const char* const kDb = "/db/test.db";
const char* const kWalPath = "/db/test.db-wal";

std::uint32_t salt1_of(MemoryVfs& vfs) {
  const std::vector<std::uint8_t> wal = memory_file(vfs, kWalPath);
  if (wal.size() < sqlite_format::kWalHeaderSize) throw std::runtime_error("no WAL header");
  bool ok = false;
  return sqlite_format::decode_wal_header(wal.data(), &ok).salt1;
}

// A checkpoint whose database write or sync fails leaves the WAL complete
// and in use: the next commit appends to it (no restart over frames whose
// pages may not be in the file), and every row survives a crash.
TEST(StorageFailureTest, AFailedCheckpointLeavesTheWalToBeContinued) {
  TempDir dir;
  for (const VfsOp op : {VfsOp::kWrite, VfsOp::kSync}) {
    SCOPED_TRACE(op == VfsOp::kWrite ? "database write fails" : "database sync fails");
    MemoryVfs vfs;
    {
      Storage s = open_or_throw(vfs, kDb, created_options());
      write_rows(s, 1, 100);
      require_ok(s.pager->flush(), "commit");
      vfs.fail_operation(op, 1, Status(StatusCode::kIoError, "injected"));  // the checkpoint's first
      EXPECT_FALSE(s.pager->checkpoint(CheckpointMode::kPassive).ok());
      EXPECT_FALSE(s.wal->failed());
      const std::uint32_t salt = salt1_of(vfs);
      const std::uint64_t frames = s.wal->frame_count();
      write_rows(s, 101, 130);
      require_ok(s.pager->flush(), "commit after the failed checkpoint");
      EXPECT_EQ(salt1_of(vfs), salt);           // not restarted
      EXPECT_GT(s.wal->frame_count(), frames);  // appended
      EXPECT_TRUE(s.pager->checkpoint(CheckpointMode::kPassive).ok());  // tried again
    }
    vfs.crash(CrashMode::kLoseUnsynced);
    const std::string copy = dir.file(op == VfsOp::kWrite ? "write.db" : "sync.db");
    copy_out(vfs, copy);
    EXPECT_EQ(sqlite_rows_checked(copy), 130);
    Storage s = open_or_throw(vfs, kDb);
    EXPECT_EQ(rows_of(s), 130);
  }
}

// close_storage keeps the WAL when its checkpoint fails: it is the only
// durable copy of the commits.
TEST(StorageFailureTest, CloseKeepsTheWalWhenItsCheckpointFails) {
  MemoryVfs vfs;
  {
    Storage s = open_or_throw(vfs, kDb, created_options());
    write_rows(s, 1, 50);
    require_ok(s.pager->flush(), "commit");
    vfs.fail_operation(VfsOp::kWrite, 1, Status(StatusCode::kIoError, "injected"));
    EXPECT_FALSE(close_storage(vfs, s, kDb).ok());
  }
  EXPECT_TRUE(vfs.exists(kWalPath).value());
  vfs.crash(CrashMode::kLoseUnsynced);
  Storage s = open_or_throw(vfs, kDb);
  EXPECT_EQ(rows_of(s), 50);
}

// Closing a read-only open writes nothing: the database and its WAL stay
// byte for byte.
TEST(StorageFailureTest, ClosingAReadOnlyOpenWritesNothing) {
  TempDir dir;
  const std::string live = dir.file("ro.db");
  const std::string path = dir.file("ro.copy.db");
  {
    OracleDb db(live);
    db.exec("PRAGMA journal_mode=WAL; PRAGMA wal_autocheckpoint=0; CREATE TABLE t(a INTEGER PRIMARY KEY, b TEXT);"
            "INSERT INTO t VALUES (1, 'x'), (2, 'y');");
    std::filesystem::copy_file(live, path);
    std::filesystem::copy_file(live + "-wal", path + "-wal");
  }
  const std::vector<unsigned char> file = read_file(path);
  const std::vector<unsigned char> wal = read_file(path + "-wal");
  OsVfs vfs;
  StorageOptions read_only;
  read_only.read_only = true;
  Storage s = open_or_throw(vfs, path, read_only);
  EXPECT_EQ(rows_of(s), 2);
  EXPECT_TRUE(close_storage(vfs, s, path).ok());
  EXPECT_EQ(read_file(path), file);
  EXPECT_EQ(read_file(path + "-wal"), wal);
}

// A WAL in the failed state refuses everything: reads, syncs, checkpoints
// and commits, and neither file changes.
TEST(StorageFailureTest, AFailedWalRefusesCheckpointsAndCommits) {
  MemoryVfs vfs;
  Storage s = open_or_throw(vfs, kDb, created_options());
  write_rows(s, 1, 20);
  require_ok(s.pager->flush(), "commit");
  write_rows(s, 21, 40);
  // A failed commit write: its pages stay pending, the WAL fails.
  vfs.fail_operation(VfsOp::kWrite, 1, Status(StatusCode::kIoError, "injected"));
  EXPECT_EQ(s.pager->flush().code(), StatusCode::kCommitOutcomeUnknown);
  ASSERT_TRUE(s.wal->failed());
  ASSERT_TRUE(s.pager->has_changes());
  const std::vector<std::uint8_t> file = memory_file(vfs, kDb);
  const std::vector<std::uint8_t> wal = memory_file(vfs, kWalPath);
  EXPECT_EQ(s.pager->write_commit().code(), StatusCode::kIoError);  // the pending pages again
  s.pager->discard();
  EXPECT_EQ(s.pager->checkpoint(CheckpointMode::kPassive).status().code(), StatusCode::kIoError);
  EXPECT_EQ(s.pager->checkpoint(CheckpointMode::kTruncate).status().code(), StatusCode::kIoError);
  EXPECT_EQ(s.pager->modify(2).status().code(), StatusCode::kIoError);
  EXPECT_EQ(memory_file(vfs, kDb), file);
  EXPECT_EQ(memory_file(vfs, kWalPath), wal);
}

// The automatic checkpoint runs after the commit is durable; its failure
// does not fail the commit, and the WAL stays usable.
TEST(StorageFailureTest, AFailedAutomaticCheckpointKeepsTheCommit) {
  MemoryVfs vfs;
  {
    Storage s = open_or_throw(vfs, kDb, created_options(1024, 1));
    write_rows(s, 1, 30);
    require_ok(s.pager->flush(), "commit 1 (checkpointed automatically)");
    write_rows(s, 31, 60);
    // Writes of the next flush: the restarted WAL's header, its frames,
    // then the automatic checkpoint's first database write, which fails.
    vfs.fail_operation(VfsOp::kWrite, 3, Status(StatusCode::kIoError, "injected"));
    EXPECT_TRUE(s.pager->flush().ok());
    EXPECT_FALSE(s.wal->failed());
    EXPECT_EQ(rows_of(s), 60);
    EXPECT_TRUE(s.pager->checkpoint(CheckpointMode::kPassive).ok());
  }
  vfs.crash(CrashMode::kLoseUnsynced);
  Storage s = open_or_throw(vfs, kDb);
  EXPECT_EQ(rows_of(s), 60);
}

// TRUNCATE whose WAL truncate fails leaves the WAL unusable until reopen
// (its state is unknown; the database file is complete).
TEST(StorageFailureTest, AFailedWalTruncateMakesTheWalUnusable) {
  MemoryVfs vfs;
  {
    Storage s = open_or_throw(vfs, kDb, created_options());
    write_rows(s, 1, 40);
    require_ok(s.pager->flush(), "commit");
    vfs.fail_operation(VfsOp::kTruncate, 1, Status(StatusCode::kIoError, "injected"));
    EXPECT_FALSE(s.pager->checkpoint(CheckpointMode::kTruncate).ok());
    EXPECT_TRUE(s.wal->failed());
    EXPECT_EQ(s.pager->page(1).status().code(), StatusCode::kIoError);
  }
  vfs.crash(CrashMode::kLoseUnsynced);
  Storage s = open_or_throw(vfs, kDb);
  EXPECT_EQ(rows_of(s), 40);
}

// A failed cut of a database file longer than the database leaves the WAL
// complete and usable; the checkpoint succeeds when tried again.
TEST(StorageFailureTest, AFailedDatabaseCutKeepsTheWal) {
  MemoryVfs vfs;
  Storage s = open_or_throw(vfs, kDb, created_options());
  write_rows(s, 1, 40);
  require_ok(s.pager->flush(), "commit");
  {
    std::unique_ptr<File> f = vfs.open(kDb, {false, false}).value();
    const std::vector<std::uint8_t> extra(1024 * 50, 0);
    require_ok(f->write_at(1024, ByteView(extra.data(), extra.size())), "make the file longer");
  }
  vfs.fail_operation(VfsOp::kTruncate, 1, Status(StatusCode::kIoError, "injected"));
  EXPECT_FALSE(s.pager->checkpoint(CheckpointMode::kPassive).ok());
  EXPECT_FALSE(s.wal->failed());
  EXPECT_EQ(rows_of(s), 40);
  EXPECT_TRUE(s.pager->checkpoint(CheckpointMode::kPassive).ok());
  EXPECT_EQ(memory_file(vfs, kDb).size(), std::size_t{s.pager->page_count()} * 1024);
}

// Wal's own refusals: an empty commit, a page of the wrong size, and any
// write to a WAL opened read-only.
TEST(StorageFailureTest, WalRefusesWhatItCannotWrite) {
  MemoryVfs vfs;
  std::unique_ptr<Wal> wal = Wal::open(vfs, kWalPath, 512).value();
  EXPECT_EQ(wal->append_commit({}, 1).code(), StatusCode::kMisuse);
  const PageRef small = std::make_shared<const std::vector<std::uint8_t>>(100, std::uint8_t{0});
  EXPECT_EQ(wal->append_commit({{1, small}}, 1).code(), StatusCode::kMisuse);
  const PageRef page = std::make_shared<const std::vector<std::uint8_t>>(512, std::uint8_t{0});
  require_ok(wal->append_commit({{1, page}}, 1), "a valid commit");
  require_ok(wal->sync(), "sync");
  wal.reset();
  std::unique_ptr<Wal> read_only = Wal::open(vfs, kWalPath, 512, true).value();
  ASSERT_NE(read_only, nullptr);
  EXPECT_EQ(read_only->frame_count(), 1u);
  EXPECT_EQ(read_only->append_commit({{1, page}}, 1).code(), StatusCode::kMisuse);
  EXPECT_EQ(read_only->sync().code(), StatusCode::kMisuse);
  std::unique_ptr<File> db = vfs.open(kDb, {true, false}).value();
  EXPECT_EQ(read_only->checkpoint(*db, CheckpointMode::kPassive).status().code(), StatusCode::kMisuse);
  EXPECT_EQ(Wal::open(vfs, "/db/missing.db-wal", 512, true).value(), nullptr);  // nothing to replay
}

}  // namespace
}  // namespace sqlite_mt
