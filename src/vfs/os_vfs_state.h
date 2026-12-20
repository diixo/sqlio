#ifndef SQLITE_MT_VFS_OS_VFS_STATE_H
#define SQLITE_MT_VFS_OS_VFS_STATE_H

// Platform-independent part of OsVfs, internal to the vfs module: per file
// identity, the open handles, which handle holds the lock, and (on
// platforms with per-process locks) descriptors whose close is deferred
// until the lock is released, as SQLite's unixInodeInfo does.

#include "vfs/os_vfs.h"

#include <cstddef>
#include <map>
#include <mutex>
#include <vector>

namespace sqlite_mt {

struct OsVfs::State {
  // One table for the whole process, shared by every OsVfs: locks belong to
  // the process (classic fcntl locks) or must at least be known to every
  // VFS in it, and remove() must see handles opened through another VFS.
  static const std::shared_ptr<State>& process() {
    static const std::shared_ptr<State> state = std::make_shared<State>();
    return state;
  }

  struct Entry {
    std::size_t handles = 0;
    const File* lock_owner = nullptr;   // the handle that holds the lock
    std::vector<int> deferred_close;    // POSIX descriptors to close on unlock
  };

  // Guards `files`; open() and remove() hold it around their system calls,
  // so a file cannot be opened between remove()'s check and its delete.
  std::mutex mutex;
  std::map<FileId, Entry> files;

  // All called with `mutex` held.
  bool is_open(const FileId& id) const {
    const auto it = files.find(id);
    return it != files.end() && it->second.handles > 0;
  }
  void forget_if_unused(const FileId& id) {
    const auto it = files.find(id);
    if (it != files.end() && it->second.handles == 0 && it->second.deferred_close.empty() &&
        it->second.lock_owner == nullptr) {
      files.erase(it);
    }
  }
};

}  // namespace sqlite_mt

#endif  // SQLITE_MT_VFS_OS_VFS_STATE_H
