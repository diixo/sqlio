#ifndef MULTISQLITE_VFS_MEMORY_VFS_H
#define MULTISQLITE_VFS_MEMORY_VFS_H

#include "vfs/vfs.h"

#include <cstddef>
#include <cstdint>
#include <memory>

namespace multisqlite {

// Operations that fault injection can target.
enum class VfsOp { kOpen, kRead, kWrite, kSync, kTruncate, kSyncDirectory, kRemove };

// In-memory Vfs for tests (roadmap M1-7). It keeps, per file, the current
// contents and the contents as of the last successful sync(), and the set of
// names as of the last sync_directory(), so crash() can model power loss
// exactly as the Vfs durability contract describes. Thread-safe.
//
// Fault injection: operations of each kind are numbered from 1 across all
// files, in the order they reach the VFS. fail_operation makes the nth
// operation of a kind return the given status without any effect;
// tear_write makes the nth write store only a prefix and then fail.
class MemoryVfs final : public Vfs {
 public:
  // Writes and truncation past this size fail with kLimitExceeded, so a
  // corrupt offset cannot make a test allocate huge buffers.
  static constexpr std::uint64_t kMaxFileSize = std::uint64_t{1} << 30;  // 1 GiB

  MemoryVfs();
  ~MemoryVfs() override;
  MemoryVfs(const MemoryVfs&) = delete;
  MemoryVfs& operator=(const MemoryVfs&) = delete;

  Result<std::unique_ptr<File>> open(const std::string& path, OpenOptions options) override;
  Result<bool> exists(const std::string& path) override;
  Status remove(const std::string& path) override;
  Status sync_directory() override;
  Result<std::unique_ptr<FileLock>> lock_exclusive(const std::string& path) override;

  // Simulates power loss and process death: unsynced contents and unsynced
  // name changes are lost, all locks are released, and every File handle
  // opened before the crash fails with kIoError from then on.
  void crash();

  // `status` must not be OK; `nth` counts from 1.
  void fail_operation(VfsOp op, std::uint64_t nth, Status status);
  void tear_write(std::uint64_t nth_write, std::size_t bytes_kept);

  // Number of operations of this kind so far.
  std::uint64_t operation_count(VfsOp op) const;

  struct State;  // shared with File and FileLock objects

 private:
  std::shared_ptr<State> state_;
};

}  // namespace multisqlite

#endif  // MULTISQLITE_VFS_MEMORY_VFS_H
