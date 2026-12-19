// OsVfs for POSIX systems (roadmap M3-5). See vfs/os_vfs.h.

// Open file description locks (F_OFD_SETLK) are a GNU extension on Linux.
#if defined(__linux__) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE
#endif

#include "vfs/os_vfs.h"

#ifndef _WIN32

#include "core/check.h"
#include "vfs/os_vfs_state.h"

#include <cerrno>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#include <algorithm>
#include <limits>
#include <mutex>
#include <new>
#include <string>
#include <utility>

namespace sqlite_mt {
namespace {

constexpr Status kNotFound(StatusCode::kNotFound, "file not found");
constexpr Status kReadOnly(StatusCode::kMisuse, "file opened read-only");
constexpr Status kFileOpen(StatusCode::kMisuse, "cannot remove an open file");
constexpr Status kAfterFork(StatusCode::kMisuse, "file handle used in a child process after fork");
constexpr Status kOpenFailed(StatusCode::kIoError, "open failed");
constexpr Status kReadFailed(StatusCode::kIoError, "pread failed");
constexpr Status kWriteFailed(StatusCode::kIoError, "pwrite failed");
constexpr Status kSyncFailed(StatusCode::kIoError, "fsync failed");
constexpr Status kSizeFailed(StatusCode::kIoError, "fstat failed");
constexpr Status kTruncateFailed(StatusCode::kIoError, "ftruncate failed");
constexpr Status kLockFailed(StatusCode::kIoError, "fcntl lock failed");
constexpr Status kLocked(StatusCode::kBusyTimeout, "file is locked by another handle or process");
constexpr Status kStatFailed(StatusCode::kIoError, "stat failed");
constexpr Status kRemoveFailed(StatusCode::kIoError, "unlink failed");
constexpr Status kTooLarge(StatusCode::kLimitExceeded, "file offset out of range");

#if defined(F_OFD_SETLK)
constexpr int kSetLock = F_OFD_SETLK;  // per open file description
#else
constexpr int kSetLock = F_SETLK;  // per process (macOS)
#endif

constexpr std::size_t kMaxChunk = std::size_t{1} << 30;

std::string directory_of(const std::string& path) {
  const std::size_t slash = path.find_last_of('/');
  if (slash == std::string::npos) return ".";
  return slash == 0 ? "/" : path.substr(0, slash);
}

FileId identity_of(const struct stat& st) {
  FileId id;
  id.device = static_cast<std::uint64_t>(st.st_dev);
  id.low = static_cast<std::uint64_t>(st.st_ino);
  return id;
}

bool fits_off_t(std::uint64_t value) {
  return value <= static_cast<std::uint64_t>(std::numeric_limits<off_t>::max());
}

class PosixFile final : public File {
 public:
  PosixFile(std::shared_ptr<OsVfs::State> state, int fd, bool read_only, FileId id)
      : state_(std::move(state)), fd_(fd), read_only_(read_only), id_(id), owner_(getpid()) {}

  ~PosixFile() override {
    if (getpid() == owner_) {
      unlock();
      state_->closed(id_);
    }
    // In a child after fork: only drop the descriptor. That does not release
    // the parent's locks (classic locks belong to the parent process; an
    // open file description lock stays while the parent holds it open).
    ::close(fd_);
  }

  Result<std::size_t> read_at(std::uint64_t offset, std::uint8_t* buffer,
                              std::size_t size) override {
    SQLITE_MT_CHECK(buffer != nullptr || size == 0, "read_at into null buffer");
    if (getpid() != owner_) return kAfterFork;
    std::size_t done = 0;
    while (done < size) {
      if (!fits_off_t(offset + done)) return kTooLarge;
      const ssize_t got = ::pread(fd_, buffer + done, std::min(size - done, kMaxChunk),
                                  static_cast<off_t>(offset + done));
      if (got < 0) {
        if (errno == EINTR) continue;
        return kReadFailed;
      }
      if (got == 0) break;  // end of file
      done += static_cast<std::size_t>(got);
    }
    return done;
  }

  Status write_at(std::uint64_t offset, ByteView data) override {
    if (getpid() != owner_) return kAfterFork;
    if (read_only_) return kReadOnly;
    std::size_t done = 0;
    while (done < data.size()) {
      if (!fits_off_t(offset + done)) return kTooLarge;
      const ssize_t put = ::pwrite(fd_, data.data() + done, std::min(data.size() - done, kMaxChunk),
                                   static_cast<off_t>(offset + done));
      if (put < 0) {
        if (errno == EINTR) continue;
        return kWriteFailed;
      }
      if (put == 0) return kWriteFailed;
      done += static_cast<std::size_t>(put);
    }
    return Status::Ok();
  }

  Status sync() override {
    if (getpid() != owner_) return kAfterFork;
#if defined(F_FULLFSYNC)
    // macOS: fsync does not flush the drive's cache; F_FULLFSYNC does.
    if (::fcntl(fd_, F_FULLFSYNC) == 0) return Status::Ok();
#endif
    while (::fsync(fd_) != 0) {
      if (errno != EINTR) return kSyncFailed;
    }
    return Status::Ok();
  }

  Result<std::uint64_t> size() override {
    if (getpid() != owner_) return kAfterFork;
    struct stat st;
    if (::fstat(fd_, &st) != 0) return kSizeFailed;
    return static_cast<std::uint64_t>(st.st_size);
  }

  Status truncate(std::uint64_t size) override {
    if (getpid() != owner_) return kAfterFork;
    if (read_only_) return kReadOnly;
    if (!fits_off_t(size)) return kTooLarge;
    while (::ftruncate(fd_, static_cast<off_t>(size)) != 0) {
      if (errno != EINTR) return kTruncateFailed;
    }
    return Status::Ok();
  }

  Status lock_exclusive() override {
    if (getpid() != owner_) return kAfterFork;
    std::lock_guard<std::mutex> guard(lock_mutex_);
    if (locked_) return Status::Ok();
    struct flock range = lock_range(F_WRLCK);
    while (::fcntl(fd_, kSetLock, &range) != 0) {
      if (errno == EINTR) continue;
      return errno == EAGAIN || errno == EACCES ? kLocked : kLockFailed;
    }
    locked_ = true;
    return Status::Ok();
  }

  void unlock() noexcept override {
    if (getpid() != owner_) return;
    std::lock_guard<std::mutex> guard(lock_mutex_);
    if (!locked_) return;
    struct flock range = lock_range(F_UNLCK);
    ::fcntl(fd_, kSetLock, &range);
    locked_ = false;
  }

  Result<FileId> identity() override {
    if (getpid() != owner_) return kAfterFork;
    return id_;
  }

 private:
  static struct flock lock_range(short type) {
    struct flock range {};
    range.l_type = type;
    range.l_whence = SEEK_SET;
    range.l_start = static_cast<off_t>(kPendingByte);
    range.l_len = static_cast<off_t>(2 + kSharedSize);
    range.l_pid = 0;  // required for open file description locks
    return range;
  }

  std::shared_ptr<OsVfs::State> state_;
  int fd_;
  bool read_only_;
  FileId id_;
  pid_t owner_;  // the process that opened it
  std::mutex lock_mutex_;
  bool locked_ = false;
};

}  // namespace

OsVfs::OsVfs() : state_(std::make_shared<State>()) {}
OsVfs::~OsVfs() = default;

Result<std::unique_ptr<File>> OsVfs::open(const std::string& path, OpenOptions options) {
  int flags = (options.read_only ? O_RDONLY : O_RDWR) | O_CLOEXEC;
  if (options.create) flags |= O_CREAT;
  int fd;
  do {
    fd = ::open(path.c_str(), flags, 0644);
  } while (fd < 0 && errno == EINTR);
  if (fd < 0) return errno == ENOENT ? kNotFound : kOpenFailed;
  struct stat st;
  if (::fstat(fd, &st) != 0) {
    ::close(fd);
    return kStatFailed;
  }
  const FileId id = identity_of(st);
  try {
    state_->opened(id);
  } catch (const std::bad_alloc&) {
    ::close(fd);
    throw;
  }
  return std::unique_ptr<File>(new PosixFile(state_, fd, options.read_only, id));
}

Result<bool> OsVfs::exists(const std::string& path) {
  struct stat st;
  if (::stat(path.c_str(), &st) == 0) return true;
  return errno == ENOENT ? Result<bool>(false) : Result<bool>(kStatFailed);
}

Status OsVfs::remove(const std::string& path) {
  struct stat st;
  if (::stat(path.c_str(), &st) != 0) return errno == ENOENT ? kNotFound : kStatFailed;
  if (state_->is_open(identity_of(st))) return kFileOpen;
  if (::unlink(path.c_str()) != 0) return errno == ENOENT ? kNotFound : kRemoveFailed;
  return Status::Ok();
}

Status OsVfs::sync_directory(const std::string& path) {
  const std::string directory = directory_of(path);
  int fd;
  do {
    fd = ::open(directory.c_str(), O_RDONLY | O_CLOEXEC);
  } while (fd < 0 && errno == EINTR);
  if (fd < 0) return errno == ENOENT ? kNotFound : kOpenFailed;
  int result;
  do {
    result = ::fsync(fd);
  } while (result != 0 && errno == EINTR);
  ::close(fd);
  return result == 0 ? Status::Ok() : kSyncFailed;
}

}  // namespace sqlite_mt

#endif  // !_WIN32
