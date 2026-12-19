#ifndef SQLITE_MT_VFS_VFS_H
#define SQLITE_MT_VFS_VFS_H

#include "core/bytes.h"
#include "core/result.h"
#include "core/status.h"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>

namespace sqlite_mt {

// Platform abstraction for files (docs/architecture.md §1, ADR-0002). All
// persistence goes through these interfaces, so tests can replace the real
// file system with MemoryVfs and inject crashes and I/O failures; OsVfs
// (vfs/os_vfs.h) is the real one for Windows and POSIX.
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

// Identifies a file itself, not a path to it: two handles of one file
// (through any path, link or alias) have equal ids (architecture "Engine and
// threads": one engine per file identity).
struct FileId {
  std::uint64_t device = 0;  // volume serial or st_dev
  std::uint64_t high = 0;    // file id (Windows 128-bit id: high half)
  std::uint64_t low = 0;     // file id (low half) or st_ino
  friend bool operator==(const FileId& a, const FileId& b) noexcept {
    return a.device == b.device && a.high == b.high && a.low == b.low;
  }
  friend bool operator!=(const FileId& a, const FileId& b) noexcept { return !(a == b); }
  friend bool operator<(const FileId& a, const FileId& b) noexcept {
    if (a.device != b.device) return a.device < b.device;
    if (a.high != b.high) return a.high < b.high;
    return a.low < b.low;
  }
};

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

  // Takes SQLite's exclusive lock on this file (docs/file_format/spec.md
  // §11; FR-DUR-06, FR-FMT-04): byte-range locks on SQLite's pending byte,
  // reserved byte and shared range, so no other handle, in this process or
  // another, can take it, and a SQLite process opening the file gets
  // SQLITE_BUSY. Fails at once with kBusyTimeout if another handle holds
  // any of those locks (waiting is the engine's job). Held until unlock(),
  // the handle's destruction, or the death of the process. Taking it again
  // while held does nothing. On a read-only handle the lock is shared: it
  // keeps writers (SQLite's and ours) out but lets SQLite readers in.
  virtual Status lock_exclusive() = 0;
  virtual void unlock() noexcept = 0;

  virtual Result<FileId> identity() = 0;
};

// SQLite's lock bytes (spec §11): the pending byte at 1 GiB, the reserved
// byte after it, and the shared range of 510 bytes after that. Pages never
// start in this range: SQLite leaves the page that contains it unused.
inline constexpr std::uint64_t kPendingByte = 0x40000000;
inline constexpr std::uint64_t kReservedByte = kPendingByte + 1;
inline constexpr std::uint64_t kSharedFirst = kPendingByte + 2;
inline constexpr std::uint64_t kSharedSize = 510;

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

};

}  // namespace sqlite_mt

#endif  // SQLITE_MT_VFS_VFS_H
