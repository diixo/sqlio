#include "storage/pager.h"

#include "core/test_points.h"
#include "format/sqlite_codec.h"
#include "storage/wal.h"

#include <algorithm>
#include <utility>

namespace sqlite_mt {
namespace {

constexpr Status kShortHeader(StatusCode::kCorrupt, "database file shorter than its header");
constexpr Status kBadFirstPage(StatusCode::kCorrupt, "page 1 is not a table b-tree page");
constexpr Status kPageOutOfRange(StatusCode::kCorrupt, "page number outside the database");
constexpr Status kLockBytePage(StatusCode::kCorrupt, "reference to the lock-byte page");
constexpr Status kFreelistLoop(StatusCode::kCorrupt, "freelist repeats a page");
constexpr Status kFreelistTrunk(StatusCode::kCorrupt, "freelist trunk has too many leaves");
constexpr Status kFreelistCount(StatusCode::kCorrupt, "freelist length differs from the header");
constexpr Status kShortRead(StatusCode::kIoError, "short read inside the file");
constexpr Status kCountBeyondFile(StatusCode::kCorrupt,
                                  "database header counts more pages than the file holds");
constexpr Status kReadOnlyFile(StatusCode::kUnsupported, "database is read-only for sqlite-mt");
constexpr Status kNotNew(StatusCode::kMisuse, "initialize() needs a new, empty database");
constexpr Status kFull(StatusCode::kFull, "database has the maximum number of pages");
constexpr Status kBadRelease(StatusCode::kMisuse, "releasing a page outside the database");
constexpr Status kNoWal(StatusCode::kMisuse, "no WAL in use");
constexpr Status kPendingChanges(StatusCode::kMisuse, "a checkpoint needs every change committed first");
constexpr Status kWalFailed(StatusCode::kIoError,
                            "an earlier WAL write or sync failed: reopen the database to recover");
constexpr Status kWalNeedsPageOne(StatusCode::kMisuse,
                                  "a WAL needs a database file that holds page 1, with nothing pending");
constexpr Status kWalPageSize(StatusCode::kMisuse, "the WAL's page size differs from the database's");
constexpr Status kWalPageOneSize(StatusCode::kCorrupt, "page 1 in the WAL gives another page size");

}  // namespace

Result<std::unique_ptr<Pager>> Pager::open(File& file, PagerOptions options) {
  std::unique_ptr<Pager> pager(new Pager(file, options));
  const Result<std::uint64_t> size = file.size();
  if (!size.ok()) return size.status();
  pager->file_size_ = size.value();
  if (pager->file_size_ == 0) {  // a new database: nothing written yet
    pager->is_new_ = true;
    pager->set_header(sqlite_format::new_database_header(sqlite_format::kDefaultPageSize, 0));
    pager->header_.page_count = 0;
    pager->writability_ = pager->writability_for(pager->header_);
    return pager;
  }
  if (pager->file_size_ < sqlite_format::kHeaderSize) return kShortHeader;

  std::uint8_t first[sqlite_format::kHeaderSize + 1];
  const Result<std::size_t> got = file.read_at(0, first, sizeof first);
  if (!got.ok()) return got.status();
  if (got.value() < sqlite_format::kHeaderSize) return kShortHeader;
  const Result<sqlite_format::DatabaseHeader> header = sqlite_format::parse_header(first);
  if (!header.ok()) return header.status();
  pager->set_header(header.value());
  const std::uint32_t page_size = pager->header_.page_size;

  // SQLite's rules (pagerPagecount, lockBtree): the file holds its size in
  // pages rounded up (a partial last page reads zero-filled); the header's
  // count is used when valid, and a valid count beyond the file is corrupt.
  const PageNumber in_file = static_cast<PageNumber>(std::min<std::uint64_t>(
      (pager->file_size_ + page_size - 1) / page_size, 0xFFFFFFFFu));
  pager->pages_in_file_ = in_file;
  if (pager->header_.page_count_valid()) {
    if (pager->header_.page_count > in_file) {
      if (!options.wal_follows) return kCountBeyondFile;
      pager->count_check_deferred_ = true;  // the WAL may hold those pages
    }
    pager->page_count_ = pager->header_.page_count;
  } else {
    pager->page_count_ = in_file;
  }
  // Page 1 must hold the schema table's root: a table b-tree page (a file of
  // exactly the header has a zero byte there, as SQLite reads it).
  const std::uint8_t type = got.value() > sqlite_format::kHeaderSize ? first[sqlite_format::kHeaderSize] : 0;
  if (type != 13 && type != 5) return kBadFirstPage;
  pager->writability_ = pager->writability_for(pager->header_);
  return pager;
}

Pager::Pager(File& file, PagerOptions options) : file_(file), options_(options) {
  // Enough pages for shards to stay useful at any page size (64 KiB at most).
  shard_count_ = options_.cache_bytes >= 64 * std::size_t{65536} ? kMaxShards : 1;
}

std::size_t Pager::shard_capacity() const noexcept {
  return std::max<std::size_t>(1, options_.cache_bytes / page_size() / shard_count_);
}

void Pager::drop_cached(PageNumber number) noexcept {
  SQLITE_MT_TEST_POINT("storage.pager.drop_cached.before");
  Shard& shard = shard_of(number);
  std::lock_guard<std::mutex> guard(shard.mutex);
  const auto it = shard.cache.find(number);
  if (it == shard.cache.end()) return;
  shard.lru.erase(it->second.position);
  shard.cache.erase(it);
}

void Pager::drop_all_cached() noexcept {
  for (std::size_t i = 0; i < shard_count_; ++i) {
    std::lock_guard<std::mutex> guard(shards_[i].mutex);
    shards_[i].cache.clear();
    shards_[i].lru.clear();
  }
}

bool PagerOptions::default_trust_written_pages() noexcept {
#ifdef NDEBUG
  return true;
#else
  return false;
#endif
}

Result<PageRef> Pager::page(PageNumber number) { return page(number, nullptr); }

void Pager::mark_checked(PageNumber number, const PageRef& bytes) {
  if (has_dirty_.load(std::memory_order_acquire)) {
    std::lock_guard<std::mutex> guard(mutex_);
    const auto dirty = dirty_.find(number);
    if (dirty != dirty_.end()) {
      if (dirty->second == bytes) checked_dirty_.insert(number);
      return;
    }
  }
  Shard& shard = shard_of(number);
  std::lock_guard<std::mutex> guard(shard.mutex);
  const auto it = shard.cache.find(number);
  if (it != shard.cache.end() && it->second.bytes == bytes) it->second.checked = true;
}

void Pager::keep_checked(PageNumber number) {
  if (!options_.trust_written_pages) return;
  std::lock_guard<std::mutex> guard(mutex_);
  if (dirty_.count(number) != 0) checked_dirty_.insert(number);
}

Result<PageRef> Pager::page(PageNumber number, bool* checked) {
  if (checked != nullptr) *checked = false;
  Wal* wal = wal_.load(std::memory_order_acquire);
  // After a failed WAL write or sync nothing read is trustworthy until the
  // database is reopened and recovered.
  if (wal != nullptr && wal->failed()) return kWalFailed;
  if (number == 0 || number > page_count_) return kPageOutOfRange;
  if (number == sqlite_format::lock_byte_page(page_size())) return kLockBytePage;
  if (has_dirty_.load(std::memory_order_acquire)) {
    std::lock_guard<std::mutex> guard(mutex_);
    const auto dirty = dirty_.find(number);
    if (dirty != dirty_.end()) {
      if (checked != nullptr && checked_dirty_.count(number) != 0) {
        *checked = true;
        dirty_checked_hits_.fetch_add(1, std::memory_order_relaxed);
      }
      return PageRef(dirty->second);
    }
  }
  Shard& shard = shard_of(number);
  std::uint64_t epoch = 0;
  {
    std::lock_guard<std::mutex> guard(shard.mutex);
    const auto it = shard.cache.find(number);
    if (it != shard.cache.end()) {
      ++shard.hits;
      shard.lru.splice(shard.lru.begin(), shard.lru, it->second.position);
      if (checked != nullptr && it->second.checked) {
        *checked = true;
        ++shard.checked_hits;
      }
      return it->second.bytes;
    }
    ++shard.misses;
    // Before the read: a commit, discard or WAL switch moves the epoch on
    // before it drops the pages it changed, so bytes read before that are
    // either not cached (the epoch moved) or dropped (cached before it).
    epoch = epoch_.load(std::memory_order_acquire);
    wal = wal_.load(std::memory_order_acquire);  // after the epoch: a WAL switched to since moved it
  }

  // Read without a lock. The bytes may be older than the page now is; they
  // are then not cached (the caller gets them: a reader of the page's table
  // holds its latch, so for it they are current).
  PageRef page;
  if (wal != nullptr) {  // committed to the WAL: newer than the file
    Result<PageRef> from_wal = wal->read(number);
    if (!from_wal.ok()) return from_wal.status();
    page = std::move(from_wal).value();
  }
  if (!page) {
    Result<PageRef> from_file = read_from_file(number);
    if (!from_file.ok()) return from_file.status();
    page = std::move(from_file).value();
  }
  SQLITE_MT_TEST_POINT("storage.pager.page.before_cache");

  std::lock_guard<std::mutex> guard(shard.mutex);
  if (epoch_.load(std::memory_order_acquire) != epoch) return page;  // possibly stale: not cached
  const auto it = shard.cache.find(number);
  if (it != shard.cache.end()) return it->second.bytes;  // another thread read it meanwhile
  shard.lru.push_front(number);
  shard.cache.emplace(number, Entry{page, shard.lru.begin()});
  const std::size_t capacity = shard_capacity();
  while (shard.cache.size() > capacity) {
    shard.cache.erase(shard.lru.back());
    shard.lru.pop_back();
  }
  return page;
}

Result<PageRef> Pager::read_from_file(PageNumber number) {
  // The part of a partial last page beyond the end of the file reads as
  // zeros (SQLite's behaviour).
  auto bytes = std::make_shared<std::vector<std::uint8_t>>(std::size_t{page_size()}, std::uint8_t{0});
  const std::uint64_t offset = std::uint64_t{number - 1} * page_size();
  std::uint64_t file_size = 0;
  {
    std::lock_guard<std::mutex> guard(mutex_);
    file_size = file_size_;
  }
  if (offset < file_size) {
    const Result<std::size_t> got = file_.read_at(offset, bytes->data(), bytes->size());
    if (!got.ok()) return got.status();
    const std::uint64_t expected = std::min<std::uint64_t>(page_size(), file_size - offset);
    if (got.value() < expected) return kShortRead;
  }
  return PageRef(std::move(bytes));
}

Result<std::vector<PageNumber>> Pager::freelist() {
  std::vector<PageNumber> pages;
  // One bit per page: memory bounded by the database size (page_count_ is
  // never more than the file holds).
  std::vector<bool> seen(std::size_t{page_count_} + 1, false);
  const auto add = [&](PageNumber number) -> Status {
    if (number == 0 || number > page_count_) return kPageOutOfRange;
    if (number == sqlite_format::lock_byte_page(page_size())) return kLockBytePage;
    if (seen[number]) return kFreelistLoop;
    seen[number] = true;
    pages.push_back(number);
    return Status::Ok();
  };
  const std::uint32_t max_leaves = usable_size() / 4 - 2;
  for (PageNumber trunk = header_.freelist_trunk; trunk != 0;) {
    if (pages.size() > header_.freelist_count) return kFreelistCount;  // bound the walk
    const Status added = add(trunk);
    if (!added.ok()) return added;
    const Result<PageRef> bytes = page(trunk);
    if (!bytes.ok()) return bytes.status();
    const std::uint8_t* p = bytes.value()->data();
    const PageNumber next = static_cast<PageNumber>(sqlite_format::get_be(p, 4));
    const std::uint32_t leaves = static_cast<std::uint32_t>(sqlite_format::get_be(p + 4, 4));
    if (leaves > max_leaves) return kFreelistTrunk;
    for (std::uint32_t i = 0; i < leaves; ++i) {
      const Status leaf = add(static_cast<PageNumber>(sqlite_format::get_be(p + 8 + 4 * i, 4)));
      if (!leaf.ok()) return leaf;
    }
    trunk = next;
  }
  if (pages.size() != header_.freelist_count) return kFreelistCount;
  return pages;
}

Pager::CacheStats Pager::cache_stats() const {
  CacheStats stats;
  for (std::size_t i = 0; i < shard_count_; ++i) {
    std::lock_guard<std::mutex> guard(shards_[i].mutex);
    stats.hits += shards_[i].hits;
    stats.misses += shards_[i].misses;
    stats.checked_hits += shards_[i].checked_hits;
    stats.cached_pages += shards_[i].cache.size();
  }
  stats.checked_hits += dirty_checked_hits_.load(std::memory_order_relaxed);
  stats.shards = shard_count_;
  return stats;
}

void Pager::set_header(const sqlite_format::DatabaseHeader& header) noexcept {
  // The usable size does not change while pages stay cached: a cached page
  // marked checked (mark_checked) was checked against it. Reserved bytes
  // make a file read-only, and use_wal() clears the cache.
  header_ = header;
  page_size_.store(header.page_size, std::memory_order_release);
  usable_size_.store(header.usable_size(), std::memory_order_release);
}

// --- Writing -------------------------------------------------------------------

void Pager::save_state_if_clean() {
  if (!dirty_.empty()) return;
  saved_header_ = header_;
  saved_page_count_ = page_count_;
  saved_is_new_ = is_new_;
}

Status Pager::initialize(std::uint32_t page_size) {
  if (options_.read_only) return kReadOnlyFile;
  if (!is_new_) return kNotNew;
  if (page_size < sqlite_format::kMinPageSize || page_size > sqlite_format::kMaxPageSize ||
      (page_size & (page_size - 1)) != 0) {
    return Status(StatusCode::kMisuse, "page size must be a power of two in 512..65536");
  }
  std::lock_guard<std::mutex> guard(mutex_);
  save_state_if_clean();
  set_header(sqlite_format::new_database_header(page_size, kWriterVersion));
  writability_ = writability_for(header_);
  auto page1 = std::make_shared<std::vector<std::uint8_t>>(std::size_t{page_size}, std::uint8_t{0});
  (*page1)[sqlite_format::kHeaderSize] = 13;  // empty table leaf: sqlite_schema
  sqlite_format::put_be(page_size == 65536 ? 0 : page_size, 2,
                        page1->data() + sqlite_format::kHeaderSize + 5);  // content start
  dirty_[1] = page1;
  has_dirty_.store(true, std::memory_order_release);
  page_count_ = 1;
  is_new_ = false;
  return Status::Ok();
}

Result<std::vector<std::uint8_t>*> Pager::modify(PageNumber number) {
  if (!writability_.writable) return kReadOnlyFile;
  {
    std::lock_guard<std::mutex> guard(mutex_);
    const auto it = dirty_.find(number);
    if (it != dirty_.end()) {
      checked_dirty_.erase(number);  // the caller may change it now
      return it->second.get();
    }
  }
  const Result<PageRef> current = page(number);
  if (!current.ok()) return current.status();
  std::lock_guard<std::mutex> guard(mutex_);
  save_state_if_clean();
  auto copy = std::make_shared<std::vector<std::uint8_t>>(*current.value());
  std::vector<std::uint8_t>* bytes = copy.get();
  dirty_[number] = std::move(copy);
  has_dirty_.store(true, std::memory_order_release);
  return bytes;
}

Result<PageNumber> Pager::allocate() {
  if (!writability_.writable) return kReadOnlyFile;
  PageNumber number = 0;
  if (header_.freelist_trunk != 0) {
    const PageNumber trunk = header_.freelist_trunk;
    const Result<std::vector<std::uint8_t>*> trunk_page = modify(trunk);
    if (!trunk_page.ok()) return trunk_page.status();
    std::uint8_t* p = trunk_page.value()->data();
    const std::uint32_t leaves = static_cast<std::uint32_t>(sqlite_format::get_be(p + 4, 4));
    if (leaves > usable_size() / 4 - 2) return kFreelistTrunk;
    if (leaves > 0) {  // take the last leaf
      number = static_cast<PageNumber>(sqlite_format::get_be(p + 8 + 4 * (leaves - 1), 4));
      sqlite_format::put_be(leaves - 1, 4, p + 4);
    } else {  // the trunk itself; its successor becomes the first trunk
      number = trunk;
      header_.freelist_trunk = static_cast<PageNumber>(sqlite_format::get_be(p, 4));
    }
    if (number == 0 || number > page_count_) return kPageOutOfRange;
    if (header_.freelist_count == 0) return kFreelistCount;
    --header_.freelist_count;
  } else {
    std::lock_guard<std::mutex> guard(mutex_);
    save_state_if_clean();
    if (page_count_ >= 0xFFFFFFFEu) return kFull;
    number = ++page_count_;
    if (number == sqlite_format::lock_byte_page(page_size())) number = ++page_count_;
    dirty_[number] =
        std::make_shared<std::vector<std::uint8_t>>(std::size_t{page_size()}, std::uint8_t{0});
    has_dirty_.store(true, std::memory_order_release);
    return number;
  }
  const Result<std::vector<std::uint8_t>*> bytes = modify(number);
  if (!bytes.ok()) return bytes.status();
  std::fill(bytes.value()->begin(), bytes.value()->end(), std::uint8_t{0});
  return number;
}

Status Pager::release(PageNumber number) {
  if (!writability_.writable) return kReadOnlyFile;
  if (number < 2 || number > page_count_ || number == sqlite_format::lock_byte_page(page_size())) {
    return kBadRelease;
  }
  // As SQLite's freePage2: a leaf of the first trunk while it holds fewer
  // than usable/4 - 8 leaves, else the page becomes the new first trunk.
  if (header_.freelist_trunk != 0) {
    const Result<std::vector<std::uint8_t>*> trunk = modify(header_.freelist_trunk);
    if (!trunk.ok()) return trunk.status();
    std::uint8_t* p = trunk.value()->data();
    const std::uint32_t leaves = static_cast<std::uint32_t>(sqlite_format::get_be(p + 4, 4));
    if (leaves < usable_size() / 4 - 8) {
      sqlite_format::put_be(number, 4, p + 8 + 4 * leaves);
      sqlite_format::put_be(leaves + 1, 4, p + 4);
      ++header_.freelist_count;
      return Status::Ok();
    }
  }
  const Result<std::vector<std::uint8_t>*> page_bytes = modify(number);
  if (!page_bytes.ok()) return page_bytes.status();
  std::fill(page_bytes.value()->begin(), page_bytes.value()->end(), std::uint8_t{0});
  sqlite_format::put_be(header_.freelist_trunk, 4, page_bytes.value()->data());  // next trunk
  header_.freelist_trunk = number;
  ++header_.freelist_count;
  return Status::Ok();
}

Result<sqlite_format::DatabaseHeader*> Pager::modify_header() {
  const Result<std::vector<std::uint8_t>*> page1 = modify(1);  // saves the state first
  if (!page1.ok()) return page1.status();
  return &header_;
}

bool Pager::has_changes() const {
  std::lock_guard<std::mutex> guard(mutex_);
  return !dirty_.empty();
}

Status Pager::flush() {
  if (wal_.load() != nullptr) {
    const Status written = write_commit();
    if (!written.ok()) return written;
    const Status synced = sync();
    if (!synced.ok()) return synced;
    // The commit is durable; as SQLite's wal_autocheckpoint, a checkpoint
    // that fails does not undo it (the WAL stays complete and is tried
    // again after the next commit).
    if (options_.autocheckpoint_frames > 0 &&
        wal_.load()->frame_count() - wal_.load()->checkpointed_frame_count() >= options_.autocheckpoint_frames) {
      (void)checkpoint(CheckpointMode::kPassive);
    }
    return Status::Ok();
  }
  if (!writability_.writable) return kReadOnlyFile;
  if (!has_changes()) return Status::Ok();
  // The header goes into page 1 with this transaction's counters.
  sqlite_format::DatabaseHeader written = header_;
  written.change_counter = header_.change_counter + 1;
  written.version_valid_for = written.change_counter;
  written.page_count = page_count_;
  written.sqlite_version = kWriterVersion;
  const Result<std::vector<std::uint8_t>*> page1 = modify(1);
  if (!page1.ok()) return page1.status();
  const auto header_bytes = sqlite_format::encode_header(written);
  std::copy(header_bytes.begin(), header_bytes.end(), page1.value()->begin());

  std::map<PageNumber, std::shared_ptr<std::vector<std::uint8_t>>> pages;
  {
    std::lock_guard<std::mutex> guard(mutex_);
    pages = dirty_;
  }
  for (const auto& entry : pages) {
    const std::uint64_t offset = std::uint64_t{entry.first - 1} * page_size();
    const Status written_page = file_.write_at(offset, ByteView(entry.second->data(), entry.second->size()));
    if (!written_page.ok()) return written_page;
  }
  const Status synced = file_.sync();
  if (!synced.ok()) return synced;

  std::lock_guard<std::mutex> guard(mutex_);
  set_header(written);
  file_size_ = std::max<std::uint64_t>(file_size_, std::uint64_t{page_count_} * page_size());
  ++epoch_;  // first: pages read before this are not cached (see page())
  for (auto& entry : dirty_) drop_cached(entry.first);  // the written pages become the cached ones
  SQLITE_MT_TEST_POINT("storage.pager.commit.dropped");
  dirty_.clear();
  checked_dirty_.clear();
  has_dirty_.store(false, std::memory_order_release);
  return Status::Ok();
}

void Pager::discard() noexcept {
  std::lock_guard<std::mutex> guard(mutex_);
  if (dirty_.empty()) return;
  set_header(saved_header_);
  page_count_ = saved_page_count_;
  is_new_ = saved_is_new_;
  dirty_.clear();
  checked_dirty_.clear();
  has_dirty_.store(false, std::memory_order_release);
  ++epoch_;  // pages read before this are not cached
}

sqlite_format::Writability Pager::writability_for(const sqlite_format::DatabaseHeader& header) const {
  if (options_.read_only) return sqlite_format::Writability{false, "database opened read-only"};
  return sqlite_format::classify(header);
}

// --- Through a WAL ------------------------------------------------------------------

Status Pager::use_wal(Wal& wal) {
  if (is_new_ || has_changes()) return kWalNeedsPageOne;  // a non-new file holds page 1
  if (wal.page_size() != page_size()) return kWalPageSize;
  const PageNumber wal_size = wal.database_size();
  if (wal_size == 0 && count_check_deferred_) {
    return kCountBeyondFile;  // nothing in the WAL holds the pages the header counts
  }
  if (wal_size > 0) {
    // The database as the last commit in the WAL leaves it (SQLite's
    // lockBtree after the WAL is opened): page 1 through the WAL, the
    // header's count if valid (not beyond that size), else that size.
    // Checked before the Pager takes any of it.
    Result<PageRef> page1 = wal.read(1);
    if (!page1.ok()) return page1.status();
    if (!page1.value()) {
      Result<PageRef> from_file = read_from_file(1);
      if (!from_file.ok()) return from_file.status();
      page1 = std::move(from_file);
    }
    const Result<sqlite_format::DatabaseHeader> header = sqlite_format::parse_header(page1.value()->data());
    if (!header.ok()) return header.status();
    if (header.value().page_size != page_size()) return kWalPageOneSize;  // a §9 rejection
    const std::uint8_t type = (*page1.value())[sqlite_format::kHeaderSize];
    if (type != 13 && type != 5) return kBadFirstPage;
    PageNumber count = wal_size;
    if (header.value().page_count_valid()) {
      if (header.value().page_count > wal_size) return kCountBeyondFile;
      count = header.value().page_count;
    }
    std::lock_guard<std::mutex> guard(mutex_);
    page_count_ = count;
    set_header(header.value());
    writability_ = writability_for(header_);
    count_check_deferred_ = false;
  }
  {
    std::lock_guard<std::mutex> guard(mutex_);
    wal_.store(&wal, std::memory_order_release);
    ++epoch_;  // first: pages read before this are not cached (see page())
    drop_all_cached();
  }
  if (!writability_.writable) return Status::Ok();  // read through the WAL only
  if (header_.write_version != 2 || header_.read_version != 2) {
    if (wal_size > 0) {
      // Page 1 is read through the WAL: the next commit carries the new
      // bytes (its header now differs, so page 1 goes in with a new
      // change counter).
      std::lock_guard<std::mutex> guard(mutex_);
      header_.write_version = 2;
      header_.read_version = 2;
      return Status::Ok();
    }
    // As PRAGMA journal_mode=WAL: bytes 18 and 19 become 2 and the change
    // counter moves on (with version-valid-for and the writer version),
    // written in place and synced. Only those header bytes change, so a
    // torn write leaves a readable header (a counter that disagrees with
    // version-valid-for only makes SQLite take the size from the file).
    std::uint8_t bytes[sqlite_format::kHeaderSize];
    const Result<std::size_t> got = file_.read_at(0, bytes, sizeof bytes);
    if (!got.ok()) return got.status();
    if (got.value() != sizeof bytes) return kShortRead;
    const std::uint32_t counter = header_.change_counter + 1;
    bytes[18] = 2;
    bytes[19] = 2;
    sqlite_format::put_be(counter, 4, bytes + 24);
    sqlite_format::put_be(counter, 4, bytes + 92);
    sqlite_format::put_be(kWriterVersion, 4, bytes + 96);
    const Status written = file_.write_at(18, ByteView(bytes + 18, sizeof bytes - 18));
    if (!written.ok()) return written;
    const Status synced = file_.sync();
    if (!synced.ok()) return synced;
    std::lock_guard<std::mutex> guard(mutex_);
    header_.write_version = 2;
    header_.read_version = 2;
    header_.change_counter = counter;
    header_.version_valid_for = counter;
    header_.sqlite_version = kWriterVersion;
    ++epoch_;  // first: page 1 read from the file before the write is not cached
    drop_cached(1);
  }
  return Status::Ok();
}

Status Pager::write_commit() {
  if (wal_.load() == nullptr) return kNoWal;
  if (!writability_.writable) return kReadOnlyFile;
  if (!has_changes()) return Status::Ok();
  // Page 1 goes in if it changed or its header would (page count, freelist,
  // schema cookie, ...); then its change counter moves on, as SQLite's
  // pager_write_changecounter does when page 1 is in a WAL commit.
  sqlite_format::DatabaseHeader written = header_;
  written.page_count = page_count_;
  written.sqlite_version = kWriterVersion;
  bool page1_dirty = false;
  {
    std::lock_guard<std::mutex> guard(mutex_);
    page1_dirty = dirty_.count(1) != 0;
  }
  if (!page1_dirty) {
    const Result<PageRef> current = page(1);
    if (!current.ok()) return current.status();
    sqlite_format::DatabaseHeader same_counter = written;
    same_counter.version_valid_for = same_counter.change_counter;
    const auto bytes = sqlite_format::encode_header(same_counter);
    page1_dirty = !std::equal(bytes.begin(), bytes.end(), current.value()->begin());
  }
  if (page1_dirty) {
    written.change_counter = header_.change_counter + 1;
    written.version_valid_for = written.change_counter;
    const Result<std::vector<std::uint8_t>*> page1 = modify(1);
    if (!page1.ok()) return page1.status();
    const auto bytes = sqlite_format::encode_header(written);
    std::copy(bytes.begin(), bytes.end(), page1.value()->begin());
  }
  std::map<PageNumber, PageRef> pages;
  {
    std::lock_guard<std::mutex> guard(mutex_);
    for (const auto& entry : dirty_) pages.emplace(entry.first, entry.second);
  }
  const Status appended = wal_.load()->append_commit(pages, page_count_);
  if (!appended.ok()) return appended;
  std::lock_guard<std::mutex> guard(mutex_);
  set_header(written);
  ++epoch_;  // first: pages read before this are not cached (see page())
  for (const auto& entry : dirty_) drop_cached(entry.first);  // read back from the WAL from now on
  SQLITE_MT_TEST_POINT("storage.pager.commit.dropped");
  dirty_.clear();
  checked_dirty_.clear();
  has_dirty_.store(false, std::memory_order_release);
  return Status::Ok();
}

Status Pager::sync() {
  if (wal_.load() == nullptr) return kNoWal;
  return wal_.load()->sync();
}

std::uint64_t Pager::wal_uncheckpointed_frames() const {
  if (wal_.load() == nullptr) return 0;
  return wal_.load()->uncheckpointed_frames();
}

Result<CheckpointResult> Pager::checkpoint(CheckpointMode mode) {
  if (wal_.load() == nullptr) return kNoWal;
  if (!writability_.writable) return kReadOnlyFile;
  if (has_changes()) return kPendingChanges;
  {
    // The file grows to the database's size before the WAL lets readers go
    // to it, so a page past the old end is never read as zeros.
    std::lock_guard<std::mutex> guard(mutex_);
    file_size_ = std::max<std::uint64_t>(file_size_, std::uint64_t{page_count_} * page_size());
  }
  const Result<CheckpointResult> result = wal_.load()->checkpoint(file_, mode);
  if (!result.ok()) return result.status();
  std::lock_guard<std::mutex> guard(mutex_);
  file_size_ = std::uint64_t{page_count_} * page_size();
  return result;
}

}  // namespace sqlite_mt
