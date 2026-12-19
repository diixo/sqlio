#include "storage/pager.h"

#include "format/sqlite_codec.h"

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

}  // namespace

Result<std::unique_ptr<Pager>> Pager::open(File& file, PagerOptions options) {
  std::unique_ptr<Pager> pager(new Pager(file, options));
  const Result<std::uint64_t> size = file.size();
  if (!size.ok()) return size.status();
  pager->file_size_ = size.value();
  if (pager->file_size_ == 0) {  // a new database: nothing written yet
    pager->is_new_ = true;
    pager->header_ = sqlite_format::new_database_header(sqlite_format::kDefaultPageSize, 0);
    pager->header_.page_count = 0;
    return pager;
  }
  if (pager->file_size_ < sqlite_format::kHeaderSize) return kShortHeader;

  std::uint8_t first[sqlite_format::kHeaderSize + 1];
  const Result<std::size_t> got = file.read_at(0, first, sizeof first);
  if (!got.ok()) return got.status();
  if (got.value() < sqlite_format::kHeaderSize) return kShortHeader;
  const Result<sqlite_format::DatabaseHeader> header = sqlite_format::parse_header(first);
  if (!header.ok()) return header.status();
  pager->header_ = header.value();
  const std::uint32_t page_size = pager->header_.page_size;

  // SQLite's rules (pagerPagecount, lockBtree): the file holds its size in
  // pages rounded up (a partial last page reads zero-filled); the header's
  // count is used when valid, and a valid count beyond the file is corrupt.
  const PageNumber in_file = static_cast<PageNumber>(std::min<std::uint64_t>(
      (pager->file_size_ + page_size - 1) / page_size, 0xFFFFFFFFu));
  if (pager->header_.page_count_valid()) {
    if (pager->header_.page_count > in_file) return kCountBeyondFile;
    pager->page_count_ = pager->header_.page_count;
  } else {
    pager->page_count_ = in_file;
  }
  // Page 1 must hold the schema table's root: a table b-tree page (a file of
  // exactly the header has a zero byte there, as SQLite reads it).
  const std::uint8_t type = got.value() > sqlite_format::kHeaderSize ? first[sqlite_format::kHeaderSize] : 0;
  if (type != 13 && type != 5) return kBadFirstPage;
  pager->writability_ = sqlite_format::classify(pager->header_);
  return pager;
}

Result<PageRef> Pager::page(PageNumber number) {
  if (number == 0 || number > page_count_) return kPageOutOfRange;
  if (number == sqlite_format::lock_byte_page(page_size())) return kLockBytePage;
  {
    std::lock_guard<std::mutex> guard(mutex_);
    const auto it = cache_.find(number);
    if (it != cache_.end()) {
      ++stats_.hits;
      lru_.splice(lru_.begin(), lru_, it->second.position);
      return it->second.bytes;
    }
    ++stats_.misses;
  }

  // Read outside the lock; the part of a partial last page beyond the end
  // of the file reads as zeros (SQLite's behaviour).
  auto bytes = std::make_shared<std::vector<std::uint8_t>>(std::size_t{page_size()}, std::uint8_t{0});
  const std::uint64_t offset = std::uint64_t{number - 1} * page_size();
  if (offset < file_size_) {
    const Result<std::size_t> got = file_.read_at(offset, bytes->data(), bytes->size());
    if (!got.ok()) return got.status();
    const std::uint64_t expected = std::min<std::uint64_t>(page_size(), file_size_ - offset);
    if (got.value() < expected) return kShortRead;
  }
  PageRef page = std::move(bytes);

  std::lock_guard<std::mutex> guard(mutex_);
  const auto it = cache_.find(number);
  if (it != cache_.end()) return it->second.bytes;  // another thread read it meanwhile
  lru_.push_front(number);
  cache_.emplace(number, Entry{page, lru_.begin()});
  const std::size_t capacity = std::max<std::size_t>(1, options_.cache_bytes / page_size());
  while (cache_.size() > capacity) {
    cache_.erase(lru_.back());
    lru_.pop_back();
  }
  return page;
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
  std::lock_guard<std::mutex> guard(mutex_);
  CacheStats stats = stats_;
  stats.cached_pages = cache_.size();
  return stats;
}

}  // namespace sqlite_mt
