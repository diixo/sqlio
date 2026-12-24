#include "vfs/memory_vfs.h"

#include "core/check.h"

#include <algorithm>
#include <array>
#include <cstring>
#include <map>
#include <mutex>
#include <new>
#include <optional>
#include <random>
#include <string>
#include <vector>

namespace sqlio {
namespace {

constexpr std::size_t kOpCount = 9;

std::size_t index_of(VfsOp op) { return static_cast<std::size_t>(op); }

constexpr Status kNotFound(StatusCode::kNotFound, "file not found");
constexpr Status kStaleHandle(StatusCode::kIoError, "file handle invalidated by a crash");
constexpr Status kReadOnly(StatusCode::kMisuse, "file opened read-only");
constexpr Status kFileOpen(StatusCode::kMisuse, "cannot remove an open file");
constexpr Status kTooLarge(StatusCode::kLimitExceeded, "file offset or size out of range");
constexpr Status kLocked(StatusCode::kBusyTimeout, "file is locked by another handle");
constexpr Status kTorn(StatusCode::kIoError, "torn write (injected)");
constexpr Status kOutOfMemory(StatusCode::kNoMemory, "out of memory in MemoryVfs");

struct FileData {
  std::uint64_t id = 0;  // identity, unique per created file
  std::vector<std::uint8_t> current;
  std::vector<std::uint8_t> durable;
  std::size_t open_handles = 0;
};

struct Fault {
  std::uint64_t nth;
  Status status;
  std::optional<std::size_t> torn_bytes;  // writes only: keep a prefix, then fail
};

std::string directory_of(const std::string& path) {
  const std::size_t slash = path.find_last_of("/\\");
  return slash == std::string::npos ? std::string() : path.substr(0, slash);
}

// Contents after a crash in CrashMode::kRandom: old, new, or a mix of old
// and new sectors with the length of either version.
std::vector<std::uint8_t> random_survivor(const FileData& data, std::mt19937_64& rng) {
  switch (rng() % 3) {
    case 0: return data.durable;
    case 1: return data.current;
    default: break;
  }
  const std::size_t length = (rng() % 2 == 0) ? data.durable.size() : data.current.size();
  std::vector<std::uint8_t> mixed(length, 0);
  for (std::size_t start = 0; start < length; start += MemoryVfs::kSectorSize) {
    const auto& source = (rng() % 2 == 0) ? data.durable : data.current;
    const std::size_t end = std::min(length, start + MemoryVfs::kSectorSize);
    for (std::size_t i = start; i < end && i < source.size(); ++i) mixed[i] = source[i];
  }
  return mixed;
}

}  // namespace

struct MemoryVfs::State {
  using Names = std::map<std::string, std::shared_ptr<FileData>>;

  explicit State(MemoryDurability d) : durability(d) {}

  const MemoryDurability durability;
  std::mutex mutex;
  Names names;          // current
  Names durable_names;  // as of the last sync_directory of each directory
  std::map<std::uint64_t, std::uint64_t> locks;  // file id -> lock token
  std::uint64_t next_lock_token = 1;
  std::uint64_t next_file_id = 1;
  std::uint64_t generation = 0;  // incremented by crash()
  std::uint64_t bytes_kept = 0;  // copied aside by sync()
  std::array<std::uint64_t, kOpCount> counts{};
  std::array<std::vector<Fault>, kOpCount> faults;

  // Counts one operation and returns the fault planned for it, if any.
  // Called with the mutex held.
  std::optional<Fault> next(VfsOp op) {
    const std::size_t i = index_of(op);
    const std::uint64_t number = ++counts[i];
    auto& planned = faults[i];
    const auto it = std::find_if(planned.begin(), planned.end(),
                                 [number](const Fault& f) { return f.nth == number; });
    if (it == planned.end()) return std::nullopt;
    Fault fault = *it;
    planned.erase(it);
    return fault;
  }

  void schedule(VfsOp op, std::uint64_t nth, Fault fault) {
    SQLIO_CHECK(nth > 0, "operations are numbered from 1");
    const std::size_t i = index_of(op);
    fault.nth = counts[i] + nth;
    const bool duplicate =
        std::any_of(faults[i].begin(), faults[i].end(),
                    [&fault](const Fault& f) { return f.nth == fault.nth; });
    SQLIO_CHECK(!duplicate, "two faults scheduled for the same operation");
    faults[i].push_back(fault);
  }
};

namespace {

using State = MemoryVfs::State;

class MemoryFile final : public File {
 public:
  MemoryFile(std::shared_ptr<State> state, std::shared_ptr<FileData> data,
             bool read_only, std::uint64_t generation)
      : state_(std::move(state)), data_(std::move(data)), read_only_(read_only),
        generation_(generation) {}

  ~MemoryFile() override {
    std::lock_guard<std::mutex> guard(state_->mutex);
    release_lock();
    // After a crash the handle no longer counts as open.
    if (state_->generation == generation_ && data_->open_handles > 0) --data_->open_handles;
  }

  Status lock_exclusive() override {
    std::lock_guard<std::mutex> guard(state_->mutex);
    const auto fault = state_->next(VfsOp::kLock);
    if (state_->generation != generation_) return kStaleHandle;
    if (fault) return fault->status;
    if (lock_token_ != 0) return Status::Ok();  // already held
    if (state_->locks.count(data_->id) > 0) return kLocked;
    lock_token_ = state_->next_lock_token++;
    state_->locks.emplace(data_->id, lock_token_);
    return Status::Ok();
  }

  void unlock() noexcept override {
    std::lock_guard<std::mutex> guard(state_->mutex);
    release_lock();
  }

  Result<FileId> identity() override {
    std::lock_guard<std::mutex> guard(state_->mutex);
    if (state_->generation != generation_) return kStaleHandle;
    FileId id;
    id.low = data_->id;
    return id;
  }

  Result<std::size_t> read_at(std::uint64_t offset, std::uint8_t* buffer,
                              std::size_t size) override {
    SQLIO_CHECK(buffer != nullptr || size == 0, "read_at into null buffer");
    std::lock_guard<std::mutex> guard(state_->mutex);
    const auto fault = state_->next(VfsOp::kRead);
    if (state_->generation != generation_) return kStaleHandle;
    if (fault) return fault->status;
    const auto& bytes = data_->current;
    if (offset >= bytes.size()) return std::size_t{0};
    const std::size_t start = static_cast<std::size_t>(offset);
    const std::size_t n = std::min(size, bytes.size() - start);
    if (n > 0) std::memcpy(buffer, bytes.data() + start, n);
    return n;
  }

  Status write_at(std::uint64_t offset, ByteView data) override {
    std::lock_guard<std::mutex> guard(state_->mutex);
    const auto fault = state_->next(VfsOp::kWrite);
    if (state_->generation != generation_) return kStaleHandle;
    if (read_only_) return kReadOnly;
    if (offset > MemoryVfs::kMaxFileSize || data.size() > MemoryVfs::kMaxFileSize - offset) {
      return kTooLarge;
    }
    std::size_t length = data.size();
    Status result = Status::Ok();
    if (fault) {
      if (!fault->torn_bytes.has_value()) return fault->status;
      length = std::min(length, *fault->torn_bytes);
      result = fault->status;
    }
    auto& bytes = data_->current;
    const std::size_t start = static_cast<std::size_t>(offset);
    try {
      if (bytes.size() < start + length) bytes.resize(start + length, 0);
    } catch (const std::bad_alloc&) {
      return kOutOfMemory;
    }
    if (length > 0) std::memcpy(bytes.data() + start, data.data(), length);
    return result;
  }

  Status sync() override {
    std::lock_guard<std::mutex> guard(state_->mutex);
    const auto fault = state_->next(VfsOp::kSync);
    if (state_->generation != generation_) return kStaleHandle;
    if (fault) return fault->status;
    if (state_->durability == MemoryDurability::kNone) return Status::Ok();  // nothing to keep
    try {
      // Copied aside, then swapped in: running out of memory must keep what
      // an earlier sync made durable (vector assignment may clear first).
      std::vector<std::uint8_t> copy(data_->current);
      data_->durable.swap(copy);
      state_->bytes_kept += data_->durable.size();
    } catch (const std::bad_alloc&) {
      return kOutOfMemory;
    }
    return Status::Ok();
  }

  Result<std::uint64_t> size() override {
    std::lock_guard<std::mutex> guard(state_->mutex);
    const auto fault = state_->next(VfsOp::kSize);
    if (state_->generation != generation_) return kStaleHandle;
    if (fault) return fault->status;
    return static_cast<std::uint64_t>(data_->current.size());
  }

  Status truncate(std::uint64_t size) override {
    std::lock_guard<std::mutex> guard(state_->mutex);
    const auto fault = state_->next(VfsOp::kTruncate);
    if (state_->generation != generation_) return kStaleHandle;
    if (read_only_) return kReadOnly;
    if (size > MemoryVfs::kMaxFileSize) return kTooLarge;
    if (fault) return fault->status;
    try {
      data_->current.resize(static_cast<std::size_t>(size), 0);
    } catch (const std::bad_alloc&) {
      return kOutOfMemory;
    }
    return Status::Ok();
  }

 private:
  // Called with the mutex held. Releases only if this handle still owns the
  // lock: after a crash the file may be locked by a new handle.
  void release_lock() noexcept {
    if (lock_token_ == 0) return;
    const auto it = state_->locks.find(data_->id);
    if (it != state_->locks.end() && it->second == lock_token_) state_->locks.erase(it);
    lock_token_ = 0;
  }

  std::shared_ptr<State> state_;
  std::shared_ptr<FileData> data_;
  bool read_only_;
  std::uint64_t generation_;
  std::uint64_t lock_token_ = 0;  // 0: not locked
};

}  // namespace

MemoryVfs::MemoryVfs(MemoryDurability durability) : state_(std::make_shared<State>(durability)) {}
MemoryVfs::~MemoryVfs() = default;

MemoryDurability MemoryVfs::durability() const { return state_->durability; }

std::uint64_t MemoryVfs::bytes_kept_by_sync() const {
  std::lock_guard<std::mutex> guard(state_->mutex);
  return state_->bytes_kept;
}

Result<std::unique_ptr<File>> MemoryVfs::open(const std::string& path, OpenOptions options) {
  std::lock_guard<std::mutex> guard(state_->mutex);
  if (auto fault = state_->next(VfsOp::kOpen)) return fault->status;
  try {
    auto it = state_->names.find(path);
    if (it == state_->names.end()) {
      if (!options.create) return kNotFound;
      auto data = std::make_shared<FileData>();
      data->id = state_->next_file_id++;
      it = state_->names.emplace(path, std::move(data)).first;
    }
    auto file = std::make_unique<MemoryFile>(state_, it->second, options.read_only,
                                             state_->generation);
    ++it->second->open_handles;
    return std::unique_ptr<File>(std::move(file));
  } catch (const std::bad_alloc&) {
    return kOutOfMemory;
  }
}

Result<bool> MemoryVfs::exists(const std::string& path) {
  std::lock_guard<std::mutex> guard(state_->mutex);
  return state_->names.count(path) > 0;
}

Status MemoryVfs::remove(const std::string& path) {
  std::lock_guard<std::mutex> guard(state_->mutex);
  if (auto fault = state_->next(VfsOp::kRemove)) return fault->status;
  const auto it = state_->names.find(path);
  if (it == state_->names.end()) return kNotFound;
  if (it->second->open_handles > 0) return kFileOpen;
  state_->names.erase(it);
  return Status::Ok();
}

Status MemoryVfs::sync_directory(const std::string& path) {
  std::lock_guard<std::mutex> guard(state_->mutex);
  if (auto fault = state_->next(VfsOp::kSyncDirectory)) return fault->status;
  if (state_->durability == MemoryDurability::kNone) return Status::Ok();
  const std::string directory = directory_of(path);
  // Within this directory, the durable names become the current names. Built
  // aside and swapped in: running out of memory changes nothing.
  State::Names durable;
  for (const auto& entry : state_->durable_names) {
    if (directory_of(entry.first) != directory) durable.insert(entry);
  }
  for (const auto& entry : state_->names) {
    if (directory_of(entry.first) == directory) durable.insert(entry);
  }
  state_->durable_names.swap(durable);
  return Status::Ok();
}

void MemoryVfs::crash(CrashMode mode, std::uint64_t seed) {
  std::lock_guard<std::mutex> guard(state_->mutex);
  SQLIO_CHECK(state_->durability == MemoryDurability::kTracked, "crash() needs tracked durability");
  std::mt19937_64 rng(seed);

  // Names: decide per path which version of the directory entry survives.
  State::Names survivors;
  std::vector<std::string> paths;
  for (const auto& entry : state_->names) paths.push_back(entry.first);
  for (const auto& entry : state_->durable_names) {
    if (state_->names.count(entry.first) == 0) paths.push_back(entry.first);
  }
  std::sort(paths.begin(), paths.end());  // deterministic for a given seed
  for (const std::string& path : paths) {
    const auto current = state_->names.find(path);
    const auto durable = state_->durable_names.find(path);
    const bool has_current = current != state_->names.end();
    const bool has_durable = durable != state_->durable_names.end();
    bool keep_current = false;
    if (has_current && has_durable && current->second == durable->second) {
      keep_current = true;  // unchanged since the last directory sync
    } else if (mode == CrashMode::kKeepUnsynced) {
      keep_current = true;
    } else if (mode == CrashMode::kRandom) {
      keep_current = rng() % 2 == 0;
    }
    if (keep_current && has_current) survivors.insert(*current);
    if (!keep_current && has_durable) survivors.insert(*durable);
  }

  // Contents of every surviving file, in path order.
  std::vector<FileData*> done;
  for (auto& entry : survivors) {
    FileData* data = entry.second.get();
    if (std::find(done.begin(), done.end(), data) != done.end()) continue;
    done.push_back(data);
    if (mode == CrashMode::kKeepUnsynced) {
      data->durable = data->current;
    } else if (mode == CrashMode::kRandom) {
      data->durable = random_survivor(*data, rng);
    }
    data->current = data->durable;
  }
  for (auto& entry : state_->names) entry.second->open_handles = 0;
  for (auto& entry : state_->durable_names) entry.second->open_handles = 0;

  state_->names = survivors;
  state_->durable_names = survivors;
  state_->locks.clear();
  ++state_->generation;
}

void MemoryVfs::fail_operation(VfsOp op, std::uint64_t nth, Status status) {
  SQLIO_CHECK(!status.ok(), "fail_operation needs an error status");
  std::lock_guard<std::mutex> guard(state_->mutex);
  state_->schedule(op, nth, Fault{0, status, std::nullopt});
}

void MemoryVfs::tear_write(std::uint64_t nth_write, std::size_t bytes_kept) {
  std::lock_guard<std::mutex> guard(state_->mutex);
  state_->schedule(VfsOp::kWrite, nth_write, Fault{0, kTorn, bytes_kept});
}

std::uint64_t MemoryVfs::operation_count(VfsOp op) const {
  std::lock_guard<std::mutex> guard(state_->mutex);
  return state_->counts[index_of(op)];
}

}  // namespace sqlio
