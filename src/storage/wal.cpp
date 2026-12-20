#include "storage/wal.h"

#include "core/test_points.h"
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
constexpr Status kSyncThrew(StatusCode::kIoError, "the WAL sync threw");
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
  sync_done_.notify_all();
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
  try {
    return append_locked(pages, database_size);
  } catch (...) {
    failed_ = true;  // part of the commit may be written: its outcome is unknown
    throw;
  }
}

Status Wal::append_locked(const std::map<PageNumber, PageRef>& pages, PageNumber database_size) {
  if (restart_pending_) {
    // Every frame is in the database file: start again from the beginning,
    // with salts no old frame has (SQLite's walRestartHdr).
    std::random_device random;
    header_.big_endian_checksum = sqlite_format::host_is_big_endian();  // the native order, as SQLite writes it
    header_.checkpoint_sequence += 1;
    header_.salt1 += 1;
    header_.salt2 = random();
    frames_ = 0;
    durable_frames_ = 0;
    checkpointed_ = 0;
    restart_pending_ = false;
    ++restarts_;
  }
  const std::size_t frame_size = sqlite_format::kWalFrameHeaderSize + header_.page_size;
  // The whole commit in one buffer.
  std::vector<std::uint8_t> bytes;
  bytes.reserve(pages.size() * frame_size);
  sqlite_format::WalChecksum chain = chain_;
  const std::uint64_t offset = sqlite_format::kWalHeaderSize + frames_ * frame_size;
  if (frames_ == 0) {
    // A new header goes first, alone, and is synced before any frame is
    // written (SQLite's syncHeader): after a restart the old frames are
    // still there, and a crash that kept the old header with some of them
    // would bring back an old commit over the newer database file.
    const auto header = sqlite_format::encode_wal_header(header_);
    const Status written = file_->write_at(0, ByteView(header.data(), header.size()));
    if (!written.ok()) return fail(written);
    const Status synced = file_->sync();
    if (!synced.ok()) return fail(synced);
    chain = sqlite_format::wal_checksum(header_.big_endian_checksum, header.data(), 24);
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
  // One sync runs at a time (a leader); commits keep appending meanwhile,
  // and a caller whose frames a running sync already covers waits for it
  // and is done (group commit). A failure of the running sync fails its
  // waiters too: none of them is acknowledged on a sync that did not succeed.
  std::unique_lock<std::mutex> lock(mutex_);
  if (read_only_) return kReadOnlyWal;
  const std::uint64_t wanted = frames_;
  const std::uint64_t generation = restarts_;
  for (;;) {
    if (failed_) return kUnknownState;
    // A restart since means a checkpoint synced these frames and copied them.
    if (restarts_ != generation || durable_frames_ >= wanted) return Status::Ok();
    if (!syncing_) break;
    sync_done_.wait(lock);
  }
  syncing_ = true;
  const std::uint64_t target = frames_;  // everything appended so far
  const bool directory = !directory_synced_;
  lock.unlock();
  Status status = Status::Ok();
  try {
    SQLITE_MT_TEST_POINT("storage.wal.sync.leading");
    status = file_->sync();
    if (status.ok() && directory) status = vfs_.sync_directory(path_);
  } catch (...) {
    // Whether anything reached the disk is unknown: as a failed sync. The
    // leader must not leave `syncing_` set, or every later sync would wait.
    status = kSyncThrew;
  }
  lock.lock();
  syncing_ = false;
  sync_done_.notify_all();
  if (!status.ok()) return fail(status);
  if (directory) directory_synced_ = true;
  if (restarts_ == generation && target > durable_frames_) durable_frames_ = target;
  return Status::Ok();
}

Result<PageRef> Wal::read(PageNumber number) {
  for (;;) {
    std::uint64_t frame = 0;
    std::uint64_t generation = 0;
    std::uint32_t page_size = 0;
    {
      std::lock_guard<std::mutex> guard(mutex_);
      if (failed_) return kUnknownState;  // what the WAL holds is unknown until recovery
      const auto it = index_.find(number);
      if (it == index_.end()) return PageRef();
      frame = it->second;
      generation = generation_;
      page_size = header_.page_size;
    }
    // Read outside the lock. A checkpoint may meanwhile have moved every
    // page to the database file (and a restart or TRUNCATE then reused or
    // cut the frame): then the bytes read are not to be trusted, and the
    // lookup starts again.
    const std::size_t frame_size = sqlite_format::kWalFrameHeaderSize + page_size;
    const std::uint64_t offset =
        sqlite_format::kWalHeaderSize + (frame - 1) * frame_size + sqlite_format::kWalFrameHeaderSize;
    auto bytes = std::make_shared<std::vector<std::uint8_t>>(std::size_t{page_size});
    const Result<std::size_t> got = file_->read_at(offset, bytes->data(), bytes->size());
    std::lock_guard<std::mutex> guard(mutex_);
    if (generation_ != generation) continue;
    if (!got.ok()) return got.status();
    if (got.value() != bytes->size()) return Status(StatusCode::kIoError, "short read in the WAL");
    return PageRef(std::move(bytes));
  }
}

std::uint64_t Wal::frame_count() const {
  std::lock_guard<std::mutex> guard(mutex_);
  return frames_;
}

std::uint64_t Wal::durable_frame_count() const {
  std::lock_guard<std::mutex> guard(mutex_);
  return durable_frames_;
}

Result<CheckpointResult> Wal::checkpoint(File& db, CheckpointMode mode) {
  if (read_only_) return kReadOnlyWal;
  const Status synced = sync();  // commits appended but not yet durable
  if (!synced.ok()) return synced;
  std::map<PageNumber, std::uint64_t> frames;
  PageNumber size = 0;
  std::uint64_t total = 0;
  {
    std::lock_guard<std::mutex> guard(mutex_);
    if (failed_) return kUnknownState;
    frames = index_;
    size = database_size_;
    total = frames_;
  }
  // Readers keep reading these frames from the WAL meanwhile: nothing in it
  // changes until the next commit.
  const std::size_t page_size = header_.page_size;
  const std::size_t frame_size = sqlite_format::kWalFrameHeaderSize + page_size;
  std::vector<std::uint8_t> page(page_size);
  for (const auto& entry : frames) {
    if (entry.first > size) continue;  // not part of the database after the last commit
    const std::uint64_t offset =
        sqlite_format::kWalHeaderSize + (entry.second - 1) * frame_size + sqlite_format::kWalFrameHeaderSize;
    const Result<std::size_t> got = file_->read_at(offset, page.data(), page_size);
    if (!got.ok()) return got.status();
    if (got.value() != page_size) return Status(StatusCode::kIoError, "short read in the WAL");
    const Status written = db.write_at(std::uint64_t{entry.first - 1} * page_size, ByteView(page.data(), page_size));
    if (!written.ok()) return written;
  }
  if (size > 0) {
    const Result<std::uint64_t> db_size = db.size();
    if (!db_size.ok()) return db_size.status();
    const std::uint64_t wanted = std::uint64_t{size} * page_size;
    if (db_size.value() > wanted) {
      const Status cut = db.truncate(wanted);
      if (!cut.ok()) return cut;
    }
  }
  const Status db_synced = db.sync();
  if (!db_synced.ok()) return db_synced;
  CheckpointResult result;
  std::lock_guard<std::mutex> guard(mutex_);
  result.log_frames = frames_;
  result.checkpointed_frames = total;
  if (frames_ != total) {
    // A commit ran meanwhile (checkpoints are to be serialized with
    // commits): its pages are not in the file, so the WAL stays as it is.
    checkpointed_ = total;
    return result;
  }
  index_.clear();  // the database file holds every page now
  ++generation_;   // readers holding a frame number look it up again
  checkpointed_ = total;
  restart_pending_ = true;
  if (mode == CheckpointMode::kTruncate) {
    const Status cut = file_->truncate(0);
    if (!cut.ok()) return fail(cut);
    const Status wal_synced = file_->sync();
    if (!wal_synced.ok()) return fail(wal_synced);
    frames_ = 0;
    durable_frames_ = 0;
    checkpointed_ = 0;
    ++restarts_;
    result = CheckpointResult();
  }
  return result;
}

std::uint64_t Wal::checkpointed_frame_count() const {
  std::lock_guard<std::mutex> guard(mutex_);
  return checkpointed_;
}

std::uint64_t Wal::uncheckpointed_frames() const {
  std::lock_guard<std::mutex> guard(mutex_);
  return frames_ > checkpointed_ ? frames_ - checkpointed_ : 0;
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
