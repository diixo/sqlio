#ifndef SQLITE_MT_API_DATABASE_REGISTRY_H
#define SQLITE_MT_API_DATABASE_REGISTRY_H

// One Database per file per process (architecture §6, roadmap M4-10): the
// connections of the C ABI to one file share one engine, found by the
// file's identity (FileId), not by its path, so that aliases share it too.
// A Database locks its file against every other handle (spec §11), so a
// second engine for the same file could not open it; sharing one is also
// what lets the connections' transactions run concurrently.
//
// - The first open of a file opens the engine (with recovery); the others
//   share it. It closes (checkpoint, WAL deleted) when its last user goes.
// - An open for writing opens the engine for writing; a read-only open of
//   a file whose engine is open for writing shares it (the connection
//   itself is then read-only, SessionOptions::read_only). An engine opened
//   read-only is not reopened for writing while it is in use: such an open
//   fails with BUSY_TIMEOUT (SQLITE_BUSY) until its users have gone.
// - Opens and closes of one file wait for each other; those of different
//   files do not (the engine is opened and closed outside the registry's
//   lock).

#include "core/result.h"
#include "transaction/database.h"
#include "vfs/vfs.h"

#include <condition_variable>
#include <cstddef>
#include <map>
#include <memory>
#include <mutex>
#include <string>

namespace sqlite_mt {
namespace api {

struct SharedOpenOptions {
  bool read_only = false;  // open the file read-only (if no engine has it open)
  bool create = false;     // a missing or empty file becomes a new database
};

class DatabaseRegistry {
 public:
  explicit DatabaseRegistry(Vfs& vfs) : vfs_(vfs) {}
  // Every database it gave out must have gone.
  ~DatabaseRegistry();
  DatabaseRegistry(const DatabaseRegistry&) = delete;
  DatabaseRegistry& operator=(const DatabaseRegistry&) = delete;

  // The engine of the file at `path`: the one already open in this
  // registry, or a new one (Database::open). The returned pointer is one
  // user; the engine closes when the last goes. Errors: NOT_FOUND for a
  // missing file without `create`; BUSY_TIMEOUT for an open for writing
  // while the engine is open read-only; otherwise Database::open's.
  Result<std::shared_ptr<Database>> open(const std::string& path, SharedOpenOptions options);

  // Engines open now (tests).
  std::size_t open_count() const;

 private:
  struct Entry {
    std::unique_ptr<Database> db;
    bool read_only = false;
    bool busy = false;  // being opened or closed: others wait
    std::size_t users = 0;
  };

  void release(const FileId& id) noexcept;

  Vfs& vfs_;
  mutable std::mutex mutex_;
  std::condition_variable changed_;
  std::map<FileId, Entry> entries_;
};

// The process's registry over the operating system's files (OsVfs). Never
// destroyed, so connections may outlive static destructors.
DatabaseRegistry& process_registry();

}  // namespace api
}  // namespace sqlite_mt

#endif  // SQLITE_MT_API_DATABASE_REGISTRY_H
