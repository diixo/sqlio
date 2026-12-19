#ifndef SQLITE_MT_VFS_OS_VFS_STATE_H
#define SQLITE_MT_VFS_OS_VFS_STATE_H

// Platform-independent part of OsVfs: the identities of open files, so that
// remove() can refuse to remove one. Internal to the vfs module.

#include "vfs/os_vfs.h"

#include <map>
#include <mutex>

namespace sqlite_mt {

struct OsVfs::State {
  std::mutex mutex;
  std::map<FileId, std::size_t> open_files;  // identity -> open handles

  void opened(const FileId& id) {
    std::lock_guard<std::mutex> guard(mutex);
    ++open_files[id];
  }
  void closed(const FileId& id) noexcept {
    std::lock_guard<std::mutex> guard(mutex);
    const auto it = open_files.find(id);
    if (it != open_files.end() && --it->second == 0) open_files.erase(it);
  }
  bool is_open(const FileId& id) {
    std::lock_guard<std::mutex> guard(mutex);
    return open_files.count(id) > 0;
  }
};

}  // namespace sqlite_mt

#endif  // SQLITE_MT_VFS_OS_VFS_STATE_H
