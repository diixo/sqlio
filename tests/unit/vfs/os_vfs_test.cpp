// The real file system VFS (roadmap M3-5; docs/file_format/spec.md §11-12;
// FR-DUR-06, FR-FMT-04): the VFS contract on real files, SQLite's
// exclusive lock against the pinned SQLite, file identity, and handles
// after fork().

#include "vfs/os_vfs.h"

#include "support/sqlite_oracle.h"

#include <gtest/gtest.h>

#include <cstdint>
#include <filesystem>
#include <memory>
#include <stdexcept>
#include <string>
#include <vector>

#ifndef _WIN32
#include <sys/wait.h>
#include <unistd.h>
#endif

namespace sqlite_mt {
namespace {

using test_support::OracleDb;
using test_support::TempDir;

std::unique_ptr<File> open_file(Vfs& vfs, const std::string& path, OpenOptions options = {true, false}) {
  Result<std::unique_ptr<File>> file = vfs.open(path, options);
  if (!file.ok()) throw std::runtime_error("open " + path + ": " + file.status().to_string());
  return std::move(file).value();
}

ByteView view(const std::string& s) {
  return ByteView(reinterpret_cast<const std::uint8_t*>(s.data()), s.size());
}

std::string read_all(File& file) {
  const std::uint64_t size = file.size().value();
  std::string out(static_cast<std::size_t>(size), '\0');
  const Result<std::size_t> got =
      file.read_at(0, reinterpret_cast<std::uint8_t*>(&out[0]), out.size());
  EXPECT_TRUE(got.ok());
  if (got.ok()) out.resize(got.value());
  return out;
}

// --- The VFS contract on real files ----------------------------------------------

TEST(OsVfsTest, WritesReadsSizesAndTruncates) {
  TempDir dir;
  OsVfs vfs;
  const std::string path = dir.file("data");
  {
    auto file = open_file(vfs, path);
    EXPECT_EQ(file->size().value(), 0u);
    ASSERT_TRUE(file->write_at(0, view("hello")).ok());
    ASSERT_TRUE(file->write_at(8, view("world")).ok());  // gap zero-filled
    EXPECT_EQ(read_all(*file), std::string("hello\0\0\0world", 13));
    std::uint8_t buffer[16];
    EXPECT_EQ(file->read_at(11, buffer, sizeof buffer).value(), 2u);  // short at the end
    EXPECT_EQ(file->read_at(100, buffer, sizeof buffer).value(), 0u);
    ASSERT_TRUE(file->truncate(5).ok());
    EXPECT_EQ(read_all(*file), "hello");
    ASSERT_TRUE(file->truncate(7).ok());
    EXPECT_EQ(read_all(*file), std::string("hello\0\0", 7));
    ASSERT_TRUE(file->sync().ok());
  }
  ASSERT_TRUE(vfs.sync_directory(path).ok());
  auto again = open_file(vfs, path, {false, true});  // read-only reopen
  EXPECT_EQ(read_all(*again), std::string("hello\0\0", 7));
  EXPECT_EQ(again->write_at(0, view("x")).code(), StatusCode::kMisuse);
  EXPECT_EQ(again->truncate(0).code(), StatusCode::kMisuse);
}

TEST(OsVfsTest, MissingFilesAndRemoval) {
  TempDir dir;
  OsVfs vfs;
  const std::string path = dir.file("gone");
  EXPECT_EQ(vfs.open(path, {false, false}).status().code(), StatusCode::kNotFound);
  EXPECT_FALSE(vfs.exists(path).value());
  EXPECT_EQ(vfs.remove(path).code(), StatusCode::kNotFound);
  {
    auto file = open_file(vfs, path);
    EXPECT_TRUE(vfs.exists(path).value());
    EXPECT_EQ(vfs.remove(path).code(), StatusCode::kMisuse);  // still open
  }
  EXPECT_TRUE(vfs.remove(path).ok());
  EXPECT_FALSE(vfs.exists(path).value());
  EXPECT_FALSE(std::filesystem::exists(path));
}

TEST(OsVfsTest, IdentityFollowsTheFileNotThePath) {
  TempDir dir;
  OsVfs vfs;
  auto a = open_file(vfs, dir.file("db"));
  auto b = open_file(vfs, (dir.path() / "." / "db").string());  // another spelling
  auto c = open_file(vfs, dir.file("other"));
  EXPECT_EQ(a->identity().value(), b->identity().value());
  EXPECT_NE(a->identity().value(), c->identity().value());
  // The file stays open through `b` after `a` closes: still not removable.
  a.reset();
  EXPECT_EQ(vfs.remove(dir.file("db")).code(), StatusCode::kMisuse);
}

// --- SQLite's exclusive lock (spec §11) -----------------------------------------

TEST(OsVfsLockTest, ASecondHandleCannotTakeTheLock) {
  TempDir dir;
  OsVfs vfs;
  auto first = open_file(vfs, dir.file("db"));
  auto second = open_file(vfs, dir.file("db"));
  ASSERT_TRUE(first->lock_exclusive().ok());
  EXPECT_TRUE(first->lock_exclusive().ok());  // again: nothing changes
#if defined(__APPLE__)
  GTEST_SKIP() << "classic fcntl locks do not separate handles of one process (see os_vfs.h)";
#endif
  EXPECT_EQ(second->lock_exclusive().code(), StatusCode::kBusyTimeout);
  first->unlock();
  EXPECT_TRUE(second->lock_exclusive().ok());
  second.reset();  // closing releases
  EXPECT_TRUE(first->lock_exclusive().ok());
}

// The point of the lock: a SQLite connection cannot read or write the file
// while sqlite-mt holds it, and works again once it is released.
TEST(OsVfsLockTest, SqliteGetsBusyWhileTheLockIsHeld) {
#if defined(__APPLE__)
  GTEST_SKIP() << "in-process check needs per-handle locks; the cross-process test covers macOS";
#endif
  TempDir dir;
  const std::string path = dir.file("db");
  {
    OracleDb db(path);
    db.exec("CREATE TABLE t(x); INSERT INTO t VALUES (1)");
  }
  OsVfs vfs;
  auto file = open_file(vfs, path);
  ASSERT_TRUE(file->lock_exclusive().ok());
  {
    OracleDb db(path);
    try {
      (void)db.query("SELECT x FROM t");
      ADD_FAILURE() << "SQLite read a file sqlite-mt holds";
    } catch (const std::runtime_error& error) {
      EXPECT_NE(std::string(error.what()).find("locked"), std::string::npos) << error.what();
    }
  }
  file->unlock();
  OracleDb db(path);
  EXPECT_EQ(db.query("SELECT x FROM t"), (std::vector<std::vector<std::string>>{{"1"}}));
}

// And the other way round: while SQLite reads, sqlite-mt cannot take it.
TEST(OsVfsLockTest, TheLockIsBusyWhileSqliteReads) {
#if defined(__APPLE__)
  GTEST_SKIP() << "in-process check needs per-handle locks";
#endif
  TempDir dir;
  const std::string path = dir.file("db");
  OracleDb db(path);
  db.exec("CREATE TABLE t(x); INSERT INTO t VALUES (1); BEGIN; SELECT * FROM t;");
  OsVfs vfs;
  auto file = open_file(vfs, path);
  EXPECT_EQ(file->lock_exclusive().code(), StatusCode::kBusyTimeout);
  db.exec("COMMIT");
  EXPECT_TRUE(file->lock_exclusive().ok());
}

#ifndef _WIN32
// Another process is kept out, and a handle inherited through fork() is
// refused in the child (FR-DUR-06).
TEST(OsVfsLockTest, AnotherProcessIsRejectedAndInheritedHandlesAreRefused) {
  TempDir dir;
  const std::string path = dir.file("db");
  OsVfs vfs;
  auto file = open_file(vfs, path);
  ASSERT_TRUE(file->write_at(0, view("data")).ok());
  ASSERT_TRUE(file->lock_exclusive().ok());
  const pid_t child = ::fork();
  ASSERT_GE(child, 0);
  if (child == 0) {
    int code = 0;
    std::uint8_t byte;
    if (file->read_at(0, &byte, 1).status().code() != StatusCode::kMisuse) code |= 1;
    if (file->lock_exclusive().code() != StatusCode::kMisuse) code |= 2;
    OsVfs child_vfs;
    Result<std::unique_ptr<File>> own = child_vfs.open(path, {false, false});
    if (!own.ok() || own.value()->lock_exclusive().code() != StatusCode::kBusyTimeout) code |= 4;
    ::_exit(code);
  }
  int status = 0;
  ASSERT_EQ(::waitpid(child, &status, 0), child);
  ASSERT_TRUE(WIFEXITED(status));
  EXPECT_EQ(WEXITSTATUS(status), 0) << "bit 1: read after fork, 2: lock after fork, 4: second process";
  // The child's exit did not release the parent's lock or file.
  std::uint8_t byte;
  EXPECT_EQ(file->read_at(0, &byte, 1).value(), 1u);
}
#endif

}  // namespace
}  // namespace sqlite_mt
