#ifndef SQLIO_VFS_MEMORY_VFS_H
#define SQLIO_VFS_MEMORY_VFS_H

#include "vfs/vfs.h"

#include <cstddef>
#include <cstdint>
#include <memory>

namespace sqlio {

// Operations that fault injection can target.
enum class VfsOp {
  kOpen,
  kRead,
  kWrite,
  kSync,
  kSize,
  kTruncate,
  kSyncDirectory,
  kRemove,
  kLock,
};

// What survives a crash of unsynced changes (see the contract in vfs.h).
enum class CrashMode {
  kLoseUnsynced,  // the minimum: exactly the state at the last syncs
  kKeepUnsynced,  // the maximum: everything written survives
  kRandom,        // seeded: each file keeps its old or new contents, or a
                  // sector-by-sector mix (torn pages, partly written tails);
                  // each unsynced name change survives or not
};

// Whether a MemoryVfs keeps what a crash would leave.
enum class MemoryDurability {
  kTracked,  // for tests: sync() copies each file aside so crash() can model power loss
  kNone,     // for a ":memory:" database: nothing survives the process, so a
             // sync() has nothing to keep (and costs nothing); crash() is refused
};

// In-memory Vfs, for tests (roadmap M1-7) and ":memory:" databases. Tracked
// (the default), it keeps, per file, the current contents and the contents
// as of the last successful sync(), and per directory the names as of the
// last sync_directory(), so crash() can model power loss as the Vfs contract
// allows. Thread-safe.
//
// Directories are the part of a path before its last '/' or '\'.
//
// Fault injection: every call that reaches the VFS counts as one operation
// of its kind, including calls that are then rejected (stale handle,
// read-only handle, size limit, missing file). fail_operation and
// tear_write target the nth operation of a kind after the call (1 = the
// next one): the operation returns the given status without effect, or,
// for tear_write, stores only a prefix of the data and fails.
class MemoryVfs final : public Vfs {
 public:
  // Writes and truncation past this size fail with kLimitExceeded, so a
  // corrupt offset cannot make a test allocate huge buffers.
  static constexpr std::uint64_t kMaxFileSize = std::uint64_t{1} << 30;  // 1 GiB
  // Granularity of torn writes in CrashMode::kRandom.
  static constexpr std::size_t kSectorSize = 512;

  explicit MemoryVfs(MemoryDurability durability = MemoryDurability::kTracked);
  ~MemoryVfs() override;
  MemoryVfs(const MemoryVfs&) = delete;
  MemoryVfs& operator=(const MemoryVfs&) = delete;

  Result<std::unique_ptr<File>> open(const std::string& path, OpenOptions options) override;
  Result<bool> exists(const std::string& path) override;  // not counted, no faults
  Status remove(const std::string& path) override;
  Status sync_directory(const std::string& path) override;

  // Simulates power loss and process death: unsynced contents and name
  // changes survive according to `mode` (and `seed` for kRandom), all file locks
  // are released, and every File handle opened before the crash fails with
  // kIoError from then on. Tracked durability only (a programming error otherwise).
  void crash(CrashMode mode = CrashMode::kLoseUnsynced, std::uint64_t seed = 0);

  // `status` must not be OK; `nth` counts from 1. Scheduling two faults for
  // the same operation is a programming error and aborts.
  void fail_operation(VfsOp op, std::uint64_t nth, Status status);
  void tear_write(std::uint64_t nth_write, std::size_t bytes_kept);

  // Number of operations of this kind so far.
  std::uint64_t operation_count(VfsOp op) const;

  MemoryDurability durability() const;

  // Bytes sync() has copied aside so far (for tests: none when untracked).
  std::uint64_t bytes_kept_by_sync() const;

  struct State;  // shared with File and FileLock objects

 private:
  std::shared_ptr<State> state_;
};

}  // namespace sqlio

#endif  // SQLIO_VFS_MEMORY_VFS_H
