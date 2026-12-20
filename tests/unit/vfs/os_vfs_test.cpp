// The real file system VFS (roadmap M3-5; docs/file_format/spec.md §11-12;
// FR-DUR-06, FR-FMT-04): the VFS contract on real files, SQLite's
// exclusive lock against the pinned SQLite, file identity, and handles
// after fork().

#include "vfs/os_vfs.h"

#include "support/sqlite_oracle.h"

#include <gtest/gtest.h>

#include <array>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <iostream>
#include <thread>
#include <memory>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#ifndef _WIN32
#include <fcntl.h>
#include <signal.h>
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

// Names that cannot exist do not exist (as SQLite's xAccess reads them): a
// name longer than the file system allows, and a path through a file.
TEST(OsVfsTest, NamesThatCannotExistDoNotExist) {
  TempDir dir;
  OsVfs vfs;
  const Result<bool> long_name = vfs.exists(dir.file(std::string(700, 'n')));
  ASSERT_TRUE(long_name.ok()) << long_name.status().to_string();
  EXPECT_FALSE(long_name.value());
  const std::string file = dir.file("plain");
  { auto f = open_file(vfs, file); }
  const Result<bool> through_file = vfs.exists(file + "/below");
  ASSERT_TRUE(through_file.ok()) << through_file.status().to_string();
  EXPECT_FALSE(through_file.value());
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

// Every OsVfs in a process shares one table of open files: a file open
// through one cannot be removed through another (with per-instance tables
// POSIX unlinked it and Windows refused with another error).
TEST(OsVfsTest, OpenFilesAreKnownToEveryOsVfsInTheProcess) {
  TempDir dir;
  OsVfs first;
  const std::string path = dir.file("db");
  auto file = open_file(first, path);
  {
    OsVfs second;
    EXPECT_EQ(second.remove(path).code(), StatusCode::kMisuse);
  }
  EXPECT_TRUE(std::filesystem::exists(path));
  file.reset();
  OsVfs third;
  EXPECT_TRUE(third.remove(path).ok());
}

// Many threads opening, locking, unlocking and closing one file through
// several OsVfs objects: at most one holds the lock at any time, and remove
// never succeeds while a handle is open (run under TSan in CI).
TEST(OsVfsTest, ConcurrentOpensLocksAndClosesKeepOneLockHolder) {
  TempDir dir;
  const std::string path = dir.file("db");
  { OsVfs vfs; open_file(vfs, path); }
  OsVfs vfs_a;
  OsVfs vfs_b;
  std::atomic<int> holders{0};
  std::atomic<int> max_holders{0};
  std::atomic<int> locked_rounds{0};
  std::atomic<bool> removed{false};
  std::vector<std::thread> threads;
  for (int t = 0; t < 6; ++t) {
    threads.emplace_back([&, t] {
      Vfs& vfs = t % 2 == 0 ? static_cast<Vfs&>(vfs_a) : static_cast<Vfs&>(vfs_b);
      for (int round = 0; round < 200; ++round) {
        Result<std::unique_ptr<File>> file = vfs.open(path, {false, false});
        if (!file.ok()) {
          ADD_FAILURE() << file.status().to_string();
          return;
        }
        if (vfs.remove(path).ok()) removed = true;  // never: this handle is open
        if (file.value()->lock_exclusive().ok()) {
          const int now = ++holders;
          int seen = max_holders.load();
          while (now > seen && !max_holders.compare_exchange_weak(seen, now)) {
          }
          std::this_thread::yield();
          --holders;
          ++locked_rounds;
          if (round % 3 != 0) file.value()->unlock();  // else: closing releases
        }
      }
    });
  }
  for (std::thread& thread : threads) thread.join();
  EXPECT_EQ(max_holders.load(), 1);
  EXPECT_GT(locked_rounds.load(), 0);
  EXPECT_FALSE(removed.load());
  EXPECT_TRUE(std::filesystem::exists(path));
}

// Reads and writes on a handle go on while the same handle syncs (M3-14):
// a reader of the WAL, or the next commit's append, must not wait for a
// committer's fsync. Each round writes enough unsynced data that the sync
// takes a while, while another thread reads (or writes) 4 KiB at a time and
// counts the calls that began and ended within the sync. Returns the best
// rate of such calls per millisecond over the syncs of at least 20 ms (-1
// if none took that long), and a report.
std::pair<double, std::string> calls_per_ms_during_syncs(File& file, bool writes) {
  const std::string block(1 << 20, 'x');
  constexpr int kRounds = 4;
  constexpr int kBlocksPerRound = 48;  // MiB written before each sync
  std::atomic<int> sequence{0};        // odd while round (sequence / 2) syncs
  std::array<std::atomic<int>, kRounds> inside{};
  std::array<double, kRounds> sync_ms{};
  std::atomic<bool> stop{false};
  std::thread other([&] {
    std::vector<std::uint8_t> buffer(4096, 0x5A);
    for (std::uint64_t i = 0; !stop.load(); ++i) {
      const int before = sequence.load();
      Status status = Status::Ok();
      if (writes) {
        // Past the rounds' data, within 16 MiB.
        status = file.write_at((std::uint64_t{64} << 20) + (i % 4096) * 4096,
                               ByteView(buffer.data(), buffer.size()));
      } else {
        status = file.read_at(0, buffer.data(), buffer.size()).status();
      }
      const int after = sequence.load();
      if (!status.ok()) {
        ADD_FAILURE() << status.to_string();
        return;
      }
      if (before == after && before % 2 == 1) ++inside[static_cast<std::size_t>(before / 2)];
    }
  });
  for (int round = 0; round < kRounds; ++round) {
    for (int b = 0; b < kBlocksPerRound; ++b) {
      EXPECT_TRUE(file.write_at(std::uint64_t{static_cast<unsigned>(b)} << 20, view(block)).ok());
    }
    sequence = round * 2 + 1;
    const auto started = std::chrono::steady_clock::now();
    EXPECT_TRUE(file.sync().ok());
    sync_ms[static_cast<std::size_t>(round)] =
        std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - started).count();
    sequence = round * 2 + 2;
  }
  stop = true;
  other.join();
  double best = -1;
  std::string report;
  for (int round = 0; round < kRounds; ++round) {
    const auto r = static_cast<std::size_t>(round);
    report += " " + std::to_string(static_cast<int>(sync_ms[r])) + "ms:" + std::to_string(inside[r].load());
    if (sync_ms[r] >= 20.0) best = std::max(best, inside[r].load() / sync_ms[r]);
  }
  return {best, report};
}

// Checked: reads on Windows. A synchronous handle measured 0-1 read per
// sync (under 0.1 per millisecond), an overlapped one about 400 per
// millisecond. Printed only: writes (a synchronous handle already let
// hundreds through during a sync, so they cannot tell the handles apart)
// and POSIX (unchanged by M3-14; whether a call waits for fsync there is the
// kernel's business). Skipped when no sync took long enough to measure.
TEST(OsVfsTest, ReadsOnAHandleGoOnWhileItSyncs) {
  TempDir dir;
  OsVfs vfs;
  auto file = open_file(vfs, dir.file("big"));
  double read_rate = -1;
  for (const bool writes : {false, true}) {
    const std::pair<double, std::string> measured = calls_per_ms_during_syncs(*file, writes);
    std::cout << "[ syncs, " << (writes ? "writes" : "reads") << " (ms:calls inside) ]" << measured.second << "\n";
    if (!writes) read_rate = measured.first;
  }
#ifdef _WIN32
  if (read_rate < 0) GTEST_SKIP() << "every sync took under 20 ms: nothing to measure";
  EXPECT_GE(read_rate, 10.0) << "reads waited for the sync";
#else
  (void)read_rate;
  GTEST_SKIP() << "measured on Windows only (numbers printed above)";
#endif
}
// --- SQLite's exclusive lock (spec §11) -----------------------------------------

#ifndef _WIN32
// Runs `child` in a forked process and returns its exit code (or -1 if it
// did not exit within the deadline, after killing it).
int run_in_child(const std::function<int()>& child) {
  const pid_t pid = ::fork();
  if (pid < 0) return -1;
  if (pid == 0) ::_exit(child());
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
  int status = 0;
  for (;;) {
    const pid_t done = ::waitpid(pid, &status, WNOHANG);
    if (done == pid) return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
    if (done < 0 || std::chrono::steady_clock::now() > deadline) {
      ::kill(pid, SIGKILL);
      ::waitpid(pid, &status, 0);
      return -1;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
}
#endif

// What a SQLite connection gets when it runs `sql` on `path`: "ok", or its
// error message. On POSIX it runs in another process, so the result does
// not depend on whether locks separate handles of one process; on Windows
// locks are per handle, so the same process is as good.
std::string sqlite_attempt(const std::string& path, const std::string& sql) {
  const auto attempt = [&]() -> std::string {
    try {
      OracleDb db(path);
      db.exec(sql);
      return "ok";
    } catch (const std::runtime_error& error) {
      return error.what();
    }
  };
#ifdef _WIN32
  return attempt();
#else
  // The child reports through its exit code: 0 ok, 1 locked, 2 other error.
  const int code = run_in_child([&] {
    const std::string result = attempt();
    if (result == "ok") return 0;
    return result.find("locked") != std::string::npos ? 1 : 2;
  });
  return code == 0 ? "ok" : code == 1 ? "database is locked" : "error " + std::to_string(code);
#endif
}

bool is_locked(const std::string& result) { return result.find("locked") != std::string::npos; }

std::string make_database(const TempDir& dir) {
  const std::string path = dir.file("db");
  OracleDb db(path);
  db.exec("CREATE TABLE t(x); INSERT INTO t VALUES (1)");
  return path;
}

TEST(OsVfsLockTest, AnotherHandleOfThisVfsCannotTakeTheLock) {
  TempDir dir;
  OsVfs vfs;
  auto first = open_file(vfs, dir.file("db"));
  auto second = open_file(vfs, dir.file("db"));
  ASSERT_TRUE(first->lock_exclusive().ok());
  EXPECT_TRUE(first->lock_exclusive().ok());  // again: nothing changes
  EXPECT_EQ(second->lock_exclusive().code(), StatusCode::kBusyTimeout);
  second->unlock();  // not the owner: releases nothing
  EXPECT_EQ(second->lock_exclusive().code(), StatusCode::kBusyTimeout);
  first->unlock();
  EXPECT_TRUE(second->lock_exclusive().ok());
  second.reset();  // closing releases
  EXPECT_TRUE(first->lock_exclusive().ok());
}

// The point of the lock: SQLite cannot read or write the file while
// sqlite-mt holds it, and works again once it is released.
TEST(OsVfsLockTest, SqliteGetsBusyWhileTheLockIsHeld) {
  TempDir dir;
  const std::string path = make_database(dir);
  OsVfs vfs;
  auto file = open_file(vfs, path);
  ASSERT_TRUE(file->lock_exclusive().ok());
  EXPECT_PRED1(is_locked, sqlite_attempt(path, "SELECT x FROM t"));
  EXPECT_PRED1(is_locked, sqlite_attempt(path, "INSERT INTO t VALUES (2)"));
  file->unlock();
  EXPECT_EQ(sqlite_attempt(path, "SELECT x FROM t"), "ok");
}

// Closing another handle of a locked file must not drop the lock (with
// classic fcntl locks, closing any descriptor would).
TEST(OsVfsLockTest, ClosingAnotherHandleKeepsTheLock) {
  TempDir dir;
  const std::string path = make_database(dir);
  OsVfs vfs;
  auto owner = open_file(vfs, path);
  ASSERT_TRUE(owner->lock_exclusive().ok());
  open_file(vfs, path).reset();  // e.g. opened to learn the identity
  EXPECT_PRED1(is_locked, sqlite_attempt(path, "SELECT x FROM t"));
  owner.reset();  // releases the lock and the deferred descriptor
  EXPECT_EQ(sqlite_attempt(path, "SELECT x FROM t"), "ok");
}

// A read-only handle holds a shared lock: SQLite may read, not write.
TEST(OsVfsLockTest, AReadOnlyHandleHoldsASharedLock) {
  TempDir dir;
  const std::string path = make_database(dir);
  OsVfs vfs;
  auto file = open_file(vfs, path, {false, true});
  ASSERT_TRUE(file->lock_exclusive().ok());
  EXPECT_EQ(sqlite_attempt(path, "SELECT x FROM t"), "ok");
  EXPECT_PRED1(is_locked, sqlite_attempt(path, "INSERT INTO t VALUES (2)"));
  file->unlock();
  EXPECT_EQ(sqlite_attempt(path, "INSERT INTO t VALUES (2)"), "ok");
}

// And the other way round: while SQLite reads, sqlite-mt cannot take it.
// SQLite holds its lock in this process, so this needs per-handle locks.
TEST(OsVfsLockTest, TheLockIsBusyWhileSqliteReads) {
#if !defined(_WIN32) && !defined(F_OFD_SETLK)
  GTEST_SKIP() << "classic fcntl locks do not separate this process's SQLite from OsVfs";
#endif
  TempDir dir;
  const std::string path = make_database(dir);
  OracleDb db(path);
  db.exec("BEGIN; SELECT * FROM t;");
  OsVfs vfs;
  auto file = open_file(vfs, path);
  EXPECT_EQ(file->lock_exclusive().code(), StatusCode::kBusyTimeout);
  db.exec("COMMIT");
  EXPECT_TRUE(file->lock_exclusive().ok());
}

#ifndef _WIN32
// A handle inherited through fork() is refused in the child, destroying it
// there releases nothing, and another process cannot take the lock.
TEST(OsVfsLockTest, AnotherProcessIsRejectedAndInheritedHandlesAreRefused) {
  TempDir dir;
  const std::string path = make_database(dir);
  OsVfs vfs;
  auto file = open_file(vfs, path);
  ASSERT_TRUE(file->lock_exclusive().ok());
  const int code = run_in_child([&] {
    int result = 0;
    std::uint8_t byte;
    if (file->read_at(0, &byte, 1).status().code() != StatusCode::kMisuse) result |= 1;
    if (file->lock_exclusive().code() != StatusCode::kMisuse) result |= 2;
    file.reset();  // the inherited handle's destructor must not unlock
    // Another process asks the OS directly (no OsVfs: the child must not use
    // one, and the forked copy of the process-wide table would answer from
    // the parent's entry): a write lock on SQLite's lock bytes conflicts.
    const int fd = ::open(path.c_str(), O_RDWR | O_CLOEXEC);
    struct flock range {};
    range.l_type = F_WRLCK;
    range.l_whence = SEEK_SET;
    range.l_start = 0x40000000;  // SQLite's pending, reserved and shared bytes
    range.l_len = 512;
    if (fd < 0 || ::fcntl(fd, F_SETLK, &range) == 0 || (errno != EAGAIN && errno != EACCES)) result |= 4;
    if (fd >= 0) ::close(fd);
    return result;
  });
  EXPECT_EQ(code, 0) << "bit 1: read after fork, 2: lock after fork, 4: second process";
  // The child dropped its copy of the handle: the parent still holds the
  // lock, and its handle works.
  EXPECT_PRED1(is_locked, sqlite_attempt(path, "SELECT x FROM t"));
  std::uint8_t byte;
  EXPECT_EQ(file->read_at(0, &byte, 1).value(), 1u);
}
#endif

}  // namespace
}  // namespace sqlite_mt
