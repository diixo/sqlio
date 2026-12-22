#include "api/database_registry.h"

#include "core/check.h"
#include "vfs/os_vfs.h"

#include <utility>

namespace sqlite_mt {
namespace api {
namespace {

constexpr Status kOpenReadOnly(StatusCode::kBusyTimeout, "the database is open read-only in this process");
constexpr Status kCannotOpen(StatusCode::kNotFound, "unable to open database file");
constexpr Status kNoMemory(StatusCode::kNoMemory, "out of memory opening the database");

}  // namespace

DatabaseRegistry::~DatabaseRegistry() {
  std::lock_guard<std::mutex> lock(mutex_);
  SQLITE_MT_CHECK(entries_.empty(), "a registry's databases must go before it");
}

std::size_t DatabaseRegistry::open_count() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return entries_.size();
}

Result<std::shared_ptr<Database>> DatabaseRegistry::open(const std::string& path, SharedOpenOptions options) {
  // The file's identity, through a handle of its own (created here if
  // asked, as the engine would create it).
  FileId id;
  {
    OpenOptions probe;
    probe.create = options.create && !options.read_only;
    probe.read_only = options.read_only;
    Result<std::unique_ptr<File>> file = vfs_.open(path, probe);
    if (!file.ok()) {
      // A file that cannot be opened at all (missing, a directory, no
      // access) is SQLITE_CANTOPEN, as in SQLite.
      return file.status().code() == StatusCode::kNoMemory ? file.status() : kCannotOpen;
    }
    Result<FileId> identity = file.value()->identity();
    if (!identity.ok()) return identity.status();
    id = identity.value();
  }
  Database* shared = nullptr;
  {
    std::unique_lock<std::mutex> lock(mutex_);
    for (;;) {
      const auto found = entries_.find(id);
      if (found == entries_.end()) break;
      if (found->second.busy) {
        changed_.wait(lock);  // being opened or closed: then shared or gone
        continue;
      }
      if (found->second.read_only && !options.read_only) return kOpenReadOnly;
      ++found->second.users;
      shared = found->second.db.get();
      break;
    }
    if (shared == nullptr) {
      Entry& entry = entries_[id];
      entry.busy = true;
      entry.read_only = options.read_only;
    }
  }
  if (shared == nullptr) {
    StorageOptions storage;
    storage.read_only = options.read_only;
    storage.create = options.create;
    Result<std::unique_ptr<Database>> opened = kNoMemory;
    try {
      opened = Database::open(vfs_, path, storage);
    } catch (...) {
      opened = kNoMemory;  // below: the entry goes and the waiters wake
    }
    std::lock_guard<std::mutex> lock(mutex_);
    const auto entry = entries_.find(id);
    SQLITE_MT_CHECK(entry != entries_.end(), "an engine being opened stays registered");
    changed_.notify_all();
    if (!opened.ok()) {
      entries_.erase(entry);
      return opened.status();
    }
    entry->second.db = std::move(opened).value();
    entry->second.busy = false;
    entry->second.users = 1;
    shared = entry->second.db.get();
  }
  // One user, counted above; if the pointer cannot be made, the deleter
  // runs at once and takes the user back.
  return std::shared_ptr<Database>(shared, [this, id](Database*) { release(id); });
}

void DatabaseRegistry::release(const FileId& id) noexcept {
  std::unique_ptr<Database> closing;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    const auto entry = entries_.find(id);
    SQLITE_MT_CHECK(entry != entries_.end() && entry->second.users > 0, "a released engine is in use");
    if (--entry->second.users > 0) return;
    entry->second.busy = true;
    closing = std::move(entry->second.db);
  }
  // A failed close keeps the WAL for the next open to recover (Database::close).
  (void)closing->close();
  closing.reset();
  std::lock_guard<std::mutex> lock(mutex_);
  entries_.erase(id);
  changed_.notify_all();
}

DatabaseRegistry& process_registry() {
  static DatabaseRegistry* const registry = new DatabaseRegistry(*new OsVfs());  // never destroyed
  return *registry;
}

}  // namespace api
}  // namespace sqlite_mt
