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
// Durability contract, which every implementation must honour:
// - write_at and truncate are visible to later reads at once, but survive a
//   crash or power loss only after a successful sync() of that file;
// - creating or removing a file name survives a crash only after a
//   successful Vfs::sync_directory();
// - after a failed write, truncate or sync the file contents are unknown
//   (a torn prefix may have been written) until the caller rewrites them.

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
  virtual Status remove(const std::string& path) = 0;

  // Makes file creations and removals durable.
  virtual Status sync_directory() = 0;

  // Fails with kBusyTimeout, without waiting, if another owner holds it.
  virtual Result<std::unique_ptr<FileLock>> lock_exclusive(const std::string& path) = 0;
};

}  // namespace multisqlite

#endif  // MULTISQLITE_VFS_VFS_H
