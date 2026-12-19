// OsVfs for Windows (roadmap M3-5). See vfs/os_vfs.h.

#include "vfs/os_vfs.h"

#ifdef _WIN32

#include "core/check.h"
#include "vfs/os_vfs_state.h"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <new>
#include <string>
#include <utility>

namespace sqlite_mt {
namespace {

constexpr Status kNotFound(StatusCode::kNotFound, "file not found");
constexpr Status kBadPath(StatusCode::kMisuse, "path is not valid UTF-8");
constexpr Status kReadOnly(StatusCode::kMisuse, "file opened read-only");
constexpr Status kFileOpen(StatusCode::kMisuse, "cannot remove an open file");
constexpr Status kOpenFailed(StatusCode::kIoError, "CreateFileW failed");
constexpr Status kReadFailed(StatusCode::kIoError, "ReadFile failed");
constexpr Status kWriteFailed(StatusCode::kIoError, "WriteFile failed");
constexpr Status kSyncFailed(StatusCode::kIoError, "FlushFileBuffers failed");
constexpr Status kSizeFailed(StatusCode::kIoError, "GetFileSizeEx failed");
constexpr Status kTruncateFailed(StatusCode::kIoError, "SetFileInformationByHandle failed");
constexpr Status kLockFailed(StatusCode::kIoError, "LockFileEx failed");
constexpr Status kLocked(StatusCode::kBusyTimeout, "file is locked by another handle or process");
constexpr Status kIdentityFailed(StatusCode::kIoError, "cannot read the file identity");
constexpr Status kRemoveFailed(StatusCode::kIoError, "DeleteFileW failed");
constexpr Status kAttributesFailed(StatusCode::kIoError, "GetFileAttributesW failed");
constexpr Status kTooLarge(StatusCode::kLimitExceeded, "file offset or size out of range");

// Offsets must fit a signed 64-bit LARGE_INTEGER.
bool fits(std::uint64_t value) { return value <= static_cast<std::uint64_t>(INT64_MAX); }

// A single ReadFile/WriteFile call moves at most this much.
constexpr DWORD kMaxChunk = DWORD{1} << 30;

Result<std::wstring> widen(const std::string& path) {
  if (path.empty()) return std::wstring();
  const int n = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, path.data(),
                                    static_cast<int>(path.size()), nullptr, 0);
  if (n <= 0) return kBadPath;
  std::wstring wide(static_cast<std::size_t>(n), L'\0');
  MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, path.data(), static_cast<int>(path.size()),
                      &wide[0], n);
  return wide;
}

bool not_found(DWORD error) {
  return error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND;
}

OVERLAPPED at(std::uint64_t offset) {
  OVERLAPPED overlapped{};
  overlapped.Offset = static_cast<DWORD>(offset & 0xFFFFFFFFu);
  overlapped.OffsetHigh = static_cast<DWORD>(offset >> 32);
  return overlapped;
}

Result<FileId> identity_of(HANDLE handle) {
  FILE_ID_INFO info{};
  if (GetFileInformationByHandleEx(handle, FileIdInfo, &info, sizeof info)) {
    FileId id;
    id.device = info.VolumeSerialNumber;
    std::uint64_t halves[2];
    static_assert(sizeof halves == sizeof info.FileId.Identifier, "128-bit file id");
    std::memcpy(halves, info.FileId.Identifier, sizeof halves);
    id.high = halves[1];
    id.low = halves[0];
    return id;
  }
  BY_HANDLE_FILE_INFORMATION basic{};  // older file systems
  if (!GetFileInformationByHandle(handle, &basic)) return kIdentityFailed;
  FileId id;
  id.device = basic.dwVolumeSerialNumber;
  id.low = (std::uint64_t{basic.nFileIndexHigh} << 32) | basic.nFileIndexLow;
  return id;
}

class WindowsFile final : public File {
 public:
  WindowsFile(std::shared_ptr<OsVfs::State> state, HANDLE handle, bool read_only, FileId id)
      : state_(std::move(state)), handle_(handle), read_only_(read_only), id_(id) {}

  ~WindowsFile() override {
    std::lock_guard<std::mutex> guard(state_->mutex);
    release_lock_locked();
    CloseHandle(handle_);
    OsVfs::State::Entry& entry = state_->files[id_];
    if (entry.handles > 0) --entry.handles;
    state_->forget_if_unused(id_);
  }

  Result<std::size_t> read_at(std::uint64_t offset, std::uint8_t* buffer,
                              std::size_t size) override {
    SQLITE_MT_CHECK(buffer != nullptr || size == 0, "read_at into null buffer");
    std::size_t done = 0;
    while (done < size) {
      const DWORD chunk = static_cast<DWORD>(std::min<std::size_t>(size - done, kMaxChunk));
      if (!fits(offset + done)) return kTooLarge;
      OVERLAPPED overlapped = at(offset + done);
      DWORD got = 0;
      if (!ReadFile(handle_, buffer + done, chunk, &got, &overlapped)) {
        if (GetLastError() == ERROR_HANDLE_EOF) break;
        return kReadFailed;
      }
      if (got == 0) break;  // end of file
      done += got;
    }
    return done;
  }

  Status write_at(std::uint64_t offset, ByteView data) override {
    if (read_only_) return kReadOnly;
    std::size_t done = 0;
    while (done < data.size()) {
      const DWORD chunk = static_cast<DWORD>(std::min<std::size_t>(data.size() - done, kMaxChunk));
      if (!fits(offset + done)) return kTooLarge;
      OVERLAPPED overlapped = at(offset + done);
      DWORD put = 0;
      if (!WriteFile(handle_, data.data() + done, chunk, &put, &overlapped) || put == 0) {
        return kWriteFailed;
      }
      done += put;
    }
    return Status::Ok();
  }

  Status sync() override { return FlushFileBuffers(handle_) ? Status::Ok() : kSyncFailed; }

  Result<std::uint64_t> size() override {
    LARGE_INTEGER size{};
    if (!GetFileSizeEx(handle_, &size)) return kSizeFailed;
    return static_cast<std::uint64_t>(size.QuadPart);
  }

  Status truncate(std::uint64_t size) override {
    if (read_only_) return kReadOnly;
    if (!fits(size)) return kTooLarge;
    FILE_END_OF_FILE_INFO info{};
    info.EndOfFile.QuadPart = static_cast<LONGLONG>(size);
    return SetFileInformationByHandle(handle_, FileEndOfFileInfo, &info, sizeof info)
               ? Status::Ok()
               : kTruncateFailed;
  }

  Status lock_exclusive() override {
    std::lock_guard<std::mutex> guard(state_->mutex);
    OsVfs::State::Entry& entry = state_->files[id_];
    if (entry.lock_owner == this) return Status::Ok();
    if (entry.lock_owner != nullptr) return kLocked;  // another handle in this process
    // A read-only handle holds what a SQLite reader holds once it has its
    // SHARED lock: a shared lock on the shared range. Readers can join; a
    // writer cannot get its exclusive lock on that range, so it gets
    // SQLITE_BUSY. Otherwise an exclusive lock on all of SQLite's lock bytes.
    const DWORD mode = (read_only_ ? 0 : LOCKFILE_EXCLUSIVE_LOCK) | LOCKFILE_FAIL_IMMEDIATELY;
    OVERLAPPED overlapped = at(lock_start());
    if (!LockFileEx(handle_, mode, 0, lock_length(), 0, &overlapped)) {
      return GetLastError() == ERROR_LOCK_VIOLATION ? kLocked : kLockFailed;
    }
    entry.lock_owner = this;
    return Status::Ok();
  }

  void unlock() noexcept override {
    std::lock_guard<std::mutex> guard(state_->mutex);
    release_lock_locked();
  }

  Result<FileId> identity() override { return id_; }

 private:
  // With the state mutex held.
  void release_lock_locked() noexcept {
    const auto it = state_->files.find(id_);
    if (it == state_->files.end() || it->second.lock_owner != this) return;
    OVERLAPPED overlapped = at(lock_start());
    UnlockFileEx(handle_, 0, lock_length(), 0, &overlapped);
    it->second.lock_owner = nullptr;
  }

  std::uint64_t lock_start() const noexcept { return read_only_ ? kSharedFirst : kPendingByte; }
  DWORD lock_length() const noexcept {
    return static_cast<DWORD>(read_only_ ? kSharedSize : 2 + kSharedSize);
  }

  std::shared_ptr<OsVfs::State> state_;
  HANDLE handle_;
  bool read_only_;
  FileId id_;
};

}  // namespace

OsVfs::OsVfs() : state_(std::make_shared<State>()) {}
OsVfs::~OsVfs() = default;

Result<std::unique_ptr<File>> OsVfs::open(const std::string& path, OpenOptions options) {
  const Result<std::wstring> wide = widen(path);
  if (!wide.ok()) return wide.status();
  const DWORD access = GENERIC_READ | (options.read_only ? 0 : GENERIC_WRITE);
  std::lock_guard<std::mutex> guard(state_->mutex);  // atomic with remove()
  // No SECURITY_ATTRIBUTES: the handle is not inherited by child processes.
  // No FILE_SHARE_DELETE (as in SQLite): the file cannot be deleted or
  // renamed while it is open.
  HANDLE handle = CreateFileW(wide.value().c_str(), access, FILE_SHARE_READ | FILE_SHARE_WRITE,
                              nullptr, options.create ? OPEN_ALWAYS : OPEN_EXISTING,
                              FILE_ATTRIBUTE_NORMAL, nullptr);
  if (handle == INVALID_HANDLE_VALUE) return not_found(GetLastError()) ? kNotFound : kOpenFailed;
  const Result<FileId> id = identity_of(handle);
  if (!id.ok()) {
    CloseHandle(handle);
    return id.status();
  }
  std::unique_ptr<File> file;
  try {
    ++state_->files[id.value()].handles;
    file.reset(new WindowsFile(state_, handle, options.read_only, id.value()));
  } catch (const std::bad_alloc&) {
    const auto it = state_->files.find(id.value());
    if (it != state_->files.end() && it->second.handles > 0) --it->second.handles;
    state_->forget_if_unused(id.value());
    CloseHandle(handle);
    throw;
  }
  return file;
}

Result<bool> OsVfs::exists(const std::string& path) {
  const Result<std::wstring> wide = widen(path);
  if (!wide.ok()) return wide.status();
  if (GetFileAttributesW(wide.value().c_str()) != INVALID_FILE_ATTRIBUTES) return true;
  return not_found(GetLastError()) ? Result<bool>(false) : Result<bool>(kAttributesFailed);
}

Status OsVfs::remove(const std::string& path) {
  const Result<std::wstring> wide = widen(path);
  if (!wide.ok()) return wide.status();
  std::lock_guard<std::mutex> guard(state_->mutex);  // atomic with open()
  HANDLE handle = CreateFileW(wide.value().c_str(), FILE_READ_ATTRIBUTES,
                              FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                              OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
  if (handle == INVALID_HANDLE_VALUE) return not_found(GetLastError()) ? kNotFound : kOpenFailed;
  const Result<FileId> id = identity_of(handle);
  CloseHandle(handle);
  if (!id.ok()) return id.status();
  if (state_->is_open(id.value())) return kFileOpen;
  if (!DeleteFileW(wide.value().c_str())) return not_found(GetLastError()) ? kNotFound : kRemoveFailed;
  return Status::Ok();
}

Status OsVfs::sync_directory(const std::string&) { return Status::Ok(); }

}  // namespace sqlite_mt

#endif  // _WIN32
