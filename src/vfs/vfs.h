#ifndef MULTISQLITE_VFS_VFS_H
#define MULTISQLITE_VFS_VFS_H

#include "core/bytes.h"
#include "core/result.h"
#include "core/status.h"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>

namespace multisqlite {

// Platform abstraction for files (docs/architecture.md §1, ADR-0002). All
// persistence goes through these interfaces, so tests can replace the real
// file system with MemoryVfs and inject crashes and I/O failures. The real
// Windows and POSIX implementations arrive with M3.
//
// Durability contract, which every implementation must honour and every
// caller must assume:
// - write_at and truncate are visible to later reads at once. They are
//   guaranteed to survive a crash or power loss only after a successful
//   sync() of that file. Until then they may survive wholly, in part (any
//   mix of old and new sectors, a shorter or longer file), or not at all.
// - Creating or removing a file name is guaranteed to survive only after a
//   successful sync_directory() of its directory; until then it may or may
//   not survive.
// - After a failed write, truncate or sync, the affected contents are
//   unknown. Retrying sync() does not make earlier writes durable; the
//   engine treats such a failure as an unknown outcome (architecture §2).
// - A file that is open must not be removed (kMisuse), because Windows
//   cannot remove open files portably.
//
// Errors: a missing file is kNotFound; other failures are kIoError,
// kLimitExceeded, kNoMemory or kMisuse as documented per call.

struct OpenOptions {
  bool create = false;     // create the file if it does not exist
  bool read_only = false;  // writes and truncate fail with kMisuse
};

class File {
 public:
  virtual ~File() = default;

  // Reads up to `size` bytes at `offset`; returns the number read, which is
  // smaller than `size` only at the end of the file.
  virtual Result<std::size_t> read_at(std::uint64_t offset, std::uint8_t* buffer,
                                      std::size_t size) = 0;

  // Writes all of `data` at `offset`, zero-filling any gap past the end.
  virtual Status write_at(std::uint64_t offset, ByteView data) = 0;

  // Makes the file's current contents durable.
  virtual Status sync() = 0;

  virtual Result<std::uint64_t> size() = 0;

  // Sets the size, cutting off or zero-filling the end.
  virtual Status truncate(std::uint64_t size) = 0;
};

// Exclusive ownership of a path between processes (FR-DUR-06). Released
// when the object is destroyed, or by the OS when the owning process dies.
class FileLock {
 public:
  virtual ~FileLock() = default;
};

class Vfs {
 public:
  virtual ~Vfs() = default;

  virtual Result<std::unique_ptr<File>> open(const std::string& path,
                                             OpenOptions options) = 0;
  virtual Result<bool> exists(const std::string& path) = 0;

  // kNotFound if the file does not exist, kMisuse if it is open.
  virtual Status remove(const std::string& path) = 0;

  // Makes creations and removals of names in the directory that contains
  // `path` durable (on POSIX: fsync of that directory).
  virtual Status sync_directory(const std::string& path) = 0;

  // Fails at once with kBusyTimeout if another owner holds the lock. Waiting
  // up to the configured timeout is the engine's job (architecture §7).
  virtual Result<std::unique_ptr<FileLock>> lock_exclusive(const std::string& path) = 0;
};

}  // namespace multisqlite

#endif  // MULTISQLITE_VFS_VFS_H
