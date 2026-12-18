#include "vfs/memory_vfs.h"

#include "core/check.h"

#include <algorithm>
#include <array>
#include <cstring>
#include <map>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <vector>

namespace multisqlite {
namespace {

constexpr std::size_t kOpCount = 7;

std::size_t index_of(VfsOp op) { return static_cast<std::size_t>(op); }

constexpr Status kNotFound(StatusCode::kIoError, "file not found");
constexpr Status kStaleHandle(StatusCode::kIoError, "file handle invalidated by a crash");
constexpr Status kReadOnly(StatusCode::kMisuse, "file opened read-only");
constexpr Status kTooLarge(StatusCode::kLimitExceeded, "file offset or size out of range");
constexpr Status kLocked(StatusCode::kBusyTimeout, "path is locked by another owner");
constexpr Status kTorn(StatusCode::kIoError, "torn write (injected)");

struct FileData {
  std::vector<std::uint8_t> current;
  std::vector<std::uint8_t> durable;
};

struct Fault {
  std::uint64_t nth;
  Status status;
  std::optional<std::size_t> torn_bytes;  // writes only: keep a prefix, then fail
};

}  // namespace

struct MemoryVfs::State {
  std::mutex mutex;
  std::map<std::string, std::shared_ptr<FileData>> names;          // current
  std::map<std::string, std::shared_ptr<FileData>> durable_names;  // as of sync_directory
  std::map<std::string, std::uint64_t> locks;                      // path -> lock token
  std::uint64_t next_lock_token = 1;
  std::uint64_t generation = 0;  // incremented by crash()
  std::array<std::uint64_t, kOpCount> counts{};
  std::array<std::vector<Fault>, kOpCount> faults;

  // Counts the operation and returns the fault planned for it, if any.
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
};

namespace {

using State = MemoryVfs::State;

class MemoryFile final : public File {
 public:
  MemoryFile(std::shared_ptr<State> state, std::shared_ptr<FileData> data,
             bool read_only, std::uint64_t generation)
      : state_(std::move(state)), data_(std::move(data)), read_only_(read_only),
        generation_(generation) {}

  Result<std::size_t> read_at(std::uint64_t offset, std::uint8_t* buffer,
                              std::size_t size) override {
    MULTISQLITE_CHECK(buffer != nullptr || size == 0, "read_at into null buffer");
    std::lock_guard<std::mutex> guard(state_->mutex);
    if (state_->generation != generation_) return kStaleHandle;
    if (auto fault = state_->next(VfsOp::kRead)) return fault->status;
    const auto& bytes = data_->current;
    if (offset >= bytes.size()) return std::size_t{0};
    const std::size_t start = static_cast<std::size_t>(offset);
    const std::size_t n = std::min(size, bytes.size() - start);
    if (n > 0) std::memcpy(buffer, bytes.data() + start, n);
    return n;
  }

  Status write_at(std::uint64_t offset, ByteView data) override {
    std::lock_guard<std::mutex> guard(state_->mutex);
    if (state_->generation != generation_) return kStaleHandle;
    if (read_only_) return kReadOnly;
    if (offset > kMaxFileSize || data.size() > kMaxFileSize - offset) return kTooLarge;
    std::size_t length = data.size();
    Status result = Status::Ok();
    if (auto fault = state_->next(VfsOp::kWrite)) {
      if (!fault->torn_bytes.has_value()) return fault->status;
      length = std::min(length, *fault->torn_bytes);
      result = fault->status;
    }
    auto& bytes = data_->current;
    const std::size_t start = static_cast<std::size_t>(offset);
    if (bytes.size() < start + length) bytes.resize(start + length, 0);
    if (length > 0) std::memcpy(bytes.data() + start, data.data(), length);
    return result;
  }

  Status sync() override {
    std::lock_guard<std::mutex> guard(state_->mutex);
    if (state_->generation != generation_) return kStaleHandle;
    if (auto fault = state_->next(VfsOp::kSync)) return fault->status;
    data_->durable = data_->current;
    return Status::Ok();
  }

  Result<std::uint64_t> size() override {
    std::lock_guard<std::mutex> guard(state_->mutex);
    if (state_->generation != generation_) return kStaleHandle;
    return static_cast<std::uint64_t>(data_->current.size());
  }

  Status truncate(std::uint64_t size) override {
    std::lock_guard<std::mutex> guard(state_->mutex);
    if (state_->generation != generation_) return kStaleHandle;
    if (read_only_) return kReadOnly;
    if (size > kMaxFileSize) return kTooLarge;
    if (auto fault = state_->next(VfsOp::kTruncate)) return fault->status;
    data_->current.resize(static_cast<std::size_t>(size), 0);
    return Status::Ok();
  }

 private:
  using File::size;
  static constexpr std::uint64_t kMaxFileSize = MemoryVfs::kMaxFileSize;

  std::shared_ptr<State> state_;
  std::shared_ptr<FileData> data_;
  bool read_only_;
  std::uint64_t generation_;
};

class MemoryFileLock final : public FileLock {
 public:
  MemoryFileLock(std::shared_ptr<State> state, std::string path, std::uint64_t token)
      : state_(std::move(state)), path_(std::move(path)), token_(token) {}

  ~MemoryFileLock() override {
    std::lock_guard<std::mutex> guard(state_->mutex);
    // Release only if this lock still owns the path: after a crash the path
    // may belong to a new owner with a different token.
    const auto it = state_->locks.find(path_);
    if (it != state_->locks.end() && it->second == token_) state_->locks.erase(it);
  }

 private:
  std::shared_ptr<State> state_;
  std::string path_;
  std::uint64_t token_;
};

}  // namespace

MemoryVfs::MemoryVfs() : state_(std::make_shared<State>()) {}
MemoryVfs::~MemoryVfs() = default;

Result<std::unique_ptr<File>> MemoryVfs::open(const std::string& path, OpenOptions options) {
  std::lock_guard<std::mutex> guard(state_->mutex);
  if (auto fault = state_->next(VfsOp::kOpen)) return fault->status;
  auto it = state_->names.find(path);
  if (it == state_->names.end()) {
    if (!options.create) return kNotFound;
    it = state_->names.emplace(path, std::make_shared<FileData>()).first;
  }
  return std::unique_ptr<File>(std::make_unique<MemoryFile>(
      state_, it->second, options.read_only, state_->generation));
}

Result<bool> MemoryVfs::exists(const std::string& path) {
  std::lock_guard<std::mutex> guard(state_->mutex);
  return state_->names.count(path) > 0;
}

Status MemoryVfs::remove(const std::string& path) {
  std::lock_guard<std::mutex> guard(state_->mutex);
  if (auto fault = state_->next(VfsOp::kRemove)) return fault->status;
  if (state_->names.erase(path) == 0) return kNotFound;
  return Status::Ok();
}

Status MemoryVfs::sync_directory() {
  std::lock_guard<std::mutex> guard(state_->mutex);
  if (auto fault = state_->next(VfsOp::kSyncDirectory)) return fault->status;
  state_->durable_names = state_->names;
  return Status::Ok();
}

Result<std::unique_ptr<FileLock>> MemoryVfs::lock_exclusive(const std::string& path) {
  std::lock_guard<std::mutex> guard(state_->mutex);
  if (state_->locks.count(path) > 0) return kLocked;
  const std::uint64_t token = state_->next_lock_token++;
  state_->locks.emplace(path, token);
  return std::unique_ptr<FileLock>(std::make_unique<MemoryFileLock>(state_, path, token));
}

void MemoryVfs::crash() {
  std::lock_guard<std::mutex> guard(state_->mutex);
  ++state_->generation;
  state_->locks.clear();
  // Every file that may still be reachable reverts to its durable contents.
  for (auto& entry : state_->names) entry.second->current = entry.second->durable;
  for (auto& entry : state_->durable_names) entry.second->current = entry.second->durable;
  state_->names = state_->durable_names;
}

void MemoryVfs::fail_operation(VfsOp op, std::uint64_t nth, Status status) {
  MULTISQLITE_CHECK(!status.ok(), "fail_operation needs an error status");
  MULTISQLITE_CHECK(nth > 0, "operations are numbered from 1");
  std::lock_guard<std::mutex> guard(state_->mutex);
  const std::size_t i = index_of(op);
  state_->faults[i].push_back(Fault{state_->counts[i] + nth, status, std::nullopt});
}

void MemoryVfs::tear_write(std::uint64_t nth_write, std::size_t bytes_kept) {
  MULTISQLITE_CHECK(nth_write > 0, "operations are numbered from 1");
  std::lock_guard<std::mutex> guard(state_->mutex);
  const std::size_t i = index_of(VfsOp::kWrite);
  state_->faults[i].push_back(Fault{state_->counts[i] + nth_write, kTorn, bytes_kept});
}

std::uint64_t MemoryVfs::operation_count(VfsOp op) const {
  std::lock_guard<std::mutex> guard(state_->mutex);
  return state_->counts[index_of(op)];
}

}  // namespace multisqlite
