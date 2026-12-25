#ifndef SQLIO_API_MEMORY_REGISTRY_H
#define SQLIO_API_MEMORY_REGISTRY_H

// Named shared in-memory databases (roadmap M6-2c; ADR-0012): every
// connection of the process that opens `file:<name>?mode=memory&cache=shared`
// shares one in-memory database, which is gone when the last of them
// closes, as in SQLite (sqlite3BtreeOpen shares a memory database's BtShared
// by its name). The connections share one engine, as connections to a file
// do (DatabaseRegistry), so their transactions run concurrently under the
// engine's MVCC rather than under SQLite's shared-cache table locks.
//
// - Names are compared exactly (byte for byte, after the URI's %HH decoding).
// - Opens and closes of one name wait for each other; those of different
//   names do not (the engine is made and destroyed outside the lock).

#include "core/result.h"
#include "transaction/database.h"
#include "vfs/memory_vfs.h"

#include <condition_variable>
#include <cstddef>
#include <map>
#include <memory>
#include <mutex>
#include <string>

namespace sqlio {
namespace api {

class MemoryRegistry {
 public:
  MemoryRegistry() = default;
  // Every database it gave out must have gone.
  ~MemoryRegistry();
  MemoryRegistry(const MemoryRegistry&) = delete;
  MemoryRegistry& operator=(const MemoryRegistry&) = delete;

  // The in-memory database named `name`: the one open now, or a new empty
  // one. The returned pointer is one user; the database goes with the last.
  Result<std::shared_ptr<Database>> open(const std::string& name);

  // Databases open now (tests).
  std::size_t open_count() const;

 private:
  struct Entry {
    // The VFS first, so the engine goes before it.
    std::unique_ptr<MemoryVfs> vfs;
    std::unique_ptr<Database> db;
    bool busy = false;  // being made or destroyed: others wait
    std::size_t users = 0;
  };

  void release(const std::string& name) noexcept;

  mutable std::mutex mutex_;
  std::condition_variable changed_;
  std::map<std::string, Entry> entries_;
};

// The process's registry. Never destroyed, so connections may outlive
// static destructors.
MemoryRegistry& process_memory_registry();

}  // namespace api
}  // namespace sqlio

#endif  // SQLIO_API_MEMORY_REGISTRY_H
