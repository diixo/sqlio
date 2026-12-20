#include "storage/wal.h"

#include "format/database_header.h"

#include <random>
#include <vector>

namespace sqlite_mt {
namespace {

constexpr Status kExistingWal(StatusCode::kUnsupported,
                              "a WAL file is already there; replaying it comes with recovery (M3-10)");
constexpr Status kUnknownState(StatusCode::kIoError,
                               "an earlier WAL write or sync failed: reopen the database to recover");
constexpr Status kBadPage(StatusCode::kMisuse, "a WAL commit needs whole pages of the WAL's page size");
constexpr Status kEmptyCommit(StatusCode::kMisuse, "a WAL commit needs at least one page");
constexpr Status kBadCommitSize(StatusCode::kMisuse,
                                "a WAL commit needs a database size covering its pages, and no lock-byte page");
constexpr Status kOutcomeUnknown(StatusCode::kCommitOutcomeUnknown,
                                 "a WAL write or sync failed: the commit may or may not be durable");

}  // namespace

Result<std::unique_ptr<Wal>> Wal::create(Vfs& vfs, const std::string& path, std::uint32_t page_size) {
  Result<std::unique_ptr<File>> file = vfs.open(path, {true, false});
  if (!file.ok()) return file.status();
  const Result<std::uint64_t> size = file.value()->size();
  if (!size.ok()) return size.status();
  if (size.value() != 0) return kExistingWal;
  std::unique_ptr<Wal> wal(new Wal(vfs, path, std::move(file).value()));
  std::random_device random;
  wal->header_.big_endian_checksum = sqlite_format::host_is_big_endian();
  wal->header_.page_size = page_size;
  wal->header_.salt1 = random();
  wal->header_.salt2 = random();
  return wal;
}

Status Wal::fail(const Status&) {
  failed_ = true;
  return kOutcomeUnknown;
}

Status Wal::append_commit(const std::map<PageNumber, PageRef>& pages, PageNumber database_size) {
  if (pages.empty()) return kEmptyCommit;
  for (const auto& page : pages) {
    if (page.first == 0 || !page.second || page.second->size() != header_.page_size) return kBadPage;
  }
  // As SQLite: the last frame carries the size, frames above it are not
  // part of the database, and the lock-byte page is never written.
  const PageNumber lock_page = sqlite_format::lock_byte_page(header_.page_size);
  if (database_size == 0 || pages.rbegin()->first > database_size || pages.count(lock_page) != 0) {
    return kBadCommitSize;
  }
  std::lock_guard<std::mutex> guard(mutex_);
  if (failed_) return kUnknownState;
  const std::size_t frame_size = sqlite_format::kWalFrameHeaderSize + header_.page_size;
  // The whole commit in one buffer (and the WAL header before the first).
  std::vector<std::uint8_t> bytes;
  bytes.reserve(pages.size() * frame_size + sqlite_format::kWalHeaderSize);
  sqlite_format::WalChecksum chain = chain_;
  std::uint64_t offset = sqlite_format::kWalHeaderSize + frames_ * frame_size;
  if (frames_ == 0) {
    const auto header = sqlite_format::encode_wal_header(header_);
    bytes.insert(bytes.end(), header.begin(), header.end());
    chain = sqlite_format::wal_checksum(header_.big_endian_checksum, header.data(), 24);
    offset = 0;
  }
  std::size_t i = 0;
  for (const auto& page : pages) {
    const bool last = ++i == pages.size();
    const auto frame = sqlite_format::encode_frame_header(page.first, last ? database_size : 0, header_,
                                                          page.second->data(), header_.page_size, chain, &chain);
    bytes.insert(bytes.end(), frame.begin(), frame.end());
    bytes.insert(bytes.end(), page.second->begin(), page.second->end());
  }
  const Status written = file_->write_at(offset, ByteView(bytes.data(), bytes.size()));
  if (!written.ok()) return fail(written);
  std::uint64_t frame = frames_;
  for (const auto& page : pages) index_[page.first] = ++frame;
  frames_ = frame;
  chain_ = chain;
  return Status::Ok();
}

Status Wal::sync() {
  std::lock_guard<std::mutex> guard(mutex_);
  if (failed_) return kUnknownState;
  if (durable_frames_ == frames_) return Status::Ok();
  const Status synced = file_->sync();
  if (!synced.ok()) return fail(synced);
  if (!directory_synced_) {
    const Status directory = vfs_.sync_directory(path_);
    if (!directory.ok()) return fail(directory);
    directory_synced_ = true;
  }
  durable_frames_ = frames_;
  return Status::Ok();
}

Result<PageRef> Wal::read(PageNumber number) {
  std::uint64_t frame = 0;
  {
    std::lock_guard<std::mutex> guard(mutex_);
    if (failed_) return kUnknownState;  // what the WAL holds is unknown until recovery
    const auto it = index_.find(number);
    if (it == index_.end()) return PageRef();
    frame = it->second;
  }
  const std::size_t frame_size = sqlite_format::kWalFrameHeaderSize + header_.page_size;
  const std::uint64_t offset =
      sqlite_format::kWalHeaderSize + (frame - 1) * frame_size + sqlite_format::kWalFrameHeaderSize;
  auto bytes = std::make_shared<std::vector<std::uint8_t>>(std::size_t{header_.page_size});
  const Result<std::size_t> got = file_->read_at(offset, bytes->data(), bytes->size());
  if (!got.ok()) return got.status();
  if (got.value() != bytes->size()) return Status(StatusCode::kIoError, "short read in the WAL");
  return PageRef(std::move(bytes));
}

std::uint64_t Wal::frame_count() const {
  std::lock_guard<std::mutex> guard(mutex_);
  return frames_;
}

std::uint64_t Wal::durable_frame_count() const {
  std::lock_guard<std::mutex> guard(mutex_);
  return durable_frames_;
}

bool Wal::failed() const {
  std::lock_guard<std::mutex> guard(mutex_);
  return failed_;
}

}  // namespace sqlite_mt
