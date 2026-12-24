// In-memory VFS with crash simulation and fault injection (roadmap M1-7;
// FR-DUR-06 base). It is the test double for the persistence work in M3:
// writes are visible at once but survive a crash only after sync(), and a new
// or removed file name survives a crash only after sync_directory().

#include "vfs/memory_vfs.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <limits>
#include <memory>
#include <string>
#include <thread>
#include <vector>

namespace sqlio {
namespace {

using Bytes = std::vector<std::uint8_t>;

ByteView view_of(const Bytes& b) { return ByteView(b.data(), b.size()); }

std::unique_ptr<File> open_or_die(Vfs& vfs, const std::string& path,
                                  OpenOptions options = OpenOptions{true, false}) {
  Result<std::unique_ptr<File>> file = vfs.open(path, options);
  EXPECT_TRUE(file.ok()) << file.status().to_string();
  return file.ok() ? std::move(file).value() : nullptr;
}

Bytes read_all(File& file) {
  const std::uint64_t size = file.size().value();
  Bytes out(static_cast<std::size_t>(size));
  if (size > 0) {
    EXPECT_EQ(file.read_at(0, out.data(), out.size()).value(), out.size());
  }
  return out;
}

// --- Basic file operations ----------------------------------------------------

TEST(MemoryVfsTest, CreateWriteReadRoundTrip) {
  MemoryVfs vfs;
  auto file = open_or_die(vfs, "db");
  const Bytes data{1, 2, 3, 4, 5};
  ASSERT_TRUE(file->write_at(0, view_of(data)).ok());
  EXPECT_EQ(file->size().value(), 5u);
  Bytes buffer(3);
  EXPECT_EQ(file->read_at(1, buffer.data(), buffer.size()).value(), 3u);
  EXPECT_EQ(buffer, (Bytes{2, 3, 4}));
}

TEST(MemoryVfsTest, OpenMissingFileWithoutCreateFails) {
  MemoryVfs vfs;
  EXPECT_FALSE(vfs.exists("db").value());
  EXPECT_EQ(vfs.open("db", OpenOptions{false, false}).status().code(), StatusCode::kNotFound);
  open_or_die(vfs, "db");
  EXPECT_TRUE(vfs.exists("db").value());
  EXPECT_TRUE(vfs.open("db", OpenOptions{false, true}).ok());
}

TEST(MemoryVfsTest, ReadsAtOrPastEndAreShort) {
  MemoryVfs vfs;
  auto file = open_or_die(vfs, "db");
  const Bytes data{9, 8, 7};
  ASSERT_TRUE(file->write_at(0, view_of(data)).ok());
  Bytes buffer(10, 0xEE);
  EXPECT_EQ(file->read_at(1, buffer.data(), buffer.size()).value(), 2u);
  EXPECT_EQ(buffer[0], 8);
  EXPECT_EQ(buffer[2], 0xEE);  // untouched after the short read
  EXPECT_EQ(file->read_at(3, buffer.data(), buffer.size()).value(), 0u);
  EXPECT_EQ(file->read_at(1000, buffer.data(), buffer.size()).value(), 0u);
  EXPECT_EQ(file->read_at(0, buffer.data(), 0).value(), 0u);
}

TEST(MemoryVfsTest, WritePastEndZeroFillsTheGap) {
  MemoryVfs vfs;
  auto file = open_or_die(vfs, "db");
  const Bytes data{0xAA};
  ASSERT_TRUE(file->write_at(4, view_of(data)).ok());
  EXPECT_EQ(read_all(*file), (Bytes{0, 0, 0, 0, 0xAA}));
}

TEST(MemoryVfsTest, TruncateShrinksAndExtends) {
  MemoryVfs vfs;
  auto file = open_or_die(vfs, "db");
  const Bytes data{1, 2, 3, 4};
  ASSERT_TRUE(file->write_at(0, view_of(data)).ok());
  ASSERT_TRUE(file->truncate(2).ok());
  EXPECT_EQ(read_all(*file), (Bytes{1, 2}));
  ASSERT_TRUE(file->truncate(4).ok());
  EXPECT_EQ(read_all(*file), (Bytes{1, 2, 0, 0}));
}

TEST(MemoryVfsTest, ReadOnlyHandleRejectsChanges) {
  MemoryVfs vfs;
  open_or_die(vfs, "db");
  auto file = open_or_die(vfs, "db", OpenOptions{false, true});
  const Bytes data{1};
  EXPECT_EQ(file->write_at(0, view_of(data)).code(), StatusCode::kMisuse);
  EXPECT_EQ(file->truncate(0).code(), StatusCode::kMisuse);
  EXPECT_EQ(file->size().value(), 0u);
}

TEST(MemoryVfsTest, OffsetsBeyondTheSizeLimitAreRejected) {
  MemoryVfs vfs;
  auto file = open_or_die(vfs, "db");
  const Bytes data{1};
  const std::uint64_t max = std::numeric_limits<std::uint64_t>::max();
  EXPECT_EQ(file->write_at(max, view_of(data)).code(), StatusCode::kLimitExceeded);
  EXPECT_EQ(file->write_at(MemoryVfs::kMaxFileSize, view_of(data)).code(),
            StatusCode::kLimitExceeded);
  EXPECT_EQ(file->truncate(MemoryVfs::kMaxFileSize + 1).code(), StatusCode::kLimitExceeded);
  EXPECT_EQ(file->size().value(), 0u);
}

TEST(MemoryVfsTest, RemoveDeletesTheName) {
  MemoryVfs vfs;
  open_or_die(vfs, "db");
  ASSERT_TRUE(vfs.remove("db").ok());
  EXPECT_FALSE(vfs.exists("db").value());
  EXPECT_EQ(vfs.remove("db").code(), StatusCode::kNotFound);
}

// --- Durability model ---------------------------------------------------------

TEST(MemoryVfsCrashTest, UnsyncedWritesAreLostAndSyncedOnesSurvive) {
  MemoryVfs vfs;
  {
    auto file = open_or_die(vfs, "db");
    ASSERT_TRUE(vfs.sync_directory("db").ok());
    const Bytes first{1, 2, 3};
    ASSERT_TRUE(file->write_at(0, view_of(first)).ok());
    ASSERT_TRUE(file->sync().ok());
    const Bytes second{9, 9};
    ASSERT_TRUE(file->write_at(1, view_of(second)).ok());  // not synced
    ASSERT_TRUE(file->truncate(10).ok());                  // not synced
  }
  vfs.crash();
  auto file = open_or_die(vfs, "db", OpenOptions{false, false});
  EXPECT_EQ(read_all(*file), (Bytes{1, 2, 3}));
}

TEST(MemoryVfsCrashTest, NewFileNeedsDirectorySync) {
  MemoryVfs vfs;
  {
    auto file = open_or_die(vfs, "wal");
    const Bytes data{1};
    ASSERT_TRUE(file->write_at(0, view_of(data)).ok());
    ASSERT_TRUE(file->sync().ok());  // content synced, but not the name
  }
  vfs.crash();
  EXPECT_FALSE(vfs.exists("wal").value());

  open_or_die(vfs, "wal");
  ASSERT_TRUE(vfs.sync_directory("db").ok());
  vfs.crash();
  EXPECT_TRUE(vfs.exists("wal").value());
}

TEST(MemoryVfsCrashTest, RemovalIsUndoneUnlessTheDirectoryIsSynced) {
  MemoryVfs vfs;
  {
    auto file = open_or_die(vfs, "old");
    const Bytes data{7};
    ASSERT_TRUE(file->write_at(0, view_of(data)).ok());
    ASSERT_TRUE(file->sync().ok());
  }
  ASSERT_TRUE(vfs.sync_directory("db").ok());
  ASSERT_TRUE(vfs.remove("old").ok());
  vfs.crash();
  ASSERT_TRUE(vfs.exists("old").value());
  auto file = open_or_die(vfs, "old", OpenOptions{false, true});
  EXPECT_EQ(read_all(*file), (Bytes{7}));
  file.reset();

  ASSERT_TRUE(vfs.remove("old").ok());
  ASSERT_TRUE(vfs.sync_directory("db").ok());
  vfs.crash();
  EXPECT_FALSE(vfs.exists("old").value());
}

TEST(MemoryVfsCrashTest, HandlesFromBeforeACrashAreInvalid) {
  MemoryVfs vfs;
  auto file = open_or_die(vfs, "db");
  ASSERT_TRUE(vfs.sync_directory("db").ok());
  vfs.crash();
  const Bytes data{1};
  Bytes buffer(1);
  EXPECT_EQ(file->write_at(0, view_of(data)).code(), StatusCode::kIoError);
  EXPECT_EQ(file->read_at(0, buffer.data(), 1).status().code(), StatusCode::kIoError);
  EXPECT_EQ(file->sync().code(), StatusCode::kIoError);
  EXPECT_EQ(file->size().status().code(), StatusCode::kIoError);
}

// Crashes while other threads write, read, sync, lock and reopen: every
// operation either works, finds its handle stale (IO_ERROR), or finds the
// lock taken (BUSY_TIMEOUT); nothing else, no torn state. (TSan in CI.)
TEST(MemoryVfsCrashTest, CrashesDuringConcurrentIoLeaveOnlyStaleHandles) {
  MemoryVfs vfs;
  { open_or_die(vfs, "db"); }
  ASSERT_TRUE(vfs.sync_directory("db").ok());
  std::atomic<bool> stop{false};
  std::atomic<int> unexpected{0};
  std::atomic<int> operations{0};
  const auto allowed = [&](const Status& s) {
    if (!s.ok() && s.code() != StatusCode::kIoError && s.code() != StatusCode::kBusyTimeout) ++unexpected;
  };
  std::vector<std::thread> threads;
  for (int t = 0; t < 4; ++t) {
    threads.emplace_back([&, t] {
      const Bytes data(64, static_cast<std::uint8_t>(t + 1));
      Bytes buffer(64);
      std::unique_ptr<File> file;
      for (std::uint64_t i = 0; !stop.load(); ++i) {
        if (file == nullptr) {
          Result<std::unique_ptr<File>> opened = vfs.open("db", OpenOptions{true, false});
          allowed(opened.status());
          if (!opened.ok()) continue;
          file = std::move(opened).value();
        }
        Status status = Status::Ok();
        switch (i % 5) {
          case 0: status = file->write_at(64 * static_cast<std::uint64_t>(t), view_of(data)); break;
          case 1: status = file->read_at(0, buffer.data(), buffer.size()).status(); break;
          case 2: status = file->sync(); break;
          case 3:
            status = file->lock_exclusive();
            if (status.ok()) file->unlock();
            break;
          default: status = file->size().status(); break;
        }
        allowed(status);
        ++operations;
        if (status.code() == StatusCode::kIoError) file.reset();  // stale after a crash: reopen
      }
    });
  }
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(60);
  for (std::uint64_t seed = 1; seed <= 100; ++seed) {
    const int before = operations.load();  // let the threads work between crashes
    while (operations.load() < before + 20 && std::chrono::steady_clock::now() < deadline) std::this_thread::yield();
    vfs.crash(CrashMode::kRandom, seed);
  }
  stop = true;
  for (std::thread& thread : threads) thread.join();
  EXPECT_EQ(unexpected.load(), 0);
  EXPECT_GT(operations.load(), 0);
}

// --- Fault injection -------------------------------------------------------------

TEST(MemoryVfsFaultTest, InjectedWriteFailureChangesNothing) {
  MemoryVfs vfs;
  auto file = open_or_die(vfs, "db");
  vfs.fail_operation(VfsOp::kWrite, 2, Status(StatusCode::kIoError, "disk full (injected)"));
  const Bytes data{1, 2};
  ASSERT_TRUE(file->write_at(0, view_of(data)).ok());  // write #1
  const Status failed = file->write_at(2, view_of(data));  // write #2
  EXPECT_EQ(failed.code(), StatusCode::kIoError);
  EXPECT_STREQ(failed.message(), "disk full (injected)");
  EXPECT_EQ(read_all(*file), (Bytes{1, 2}));
  EXPECT_TRUE(file->write_at(2, view_of(data)).ok());  // write #3 is fine again
  EXPECT_EQ(vfs.operation_count(VfsOp::kWrite), 3u);
}

TEST(MemoryVfsFaultTest, TornWriteKeepsOnlyAPrefix) {
  MemoryVfs vfs;
  auto file = open_or_die(vfs, "db");
  vfs.tear_write(1, 3);
  const Bytes data{1, 2, 3, 4, 5, 6};
  EXPECT_EQ(file->write_at(0, view_of(data)).code(), StatusCode::kIoError);
  EXPECT_EQ(read_all(*file), (Bytes{1, 2, 3}));
}

TEST(MemoryVfsFaultTest, FailedSyncLeavesDataNotDurable) {
  MemoryVfs vfs;
  auto file = open_or_die(vfs, "db");
  ASSERT_TRUE(vfs.sync_directory("db").ok());
  const Bytes data{4, 2};
  ASSERT_TRUE(file->write_at(0, view_of(data)).ok());
  vfs.fail_operation(VfsOp::kSync, 1, Status(StatusCode::kIoError, "sync failed (injected)"));
  EXPECT_EQ(file->sync().code(), StatusCode::kIoError);
  file.reset();
  vfs.crash();
  EXPECT_EQ(read_all(*open_or_die(vfs, "db", OpenOptions{false, true})), Bytes{});
}

TEST(MemoryVfsFaultTest, OtherOperationsCanFail) {
  MemoryVfs vfs;
  vfs.fail_operation(VfsOp::kOpen, 1, Status(StatusCode::kIoError, "open failed (injected)"));
  EXPECT_EQ(vfs.open("db", OpenOptions{true, false}).status().code(), StatusCode::kIoError);
  EXPECT_FALSE(vfs.exists("db").value());
  auto file = open_or_die(vfs, "db");

  vfs.fail_operation(VfsOp::kRead, 1, Status(StatusCode::kIoError, "read failed (injected)"));
  Bytes buffer(1);
  EXPECT_EQ(file->read_at(0, buffer.data(), 1).status().code(), StatusCode::kIoError);

  vfs.fail_operation(VfsOp::kTruncate, 1, Status(StatusCode::kIoError, "truncate failed (injected)"));
  EXPECT_EQ(file->truncate(5).code(), StatusCode::kIoError);
  EXPECT_EQ(file->size().value(), 0u);

  vfs.fail_operation(VfsOp::kSyncDirectory, 1, Status(StatusCode::kIoError, "dir sync failed (injected)"));
  EXPECT_EQ(vfs.sync_directory("db").code(), StatusCode::kIoError);
  vfs.crash();
  EXPECT_FALSE(vfs.exists("db").value());

  open_or_die(vfs, "db");
  vfs.fail_operation(VfsOp::kRemove, 1, Status(StatusCode::kIoError, "remove failed (injected)"));
  EXPECT_EQ(vfs.remove("db").code(), StatusCode::kIoError);
  EXPECT_TRUE(vfs.exists("db").value());
}

TEST(MemoryVfsFaultTest, NumberingStartsAfterTheCallAndCountsRejectedCalls) {
  MemoryVfs vfs;
  auto file = open_or_die(vfs, "db");
  const Bytes data{1};
  ASSERT_TRUE(file->write_at(0, view_of(data)).ok());
  ASSERT_TRUE(file->write_at(1, view_of(data)).ok());
  ASSERT_EQ(vfs.operation_count(VfsOp::kWrite), 2u);

  // nth = 1 means the next write, not the first write ever.
  vfs.fail_operation(VfsOp::kWrite, 1, Status(StatusCode::kIoError, "injected"));
  EXPECT_EQ(file->write_at(2, view_of(data)).code(), StatusCode::kIoError);
  EXPECT_TRUE(file->write_at(2, view_of(data)).ok());

  // Rejected calls count as operations too.
  auto read_only = open_or_die(vfs, "db", OpenOptions{false, true});
  const std::uint64_t writes = vfs.operation_count(VfsOp::kWrite);
  EXPECT_EQ(read_only->write_at(0, view_of(data)).code(), StatusCode::kMisuse);
  EXPECT_EQ(vfs.operation_count(VfsOp::kWrite), writes + 1);
  const std::uint64_t opens = vfs.operation_count(VfsOp::kOpen);
  EXPECT_EQ(vfs.open("missing", OpenOptions{false, false}).status().code(), StatusCode::kNotFound);
  EXPECT_EQ(vfs.operation_count(VfsOp::kOpen), opens + 1);
}

TEST(MemoryVfsFaultTest, SizeAndLockCanFail) {
  MemoryVfs vfs;
  auto file = open_or_die(vfs, "db");
  vfs.fail_operation(VfsOp::kSize, 1, Status(StatusCode::kIoError, "fstat failed (injected)"));
  EXPECT_EQ(file->size().status().code(), StatusCode::kIoError);
  EXPECT_TRUE(file->size().ok());
  vfs.fail_operation(VfsOp::kLock, 1, Status(StatusCode::kIoError, "lock failed (injected)"));
  EXPECT_EQ(file->lock_exclusive().code(), StatusCode::kIoError);
  EXPECT_TRUE(file->lock_exclusive().ok());
}

TEST(MemoryVfsFaultDeathTest, TwoFaultsForTheSameOperationAbort) {
  EXPECT_DEATH(
      {
        MemoryVfs vfs;
        vfs.fail_operation(VfsOp::kWrite, 1, Status(StatusCode::kIoError, "a"));
        vfs.tear_write(1, 3);
      },
      "two faults scheduled for the same operation");
}

TEST(MemoryVfsCrashTest, TornWriteThenCrashKeepsOnlySyncedContents) {
  MemoryVfs vfs;
  auto file = open_or_die(vfs, "db");
  ASSERT_TRUE(vfs.sync_directory("db").ok());
  const Bytes old_data{1, 1, 1, 1};
  ASSERT_TRUE(file->write_at(0, view_of(old_data)).ok());
  ASSERT_TRUE(file->sync().ok());
  vfs.tear_write(1, 2);
  const Bytes new_data{2, 2, 2, 2};
  EXPECT_EQ(file->write_at(0, view_of(new_data)).code(), StatusCode::kIoError);
  file.reset();
  vfs.crash();
  EXPECT_EQ(read_all(*open_or_die(vfs, "db", OpenOptions{false, true})), old_data);
}

// --- Handles, removal and directories ------------------------------------------------

TEST(MemoryVfsTest, SyncThroughAnotherHandleCoversTheWholeFile) {
  MemoryVfs vfs;
  auto writer = open_or_die(vfs, "db");
  auto syncer = open_or_die(vfs, "db");
  ASSERT_TRUE(vfs.sync_directory("db").ok());
  const Bytes data{5, 6};
  ASSERT_TRUE(writer->write_at(0, view_of(data)).ok());
  ASSERT_TRUE(syncer->sync().ok());  // file-level, like fsync on POSIX
  writer.reset();
  syncer.reset();
  vfs.crash();
  EXPECT_EQ(read_all(*open_or_die(vfs, "db", OpenOptions{false, true})), data);
}

TEST(MemoryVfsTest, RemovingAnOpenFileIsMisuse) {
  MemoryVfs vfs;
  auto file = open_or_die(vfs, "db");
  EXPECT_EQ(vfs.remove("db").code(), StatusCode::kMisuse);
  EXPECT_TRUE(vfs.exists("db").value());
  file.reset();
  EXPECT_TRUE(vfs.remove("db").ok());
}

TEST(MemoryVfsCrashTest, RemoveAndRecreateWithoutDirectorySyncBringsBackTheOldFile) {
  MemoryVfs vfs;
  {
    auto file = open_or_die(vfs, "db");
    const Bytes data{1};
    ASSERT_TRUE(file->write_at(0, view_of(data)).ok());
    ASSERT_TRUE(file->sync().ok());
  }
  ASSERT_TRUE(vfs.sync_directory("db").ok());
  ASSERT_TRUE(vfs.remove("db").ok());
  {
    auto file = open_or_die(vfs, "db");  // a new file under the same name
    const Bytes data{2, 2};
    ASSERT_TRUE(file->write_at(0, view_of(data)).ok());
    ASSERT_TRUE(file->sync().ok());  // contents synced, directory not
  }
  vfs.crash();
  EXPECT_EQ(read_all(*open_or_die(vfs, "db", OpenOptions{false, true})), (Bytes{1}));
}

TEST(MemoryVfsCrashTest, DirectorySyncCoversOnlyItsDirectory) {
  MemoryVfs vfs;
  open_or_die(vfs, "data/main.db");
  open_or_die(vfs, "data/main.wal");
  open_or_die(vfs, "logs/app.log");
  ASSERT_TRUE(vfs.sync_directory("data/anything").ok());
  vfs.crash();
  EXPECT_TRUE(vfs.exists("data/main.db").value());
  EXPECT_TRUE(vfs.exists("data/main.wal").value());
  EXPECT_FALSE(vfs.exists("logs/app.log").value());
}

// --- Crash modes ----------------------------------------------------------------------

TEST(MemoryVfsCrashModeTest, KeepUnsyncedKeepsEverything) {
  MemoryVfs vfs;
  {
    auto file = open_or_die(vfs, "db");
    const Bytes data{3, 4};
    ASSERT_TRUE(file->write_at(0, view_of(data)).ok());
  }
  vfs.crash(CrashMode::kKeepUnsynced);
  ASSERT_TRUE(vfs.exists("db").value());
  EXPECT_EQ(read_all(*open_or_die(vfs, "db", OpenOptions{false, true})), (Bytes{3, 4}));
}

// A file whose synced contents are 4 sectors of 0x00 and whose unsynced
// contents are 4 sectors of 0x11, crashed in CrashMode::kRandom.
Bytes random_crash_result(std::uint64_t seed) {
  MemoryVfs vfs;
  {
    auto file = open_or_die(vfs, "db");
    const Bytes old_data(4 * MemoryVfs::kSectorSize, 0x00);
    const Bytes new_data(4 * MemoryVfs::kSectorSize, 0x11);
    EXPECT_TRUE(file->write_at(0, view_of(old_data)).ok());
    EXPECT_TRUE(file->sync().ok());
    EXPECT_TRUE(vfs.sync_directory("db").ok());
    EXPECT_TRUE(file->write_at(0, view_of(new_data)).ok());
  }
  vfs.crash(CrashMode::kRandom, seed);
  return read_all(*open_or_die(vfs, "db", OpenOptions{false, true}));
}

TEST(MemoryVfsCrashModeTest, RandomIsDeterministicAndTearsOnlyWholeSectors) {
  EXPECT_EQ(random_crash_result(7), random_crash_result(7));
  bool saw_old = false, saw_new = false, saw_mixed = false;
  for (std::uint64_t seed = 0; seed < 64; ++seed) {
    const Bytes result = random_crash_result(seed);
    ASSERT_EQ(result.size(), 4 * MemoryVfs::kSectorSize);
    int old_sectors = 0, new_sectors = 0;
    for (std::size_t s = 0; s < 4; ++s) {
      const auto first = result.begin() + static_cast<std::ptrdiff_t>(s * MemoryVfs::kSectorSize);
      const auto last = first + static_cast<std::ptrdiff_t>(MemoryVfs::kSectorSize);
      const bool all_old = std::all_of(first, last, [](std::uint8_t b) { return b == 0x00; });
      const bool all_new = std::all_of(first, last, [](std::uint8_t b) { return b == 0x11; });
      ASSERT_TRUE(all_old || all_new) << "sector " << s << " is neither old nor new";
      old_sectors += all_old ? 1 : 0;
      new_sectors += all_new ? 1 : 0;
    }
    saw_old |= new_sectors == 0;
    saw_new |= old_sectors == 0;
    saw_mixed |= old_sectors > 0 && new_sectors > 0;
  }
  EXPECT_TRUE(saw_old && saw_new && saw_mixed);
}

TEST(MemoryVfsCrashModeTest, RandomSometimesKeepsAnUnsyncedName) {
  bool kept = false, lost = false;
  for (std::uint64_t seed = 0; seed < 32; ++seed) {
    MemoryVfs vfs;
    open_or_die(vfs, "new.wal");  // never directory-synced
    vfs.crash(CrashMode::kRandom, seed);
    (vfs.exists("new.wal").value() ? kept : lost) = true;
  }
  EXPECT_TRUE(kept && lost);
}

// --- Exclusive lock on a file (FR-DUR-06, spec §11) --------------------------------

TEST(MemoryVfsLockTest, SecondHandleIsRejectedUntilRelease) {
  MemoryVfs vfs;
  auto first = open_or_die(vfs, "db");
  auto second = open_or_die(vfs, "db");
  auto other = open_or_die(vfs, "other");
  ASSERT_TRUE(first->lock_exclusive().ok());
  EXPECT_TRUE(first->lock_exclusive().ok());  // again: harmless
  EXPECT_EQ(second->lock_exclusive().code(), StatusCode::kBusyTimeout);
  EXPECT_TRUE(other->lock_exclusive().ok());
  first->unlock();
  EXPECT_TRUE(second->lock_exclusive().ok());
  second.reset();  // destroying the handle releases it
  EXPECT_TRUE(first->lock_exclusive().ok());
}

TEST(MemoryVfsLockTest, CrashReleasesLocksAndStaleHandleCannotReleaseANewOwner) {
  MemoryVfs vfs;
  auto stale = open_or_die(vfs, "db");
  ASSERT_TRUE(stale->lock_exclusive().ok());
  ASSERT_TRUE(stale->sync().ok());
  ASSERT_TRUE(vfs.sync_directory("db").ok());
  vfs.crash();  // the owning process died; the OS releases its locks
  auto fresh = open_or_die(vfs, "db");
  ASSERT_TRUE(fresh->lock_exclusive().ok());
  EXPECT_EQ(stale->lock_exclusive().code(), StatusCode::kIoError);  // stale handle
  stale.reset();  // must not release the new owner's lock
  auto third = open_or_die(vfs, "db");
  EXPECT_EQ(third->lock_exclusive().code(), StatusCode::kBusyTimeout);
  fresh.reset();
  EXPECT_TRUE(third->lock_exclusive().ok());
}

TEST(MemoryVfsLockTest, IdentityFollowsTheFileNotTheHandle) {
  MemoryVfs vfs;
  auto a = open_or_die(vfs, "db");
  auto b = open_or_die(vfs, "db");
  auto c = open_or_die(vfs, "other");
  EXPECT_EQ(a->identity().value(), b->identity().value());
  EXPECT_NE(a->identity().value(), c->identity().value());
}

// --- Untracked durability (":memory:" databases, roadmap M5-3b) --------------

TEST(MemoryVfsUntrackedTest, DurabilityIsWhatItWasMadeWith) {
  EXPECT_EQ(MemoryVfs().durability(), MemoryDurability::kTracked);
  EXPECT_EQ(MemoryVfs(MemoryDurability::kNone).durability(), MemoryDurability::kNone);
}

TEST(MemoryVfsUntrackedTest, FilesWorkAndFaultsStillApply) {
  MemoryVfs vfs(MemoryDurability::kNone);
  auto file = open_or_die(vfs, "db");
  const Bytes data{7, 8, 9};
  ASSERT_TRUE(file->write_at(0, view_of(data)).ok());
  EXPECT_TRUE(file->sync().ok());
  EXPECT_TRUE(vfs.sync_directory("db").ok());
  EXPECT_EQ(read_all(*file), data);
  vfs.fail_operation(VfsOp::kSync, 1, Status(StatusCode::kIoError, "sync failed (injected)"));
  EXPECT_EQ(file->sync().code(), StatusCode::kIoError);
  vfs.fail_operation(VfsOp::kSyncDirectory, 1, Status(StatusCode::kIoError, "dir sync failed (injected)"));
  EXPECT_EQ(vfs.sync_directory("db").code(), StatusCode::kIoError);
  EXPECT_EQ(vfs.operation_count(VfsOp::kSync), 2u);
}

TEST(MemoryVfsUntrackedTest, SyncCopiesNothing) {
  // A tracked sync copies the whole file aside (a ":memory:" database paid
  // that for its whole WAL at every commit); an untracked one copies nothing.
  MemoryVfs tracked;
  MemoryVfs untracked(MemoryDurability::kNone);
  const Bytes block(1000, 0x5a);
  for (MemoryVfs* vfs : {&tracked, &untracked}) {
    auto file = open_or_die(*vfs, "db");
    ASSERT_TRUE(file->write_at(0, view_of(block)).ok());
    for (int i = 0; i < 3; ++i) ASSERT_TRUE(file->sync().ok());
  }
  EXPECT_EQ(tracked.bytes_kept_by_sync(), 3000u);
  EXPECT_EQ(untracked.bytes_kept_by_sync(), 0u);
}

TEST(MemoryVfsUntrackedDeathTest, CrashIsRefused) {
  EXPECT_DEATH(
      {
        MemoryVfs vfs(MemoryDurability::kNone);
        vfs.crash();
      },
      "crash\\(\\) needs tracked durability");
}

// --- Thread safety (run under TSan in CI) ------------------------------------------

TEST(MemoryVfsConcurrencyTest, ParallelFilesAndSharedReads) {
  MemoryVfs vfs;
  {
    auto shared = open_or_die(vfs, "shared");
    const Bytes data(64, 0x5A);
    ASSERT_TRUE(shared->write_at(0, view_of(data)).ok());
  }
  std::vector<std::thread> threads;
  std::vector<int> errors(4, 0);
  for (int t = 0; t < 4; ++t) {
    threads.emplace_back([&vfs, &errors, t] {
      Result<std::unique_ptr<File>> own = vfs.open("file" + std::to_string(t), OpenOptions{true, false});
      Result<std::unique_ptr<File>> shared = vfs.open("shared", OpenOptions{false, true});
      if (!own.ok() || !shared.ok()) {
        ++errors[static_cast<std::size_t>(t)];
        return;
      }
      for (int i = 0; i < 500; ++i) {
        const Bytes data{static_cast<std::uint8_t>(i)};
        if (!own.value()->write_at(static_cast<std::uint64_t>(i), view_of(data)).ok()) ++errors[static_cast<std::size_t>(t)];
        Bytes buffer(8);
        const auto n = shared.value()->read_at(static_cast<std::uint64_t>(i % 56), buffer.data(), buffer.size());
        if (!n.ok() || n.value() != 8 || buffer[0] != 0x5A) ++errors[static_cast<std::size_t>(t)];
      }
      if (!own.value()->sync().ok()) ++errors[static_cast<std::size_t>(t)];
    });
  }
  for (std::thread& th : threads) th.join();
  for (int e : errors) EXPECT_EQ(e, 0);
  EXPECT_EQ(vfs.open("file3", OpenOptions{false, true}).value()->size().value(), 500u);
}

}  // namespace
}  // namespace sqlio
