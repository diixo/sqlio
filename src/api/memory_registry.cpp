#include "api/memory_registry.h"

#include "core/check.h"

#include <utility>

namespace sqlio {
namespace api {
namespace {

constexpr Status kNoMemory(StatusCode::kNoMemory, "out of memory opening the database");

}  // namespace

MemoryRegistry::~MemoryRegistry() {
  std::lock_guard<std::mutex> lock(mutex_);
  SQLIO_CHECK(entries_.empty(), "a registry's databases must go before it");
}

std::size_t MemoryRegistry::open_count() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return entries_.size();
}

Result<std::shared_ptr<Database>> MemoryRegistry::open(const std::string& name) {
  Database* shared = nullptr;
  const std::string* key = nullptr;  // the entry's own name: lives until release erases it
  {
    std::unique_lock<std::mutex> lock(mutex_);
    for (;;) {
      const auto found = entries_.find(name);
      if (found == entries_.end()) break;
      if (found->second.busy) {
        changed_.wait(lock);  // being made or destroyed: then shared or gone
        continue;
      }
      ++found->second.users;
      shared = found->second.db.get();
      key = &found->first;
      break;
    }
    if (shared == nullptr) entries_[name].busy = true;
  }
  if (shared == nullptr) {
    // As a private ":memory:" database: nothing outlives it, so its syncs
    // keep nothing.
    std::unique_ptr<MemoryVfs> vfs;
    Result<std::unique_ptr<Database>> opened = kNoMemory;
    try {
      vfs = std::make_unique<MemoryVfs>(MemoryDurability::kNone);
      StorageOptions storage;
      storage.create = true;
      opened = Database::open(*vfs, "memory.db", storage);
    } catch (...) {
      opened = kNoMemory;  // below: the entry goes and the waiters wake
    }
    std::lock_guard<std::mutex> lock(mutex_);
    const auto entry = entries_.find(name);
    SQLIO_CHECK(entry != entries_.end(), "a database being made stays registered");
    changed_.notify_all();
    if (!opened.ok()) {
      entries_.erase(entry);
      return opened.status();
    }
    entry->second.vfs = std::move(vfs);
    entry->second.db = std::move(opened).value();
    entry->second.busy = false;
    entry->second.users = 1;
    shared = entry->second.db.get();
    key = &entry->first;
  }
  // One user, counted above; if the pointer cannot be made, the deleter
  // runs at once and takes the user back. The deleter holds a pointer to
  // the entry's name, not a copy, whose allocation could fail after the
  // user was counted and keep the database alive for good.
  return std::shared_ptr<Database>(shared, [this, key](Database*) { release(*key); });
}

// `name` is the entry's own key: used before the entry is erased only.
void MemoryRegistry::release(const std::string& name) noexcept {
  std::unique_ptr<Database> closing;
  std::unique_ptr<MemoryVfs> vfs;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    const auto entry = entries_.find(name);
    SQLIO_CHECK(entry != entries_.end() && entry->second.users > 0, "a released database is in use");
    if (--entry->second.users > 0) return;
    entry->second.busy = true;
    closing = std::move(entry->second.db);
    vfs = std::move(entry->second.vfs);
  }
  closing.reset();  // the engine before its VFS
  vfs.reset();
  std::lock_guard<std::mutex> lock(mutex_);
  const auto entry = entries_.find(name);  // still there: busy entries are not replaced
  SQLIO_CHECK(entry != entries_.end(), "a database being destroyed stays registered");
  entries_.erase(entry);  // `name` dies here
  changed_.notify_all();
}

MemoryRegistry& process_memory_registry() {
  static MemoryRegistry* const registry = new MemoryRegistry();  // never destroyed
  return *registry;
}

}  // namespace api
}  // namespace sqlio
