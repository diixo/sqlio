// In-memory VFS with crash simulation and fault injection (roadmap M1-7;
// FR-DUR-06 base). It is the test double for the persistence work in M3:
// writes are visible at once but survive a crash only after sync(), and a new
// or removed file name survives a crash only after sync_directory().

#include "vfs/memory_vfs.h"

#include <gtest/gtest.h>

#include <cstdint>
#include <limits>
#include <memory>
#include <string>
#include <thread>
#include <vector>

namespace multisqlite {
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
  if (size > 0) EXPECT_EQ(file.read_at(0, out.data(), out.size()).value(), out.size());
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
  EXPECT_EQ(vfs.open("db", OpenOptions{false, false}).status().code(), StatusCode::kIoError);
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
  EXPECT_EQ(vfs.remove("db").code(), StatusCode::kIoError);
}

// --- Durability model ---------------------------------------------------------

TEST(MemoryVfsCrashTest, UnsyncedWritesAreLostAndSyncedOnesSurvive) {
  MemoryVfs vfs;
  {
    auto file = open_or_die(vfs, "db");
    ASSERT_TRUE(vfs.sync_directory().ok());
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
  ASSERT_TRUE(vfs.sync_directory().ok());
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
  ASSERT_TRUE(vfs.sync_directory().ok());
  ASSERT_TRUE(vfs.remove("old").ok());
  vfs.crash();
  ASSERT_TRUE(vfs.exists("old").value());
  auto file = open_or_die(vfs, "old", OpenOptions{false, true});
  EXPECT_EQ(read_all(*file), (Bytes{7}));
  file.reset();

  ASSERT_TRUE(vfs.remove("old").ok());
  ASSERT_TRUE(vfs.sync_directory().ok());
  vfs.crash();
  EXPECT_FALSE(vfs.exists("old").value());
}

TEST(MemoryVfsCrashTest, HandlesFromBeforeACrashAreInvalid) {
  MemoryVfs vfs;
  auto file = open_or_die(vfs, "db");
  ASSERT_TRUE(vfs.sync_directory().ok());
  vfs.crash();
  const Bytes data{1};
  Bytes buffer(1);
  EXPECT_EQ(file->write_at(0, view_of(data)).code(), StatusCode::kIoError);
  EXPECT_EQ(file->read_at(0, buffer.data(), 1).status().code(), StatusCode::kIoError);
  EXPECT_EQ(file->sync().code(), StatusCode::kIoError);
  EXPECT_EQ(file->size().status().code(), StatusCode::kIoError);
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
  ASSERT_TRUE(vfs.sync_directory().ok());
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
  EXPECT_EQ(vfs.sync_directory().code(), StatusCode::kIoError);
  vfs.crash();
  EXPECT_FALSE(vfs.exists("db").value());

  open_or_die(vfs, "db");
  vfs.fail_operation(VfsOp::kRemove, 1, Status(StatusCode::kIoError, "remove failed (injected)"));
  EXPECT_EQ(vfs.remove("db").code(), StatusCode::kIoError);
  EXPECT_TRUE(vfs.exists("db").value());
}

// --- Exclusive ownership lock (FR-DUR-06) ------------------------------------------

TEST(MemoryVfsLockTest, SecondOwnerIsRejectedUntilRelease) {
  MemoryVfs vfs;
  Result<std::unique_ptr<FileLock>> first = vfs.lock_exclusive("db.lock");
  ASSERT_TRUE(first.ok());
  EXPECT_EQ(vfs.lock_exclusive("db.lock").status().code(), StatusCode::kBusyTimeout);
  EXPECT_TRUE(vfs.lock_exclusive("other.lock").ok());
  first.value().reset();  // release
  EXPECT_TRUE(vfs.lock_exclusive("db.lock").ok());
}

TEST(MemoryVfsLockTest, CrashReleasesLocksAndStaleLockCannotReleaseANewOwner) {
  MemoryVfs vfs;
  std::unique_ptr<FileLock> stale = std::move(vfs.lock_exclusive("db.lock")).value();
  vfs.crash();  // the owning process died; the OS releases its locks
  std::unique_ptr<FileLock> fresh = std::move(vfs.lock_exclusive("db.lock")).value();
  stale.reset();  // must not release the new owner's lock
  EXPECT_EQ(vfs.lock_exclusive("db.lock").status().code(), StatusCode::kBusyTimeout);
  fresh.reset();
  EXPECT_TRUE(vfs.lock_exclusive("db.lock").ok());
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
}  // namespace multisqlite
