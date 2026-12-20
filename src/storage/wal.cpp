#include "storage/wal.h"

#include "format/database_header.h"
#include "format/sqlite_codec.h"

#include <algorithm>
#include <random>
#include <vector>

namespace sqlite_mt {
namespace {

constexpr Status kWalVersion(StatusCode::kIncompatibleFormat, "WAL format version not supported");
constexpr Status kWalPageSize(StatusCode::kCorrupt, "the WAL's page size differs from the database's");
constexpr Status kReadOnlyWal(StatusCode::kMisuse, "the WAL was opened read-only");
constexpr Status kUnknownState(StatusCode::kIoError,
                               "an earlier WAL write or sync failed: reopen the database to recover");
constexpr Status kBadPage(StatusCode::kMisuse, "a WAL commit needs whole pages of the WAL's page size");
constexpr Status kEmptyCommit(StatusCode::kMisuse, "a WAL commit needs at least one page");
constexpr Status kBadCommitSize(StatusCode::kMisuse,
                                "a WAL commit needs a database size covering its pages, and no lock-byte page");
constexpr Status kOutcomeUnknown(StatusCode::kCommitOutcomeUnknown,
                                 "a WAL write or sync failed: the commit may or may not be durable");

}  // namespace

Result<std::unique_ptr<Wal>> Wal::open(Vfs& vfs, const std::string& path, std::uint32_t page_size,
                                       bool read_only) {
  if (read_only) {
    const Result<bool> exists = vfs.exists(path);
    if (!exists.ok()) return exists.status();
    if (!exists.value()) return std::unique_ptr<Wal>();  // nothing to replay
  }
  Result<std::unique_ptr<File>> file = vfs.open(path, {!read_only, read_only});
  if (!file.ok()) return file.status();
  std::unique_ptr<Wal> wal(new Wal(vfs, path, std::move(file).value()));
  wal->read_only_ = read_only;
  const Status recovered = wal->recover(page_size);
  if (!recovered.ok()) return recovered;
  return wal;
}

void Wal::start_new(std::uint32_t page_size) {
  std::random_device random;
  header_ = sqlite_format::WalHeader();
  header_.big_endian_checksum = sqlite_format::host_is_big_endian();
  header_.page_size = page_size;
  header_.salt1 = random();
  header_.salt2 = random();
  frames_ = 0;
  durable_frames_ = 0;
  database_size_ = 0;
  chain_ = sqlite_format::WalChecksum();
  index_.clear();
}

// SQLite's walIndexRecover: a WAL of 32 bytes or less, or with a wrong
// magic, page size or header checksum, counts as empty; a valid header with
// another format version is an error; otherwise the WAL holds the frames
// up to the last commit frame of the valid prefix (salts equal to the
// header's, page number not 0, checksum chain unbroken).
Status Wal::recover(std::uint32_t page_size) {
  start_new(page_size);
  const Result<std::uint64_t> size = file_->size();
  if (!size.ok()) return size.status();
  if (size.value() <= sqlite_format::kWalHeaderSize) return Status::Ok();
  std::uint8_t header_bytes[sqlite_format::kWalHeaderSize];
  const Result<std::size_t> got = file_->read_at(0, header_bytes, sizeof header_bytes);
  if (!got.ok()) return got.status();
  if (got.value() != sizeof header_bytes) return Status::Ok();
  bool checksum_ok = false;
  const sqlite_format::WalHeader header = sqlite_format::decode_wal_header(header_bytes, &checksum_ok);
  const std::uint32_t found_size = header.page_size;
  const bool size_ok = found_size >= 512 && found_size <= 65536 && (found_size & (found_size - 1)) == 0;
  if (!checksum_ok || !size_ok) return Status::Ok();  // counts as empty
  if (header.version != sqlite_format::kWalVersion) return kWalVersion;

  // Frames are read with the WAL's own page size; a WAL of another page
  // size than the database's is CORRUPT only if it holds a commit (without
  // one, SQLite simply starts it again).
  const std::size_t frame_size = sqlite_format::kWalFrameHeaderSize + found_size;
  const std::uint64_t frames_in_file = (size.value() - sqlite_format::kWalHeaderSize) / frame_size;
  std::vector<std::uint8_t> frame(frame_size);
  sqlite_format::WalChecksum chain = header.checksum;
  std::map<PageNumber, std::uint64_t> pending;  // frames since the last commit
  std::map<PageNumber, std::uint64_t> committed;
  std::uint64_t last_commit = 0;
  sqlite_format::WalChecksum chain_at_commit = chain;
  PageNumber size_at_commit = 0;
  for (std::uint64_t i = 1; i <= frames_in_file; ++i) {
    const Result<std::size_t> read =
        file_->read_at(sqlite_format::kWalHeaderSize + (i - 1) * frame_size, frame.data(), frame_size);
    if (!read.ok()) return read.status();
    if (read.value() != frame_size) break;
    const std::uint32_t number = static_cast<std::uint32_t>(sqlite_format::get_be(frame.data(), 4));
    const std::uint32_t commit = static_cast<std::uint32_t>(sqlite_format::get_be(frame.data() + 4, 4));
    if (number == 0 || sqlite_format::get_be(frame.data() + 8, 4) != header.salt1 ||
        sqlite_format::get_be(frame.data() + 12, 4) != header.salt2) {
      break;
    }
    sqlite_format::WalChecksum next;
    const auto expected = sqlite_format::encode_frame_header(
        number, commit, header, frame.data() + sqlite_format::kWalFrameHeaderSize, found_size, chain, &next);
    if (!std::equal(expected.begin() + 16, expected.end(), frame.begin() + 16)) break;
    chain = next;
    pending[number] = i;
    if (commit != 0) {
      for (const auto& entry : pending) committed[entry.first] = entry.second;
      pending.clear();
      last_commit = i;
      chain_at_commit = chain;
      size_at_commit = commit;
    }
  }
  if (last_commit == 0) return Status::Ok();  // a valid header without a commit: start again
  if (found_size != page_size) return kWalPageSize;
  header_ = header;
  frames_ = last_commit;
  durable_frames_ = last_commit;  // read back from the file, as SQLite counts it
  database_size_ = size_at_commit;
  chain_ = chain_at_commit;
  index_ = std::move(committed);
  return Status::Ok();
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
  if (read_only_) return kReadOnlyWal;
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
  database_size_ = database_size;
  return Status::Ok();
}

Status Wal::sync() {
  std::lock_guard<std::mutex> guard(mutex_);
  if (read_only_) return kReadOnlyWal;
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

PageNumber Wal::database_size() const {
  std::lock_guard<std::mutex> guard(mutex_);
  return database_size_;
}

bool Wal::failed() const {
  std::lock_guard<std::mutex> guard(mutex_);
  return failed_;
}

}  // namespace sqlite_mt
