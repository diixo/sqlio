#ifndef SQLITE_MT_VFS_OS_VFS_H
#define SQLITE_MT_VFS_OS_VFS_H

#include "vfs/vfs.h"

#include <memory>
#include <string>

namespace sqlite_mt {

// The real file system (roadmap M3-5; docs/file_format/spec.md §11-12;
// architecture §7). Paths are UTF-8. Thread-safe; a File may be used from
// several threads for reads and writes at different offsets.
//
// Platform notes:
// - Windows: CreateFileW without handle inheritance, with
//   FILE_FLAG_OVERLAPPED (M3-14: on a synchronous handle every call waits
//   for the one before, so reads waited for each fsync); positional ReadFile /
//   WriteFile, each waiting for its own completion on an event of its thread;
//   sync is FlushFileBuffers; locks are LockFileEx on SQLite's
//   lock bytes (per handle). sync_directory does nothing: NTFS journals
//   name changes, and SQLite does not sync directories on Windows either.
// - POSIX: open with O_CLOEXEC; pread / pwrite; sync is fcntl(F_FULLFSYNC)
//   on macOS and fsync elsewhere; sync_directory fsyncs the directory.
//   Locks are open-file-description locks (F_OFD_SETLK) where the system
//   has them (Linux; current macOS SDKs, as the CI macOS runner shows), so
//   they conflict with every other open of the file, also in this process,
//   and with SQLite's fcntl locks. Without them (older macOS, other BSDs) they
//   are classic fcntl locks, which belong to the process and are dropped
//   when any descriptor of the file in the process is closed. On every
//   platform OsVfs therefore records, in one table shared by every OsVfs in
//   the process (as SQLite's unix VFS keeps one inode list), which handle
//   holds each file's lock: any other handle gets kBusyTimeout, and (with
//   classic locks) closing another handle of a locked file is deferred until
//   the lock is released, as SQLite's unix VFS does. What OsVfs cannot see:
//   SQLite (or any other code) in the same process opening and closing the
//   same file drops classic locks; on such platforms an application must not
//   do that.
// - After fork(), a handle opened by the parent fails with kMisuse in the
//   child, and its destructor does no I/O (FR-DUR-06). The child must not
//   use an OsVfs at all (another thread may have held its table's mutex at
//   the fork). With open file description locks, a child that keeps an
//   inherited descriptor (fork without exec) keeps the parent's lock until
//   it closes the descriptor or exits, even after the parent died.
// - remove() of a file that has an open handle from any OsVfs in this
//   process is kMisuse.
class OsVfs final : public Vfs {
 public:
  OsVfs();
  ~OsVfs() override;
  OsVfs(const OsVfs&) = delete;
  OsVfs& operator=(const OsVfs&) = delete;

  Result<std::unique_ptr<File>> open(const std::string& path, OpenOptions options) override;
  Result<bool> exists(const std::string& path) override;
  Status remove(const std::string& path) override;
  Status sync_directory(const std::string& path) override;

  struct State;  // shared with the File objects

 private:
  std::shared_ptr<State> state_;
};

}  // namespace sqlite_mt

#endif  // SQLITE_MT_VFS_OS_VFS_H
