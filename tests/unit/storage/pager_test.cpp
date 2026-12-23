// The database header and the pager (roadmap M3-6; docs/file_format/spec.md
// §1-3, §7-9; FR-FMT-01, FR-FMT-05, FR-DUR-05), on files created by the
// pinned SQLite and on damaged copies of them.

#include "storage/pager.h"

#include "format/database_header.h"
#include "format/sqlite_codec.h"
#include "support/sqlite_oracle.h"
#include "vfs/memory_vfs.h"
#include "vfs/os_vfs.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <memory>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

namespace sqlite_mt {
namespace {

using namespace sqlite_format;
using test_support::OracleDb;
using test_support::TempDir;

std::unique_ptr<File> open_file(Vfs& vfs, const std::string& path) {
  Result<std::unique_ptr<File>> file = vfs.open(path, {false, true});
  if (!file.ok()) throw std::runtime_error("open " + path + ": " + file.status().to_string());
  return std::move(file).value();
}

std::unique_ptr<Pager> open_pager(File& file, PagerOptions options = PagerOptions()) {
  Result<std::unique_ptr<Pager>> pager = Pager::open(file, options);
  if (!pager.ok()) throw std::runtime_error("Pager::open: " + pager.status().to_string());
  return std::move(pager).value();
}

StatusCode open_code(const std::string& path) {
  OsVfs vfs;
  auto file = open_file(vfs, path);
  return Pager::open(*file).status().code();
}

// A SQLite database with `rows` rows of 100-byte text in one table.
std::string make_database(const TempDir& dir, const std::string& name, std::uint32_t page_size,
                          int rows, const std::string& extra = "") {
  const std::string path = dir.file(name);
  OracleDb db(path);
  db.exec("PRAGMA page_size=" + std::to_string(page_size) + ";" + extra +
          "CREATE TABLE t(a INTEGER PRIMARY KEY, b TEXT);"
          "WITH RECURSIVE n(i) AS (SELECT 1 UNION ALL SELECT i + 1 FROM n WHERE i < " +
          std::to_string(rows) + ") INSERT INTO t SELECT i, printf('%0100d', i) FROM n;");
  return path;
}

// --- Header ------------------------------------------------------------------------

TEST(DatabaseHeaderTest, EncodeAndParseRoundTrip) {
  DatabaseHeader h = new_database_header(8192, 3055000);
  h.freelist_trunk = 7;
  h.freelist_count = 3;
  h.user_version = 42;
  h.application_id = 0x01020304;
  const auto bytes = encode_header(h);
  const Result<DatabaseHeader> parsed = parse_header(bytes.data());
  ASSERT_TRUE(parsed.ok());
  EXPECT_EQ(parsed.value().page_size, 8192u);
  EXPECT_EQ(parsed.value().freelist_trunk, 7u);
  EXPECT_EQ(parsed.value().freelist_count, 3u);
  EXPECT_EQ(parsed.value().user_version, 42u);
  EXPECT_EQ(parsed.value().application_id, 0x01020304u);
  EXPECT_EQ(parsed.value().sqlite_version, 3055000u);
  EXPECT_TRUE(parsed.value().page_count_valid());
  EXPECT_TRUE(classify(parsed.value()).writable);
  // 65536 is stored as 1.
  const auto big = encode_header(new_database_header(65536, 0));
  EXPECT_EQ(big[16], 0);
  EXPECT_EQ(big[17], 1);
  EXPECT_EQ(parse_header(big.data()).value().page_size, 65536u);
}

TEST(DatabaseHeaderTest, RejectsWhatIsNotAReadableSqliteDatabase) {
  const auto code = [](void (*damage)(std::array<std::uint8_t, kHeaderSize>&)) {
    auto bytes = encode_header(new_database_header(4096, 0));
    damage(bytes);
    return parse_header(bytes.data()).status().code();
  };
  EXPECT_EQ(code([](auto& b) { b[0] = 'X'; }), StatusCode::kIncompatibleFormat);
  EXPECT_EQ(code([](auto& b) { b[19] = 3; }), StatusCode::kIncompatibleFormat);  // read version
  EXPECT_EQ(code([](auto& b) { b[16] = 0x03; b[17] = 0xE8; }), StatusCode::kCorrupt);  // 1000
  EXPECT_EQ(code([](auto& b) { b[16] = 0; b[17] = 0; }), StatusCode::kCorrupt);       // 0
  EXPECT_EQ(code([](auto& b) { b[16] = 0x01; b[17] = 0x00; }), StatusCode::kCorrupt);  // 256
  EXPECT_EQ(code([](auto& b) { b[21] = 63; }), StatusCode::kCorrupt);
  EXPECT_EQ(code([](auto& b) { b[23] = 31; }), StatusCode::kCorrupt);
  EXPECT_EQ(code([](auto& b) { b[16] = 0x02; b[17] = 0x00; b[20] = 33; }), StatusCode::kCorrupt);
  EXPECT_EQ(code([](auto& b) { b[47] = 5; }), StatusCode::kIncompatibleFormat);  // schema format 5
}

// SQLite keeps only the low byte of the schema format (found by the
// conformance corpus, M3-15): higher bytes neither refuse the file nor
// change the format; such a file is read-only.
TEST(DatabaseHeaderTest, OnlyTheSchemaFormatsLowByteCounts) {
  auto bytes = encode_header(new_database_header(4096, 0));
  bytes[44] = 0x00; bytes[45] = 0x05; bytes[46] = 0x00; bytes[47] = 0x04;  // 0x00050004
  const Result<DatabaseHeader> h = parse_header(bytes.data());
  ASSERT_TRUE(h.ok()) << h.status().to_string();
  EXPECT_EQ(effective_schema_format(h.value()), 4u);
  EXPECT_FALSE(classify(h.value()).writable);
  bytes[47] = 0x01;
  EXPECT_EQ(effective_schema_format(parse_header(bytes.data()).value()), 1u);
  bytes[47] = 0x00;
  EXPECT_EQ(effective_schema_format(parse_header(bytes.data()).value()), 1u);  // 0 reads as 1
  bytes[47] = 0x05;
  EXPECT_EQ(parse_header(bytes.data()).status().code(), StatusCode::kIncompatibleFormat);
  // SQLite agrees: a table in a file whose field is 0x00050004 reads.
  test_support::TempDir dir;
  const std::string path = dir.file("format.db");
  {
    test_support::OracleDb db(path);
    db.exec("CREATE TABLE t(x); INSERT INTO t VALUES (7)");
  }
  test_support::overwrite_file(path, 44, {0x00, 0x05, 0x00, 0x04});
  test_support::OracleDb db(path);
  EXPECT_EQ(db.query("SELECT x FROM t").at(0).at(0), "7");
}

// SQLite reads only the low two bits of the encoding, 0 meaning UTF-8.
TEST(DatabaseHeaderTest, TextEncodingIsReadAsSqliteReadsIt) {
  auto bytes = encode_header(new_database_header(4096, 0));
  for (const auto& c : {std::make_pair(0, 1u), std::make_pair(4, 1u), std::make_pair(6, 2u),
                        std::make_pair(7, 3u)}) {
    bytes[59] = static_cast<std::uint8_t>(c.first);
    const Result<DatabaseHeader> h = parse_header(bytes.data());
    ASSERT_TRUE(h.ok()) << c.first;
    EXPECT_EQ(h.value().text_encoding, c.second) << c.first;
  }
}

// Spec §8: each of these makes the file read-only, with the feature named.
TEST(DatabaseHeaderTest, ClassifiesUnsupportedFeaturesAsReadOnly) {
  const auto reason = [](void (*change)(DatabaseHeader&)) {
    DatabaseHeader h = new_database_header(4096, 0);
    change(h);
    const Writability w = classify(h);
    return w.writable ? std::string("writable") : w.reason;
  };
  EXPECT_EQ(reason([](DatabaseHeader&) {}), "writable");
  EXPECT_EQ(reason([](DatabaseHeader& h) { h.reserved_bytes = 8; }), "reserved bytes per page");
  EXPECT_EQ(reason([](DatabaseHeader& h) { h.text_encoding = 2; }), "UTF-16 text encoding");
  EXPECT_EQ(reason([](DatabaseHeader& h) { h.text_encoding = 3; }), "UTF-16 text encoding");
  EXPECT_EQ(reason([](DatabaseHeader& h) { h.largest_root_page = 3; }), "auto-vacuum");
  EXPECT_EQ(reason([](DatabaseHeader& h) { h.incremental_vacuum = 1; }), "incremental vacuum");
  EXPECT_EQ(reason([](DatabaseHeader& h) { h.write_version = 3; }),
            "file format write version above 2");
  EXPECT_EQ(reason([](DatabaseHeader& h) { h.schema_format = 1; }), "writable");
}

TEST(DatabaseHeaderTest, LockBytePage) {
  EXPECT_EQ(lock_byte_page(4096), 262145u);
  EXPECT_EQ(lock_byte_page(512), 2097153u);
  EXPECT_EQ(lock_byte_page(65536), 16385u);
}

// --- Pager on SQLite's files ---------------------------------------------------------

// Every page size SQLite supports: the header, the page count and page
// contents agree with the file SQLite wrote.
TEST(PagerTest, ReadsDatabasesOfEveryPageSize) {
  TempDir dir;
  for (std::uint32_t page_size = 512; page_size <= 65536; page_size *= 2) {
    SCOPED_TRACE(page_size);
    const std::string path = make_database(dir, "db" + std::to_string(page_size), page_size, 300);
    const std::vector<unsigned char> bytes = test_support::read_file(path);
    OsVfs vfs;
    auto file = open_file(vfs, path);
    auto pager = open_pager(*file);
    EXPECT_FALSE(pager->is_new());
    EXPECT_TRUE(pager->writable()) << pager->read_only_reason();
    EXPECT_EQ(pager->page_size(), page_size);
    EXPECT_EQ(std::uint64_t{pager->page_count()} * page_size, bytes.size());
    for (PageNumber n : {PageNumber{1}, pager->page_count()}) {
      const Result<PageRef> page = pager->page(n);
      ASSERT_TRUE(page.ok()) << n;
      EXPECT_TRUE(std::equal(page.value()->begin(), page.value()->end(),
                             bytes.begin() + static_cast<std::ptrdiff_t>((n - 1) * page_size)))
          << "page " << n;
    }
    EXPECT_EQ(pager->page(pager->page_count() + 1).status().code(), StatusCode::kCorrupt);
    EXPECT_EQ(pager->page(0).status().code(), StatusCode::kCorrupt);
  }
}

// The freelist is walked and checked against the header and against SQLite.
TEST(PagerTest, ReadsTheFreelist) {
  TempDir dir;
  const std::string path = make_database(dir, "free.db", 1024, 2000);
  int expected = 0;
  {
    OracleDb db(path);
    db.exec("DELETE FROM t WHERE a % 3 <> 0");
    expected = std::stoi(db.query("PRAGMA freelist_count").at(0).at(0));
  }
  ASSERT_GT(expected, 50);  // enough for several trunk entries
  OsVfs vfs;
  auto file = open_file(vfs, path);
  auto pager = open_pager(*file);
  const Result<std::vector<PageNumber>> free = pager->freelist();
  ASSERT_TRUE(free.ok()) << free.status().to_string();
  EXPECT_EQ(free.value().size(), static_cast<std::size_t>(expected));
  EXPECT_EQ(pager->header().freelist_count, static_cast<std::uint32_t>(expected));
  for (const PageNumber n : free.value()) EXPECT_LE(n, pager->page_count());
}

TEST(PagerTest, AnEmptyFileIsANewDatabase) {
  MemoryVfs vfs;
  auto file = std::move(vfs.open("db", {true, false})).value();
  auto pager = open_pager(*file);
  EXPECT_TRUE(pager->is_new());
  EXPECT_TRUE(pager->writable());
  EXPECT_EQ(pager->page_count(), 0u);
  EXPECT_EQ(pager->page_size(), kDefaultPageSize);
  EXPECT_EQ(pager->page(1).status().code(), StatusCode::kCorrupt);
}

// Files SQLite created with features outside the subset open read-only.
TEST(PagerTest, FilesWithUnsupportedFeaturesOpenReadOnly) {
  TempDir dir;
  const auto reason = [&](const std::string& name, const std::string& setup) {
    const std::string path = make_database(dir, name, 4096, 10, setup);
    OsVfs vfs;
    auto file = open_file(vfs, path);
    auto pager = open_pager(*file);
    return pager->writable() ? std::string("writable") : pager->read_only_reason();
  };
  EXPECT_EQ(reason("utf16.db", "PRAGMA encoding='UTF-16le';"), "UTF-16 text encoding");
  EXPECT_EQ(reason("autovacuum.db", "PRAGMA auto_vacuum=FULL;"), "auto-vacuum");
  EXPECT_EQ(reason("incremental.db", "PRAGMA auto_vacuum=INCREMENTAL;"), "auto-vacuum");
  EXPECT_EQ(reason("plain.db", ""), "writable");
}

// Damaged files are rejected and nothing is read past them.
TEST(PagerTest, RejectsDamagedFiles) {
  TempDir dir;
  const std::string base = make_database(dir, "base.db", 4096, 50);
  const std::vector<unsigned char> good = test_support::read_file(base);
  const auto with = [&](const std::string& name, std::size_t offset,
                        std::vector<unsigned char> bytes) {
    const std::string path = dir.file(name);
    std::filesystem::copy_file(base, path, std::filesystem::copy_options::overwrite_existing);
    test_support::overwrite_file(path, offset, bytes);
    return open_code(path);
  };
  EXPECT_EQ(with("magic.db", 0, {'X'}), StatusCode::kIncompatibleFormat);
  EXPECT_EQ(with("pagesize.db", 16, {0x03, 0xE8}), StatusCode::kCorrupt);
  EXPECT_EQ(with("readversion.db", 19, {3}), StatusCode::kIncompatibleFormat);
  EXPECT_EQ(with("page1.db", 100, {0x02}), StatusCode::kCorrupt);  // index page as page 1
  EXPECT_EQ(with("fractions.db", 21, {65}), StatusCode::kCorrupt);
  EXPECT_EQ(with("count.db", 28, {0x7F}), StatusCode::kCorrupt);  // counts more pages than held
  // Shorter than its header.
  const std::string tiny = dir.file("tiny.db");
  {
    std::ofstream out(tiny, std::ios::binary);
    out.write(reinterpret_cast<const char*>(good.data()), 50);
  }
  EXPECT_EQ(open_code(tiny), StatusCode::kCorrupt);
}

// A freelist that loops, leaves the database or miscounts is CORRUPT.
TEST(PagerTest, ADamagedFreelistIsCorrupt) {
  MemoryVfs vfs;
  const auto build = [&](std::uint32_t trunk, std::uint32_t count,
                         const std::vector<std::uint32_t>& trunk_words) {
    DatabaseHeader h = new_database_header(512, 0);
    h.page_count = 4;
    h.freelist_trunk = trunk;
    h.freelist_count = count;
    std::vector<std::uint8_t> image(4 * 512, 0);
    const auto header = encode_header(h);
    std::copy(header.begin(), header.end(), image.begin());
    image[100] = 13;  // page 1: empty table leaf
    for (std::size_t i = 0; i < trunk_words.size(); ++i) {
      put_be(trunk_words[i], 4, image.data() + 512 * (trunk - 1) + 4 * i);
    }
    auto file = std::move(vfs.open("db", {true, false})).value();
    EXPECT_TRUE(file->truncate(0).ok());
    EXPECT_TRUE(file->write_at(0, ByteView(image.data(), image.size())).ok());
    auto pager = open_pager(*file);
    return pager->freelist().status().code();
  };
  EXPECT_EQ(build(2, 2, {0, 1, 3}), StatusCode::kOk);           // trunk 2, leaf 3
  EXPECT_EQ(build(2, 3, {0, 1, 3}), StatusCode::kCorrupt);      // count says 3
  EXPECT_EQ(build(2, 2, {0, 1, 9}), StatusCode::kCorrupt);      // leaf beyond the database
  EXPECT_EQ(build(2, 2, {0, 1, 2}), StatusCode::kCorrupt);      // the trunk again
  EXPECT_EQ(build(2, 2, {2, 0}), StatusCode::kCorrupt);         // trunk points to itself
  EXPECT_EQ(build(2, 2, {0, 200, 3}), StatusCode::kCorrupt);    // too many leaves
}

// The cache keeps at most its budget, serves hits from memory, and pages it
// dropped are read again with the same contents.
TEST(PagerTest, TheCacheIsBounded) {
  TempDir dir;
  const std::string path = make_database(dir, "cache.db", 1024, 500);
  OsVfs vfs;
  auto file = open_file(vfs, path);
  PagerOptions options;
  options.cache_bytes = 4 * 1024;  // four pages
  auto pager = open_pager(*file, options);
  ASSERT_GT(pager->page_count(), 8u);
  const PageRef first = pager->page(2).value();
  for (PageNumber n = 3; n <= 8; ++n) ASSERT_TRUE(pager->page(n).ok());
  EXPECT_LE(pager->cache_stats().cached_pages, 4u);
  EXPECT_EQ(*pager->page(2).value(), *first);  // read again after eviction
  ASSERT_TRUE(pager->page(8).ok());
  const Pager::CacheStats stats = pager->cache_stats();
  EXPECT_GE(stats.hits, 1u);
  EXPECT_EQ(stats.misses, 8u);  // 2..8 once, then 2 again
}

// Eviction takes the least recently used page: a page read again stays.
TEST(PagerTest, TheCacheEvictsTheLeastRecentlyUsedPage) {
  TempDir dir;
  const std::string path = make_database(dir, "lru.db", 1024, 500);
  OsVfs vfs;
  auto file = open_file(vfs, path);
  PagerOptions options;
  options.cache_bytes = 3 * 1024;  // three pages
  auto pager = open_pager(*file, options);
  for (PageNumber n : {2, 3, 4}) ASSERT_TRUE(pager->page(n).ok());  // cache: 2 3 4
  ASSERT_TRUE(pager->page(2).ok());  // hit; 2 is now the most recent
  ASSERT_TRUE(pager->page(5).ok());  // evicts 3, not 2
  const std::size_t misses = pager->cache_stats().misses;
  ASSERT_TRUE(pager->page(2).ok());
  EXPECT_EQ(pager->cache_stats().misses, misses);  // still cached
  ASSERT_TRUE(pager->page(3).ok());
  EXPECT_EQ(pager->cache_stats().misses, misses + 1);  // was evicted
}

// Writes a database image of `bytes` bytes (512-byte pages) whose header
// says `count` pages, valid or not, and opens a pager on it.
Result<std::unique_ptr<Pager>> image_pager(MemoryVfs& vfs, std::unique_ptr<File>& file,
                                           std::size_t bytes, std::uint32_t count, bool valid,
                                           std::uint8_t reserved = 0) {
  DatabaseHeader h = new_database_header(512, 0);
  h.page_count = count;
  h.reserved_bytes = reserved;
  if (!valid) h.version_valid_for = h.change_counter + 1;
  std::vector<std::uint8_t> image(bytes, 0);
  const auto header = encode_header(h);
  std::copy(header.begin(), header.end(), image.begin());
  if (image.size() > 100) image[100] = 13;
  for (std::size_t p = 2; (p - 1) * 512 < image.size(); ++p) {
    image[(p - 1) * 512] = static_cast<std::uint8_t>(p);
  }
  file = std::move(vfs.open("db", {true, false})).value();
  EXPECT_TRUE(file->truncate(0).ok());
  EXPECT_TRUE(file->write_at(0, ByteView(image.data(), image.size())).ok());
  return Pager::open(*file);
}

// SQLite's rules: the header's count when valid (more than the file holds
// is corrupt), otherwise the file size in pages rounded up.
TEST(PagerTest, PageCountFollowsSqlitesRules) {
  MemoryVfs vfs;
  std::unique_ptr<File> file;
  EXPECT_EQ(image_pager(vfs, file, 3 * 512, 2, true).value()->page_count(), 2u);
  EXPECT_EQ(image_pager(vfs, file, 3 * 512, 3, true).value()->page_count(), 3u);
  EXPECT_EQ(image_pager(vfs, file, 3 * 512, 4, true).status().code(), StatusCode::kCorrupt);
  EXPECT_EQ(image_pager(vfs, file, 3 * 512, 7, false).value()->page_count(), 3u);
  EXPECT_EQ(image_pager(vfs, file, 3 * 512, 0, true).value()->page_count(), 3u);  // 0: never valid
  EXPECT_EQ(image_pager(vfs, file, 3 * 512 + 100, 0, true).value()->page_count(), 4u);  // rounded up
  EXPECT_EQ(image_pager(vfs, file, 3 * 512 + 100, 4, true).value()->page_count(), 4u);
  EXPECT_EQ(image_pager(vfs, file, 100, 1, true).status().code(), StatusCode::kCorrupt);  // no page 1
}

// The missing tail of a partial last page reads as zeros.
TEST(PagerTest, APartialLastPageReadsZeroFilled) {
  MemoryVfs vfs;
  std::unique_ptr<File> file;
  auto pager = image_pager(vfs, file, 3 * 512 + 100, 0, false).value();
  const PageRef last = pager->page(4).value();
  ASSERT_EQ(last->size(), 512u);
  EXPECT_EQ((*last)[0], 4);
  EXPECT_TRUE(std::all_of(last->begin() + 100, last->end(), [](std::uint8_t b) { return b == 0; }));
}

// The page holding SQLite's lock bytes is never handed out (spec §11). The
// database must reach 1 GiB for that: a sparse file on the real file system.
TEST(PagerTest, TheLockBytePageIsRefused) {
  TempDir dir;
  const std::string path = dir.file("big.db");
  const std::uint32_t page_size = 65536;
  const PageNumber lock_page = lock_byte_page(page_size);  // 16385
  OsVfs vfs;
  auto file = std::move(vfs.open(path, {true, false})).value();
  DatabaseHeader h = new_database_header(page_size, 0);
  h.page_count = lock_page + 1;
  std::vector<std::uint8_t> page1(page_size, 0);
  const auto header = encode_header(h);
  std::copy(header.begin(), header.end(), page1.begin());
  page1[100] = 13;
  ASSERT_TRUE(file->write_at(0, ByteView(page1.data(), page1.size())).ok());
  if (!file->truncate(std::uint64_t{lock_page + 1} * page_size).ok()) {
    GTEST_SKIP() << "cannot make a 1 GiB file here";
  }
  auto pager = open_pager(*file);
  EXPECT_EQ(pager->page(lock_page).status().code(), StatusCode::kCorrupt);
  EXPECT_TRUE(pager->page(lock_page - 1).ok());
  EXPECT_TRUE(pager->page(lock_page + 1).ok());
}

// A trunk may hold at most usable/4 - 2 leaves; one more is CORRUPT. With 32
// reserved bytes on 512-byte pages that is 118, and 119 still fit the page,
// so this checks the limit itself, not a read past the page.
TEST(PagerTest, ATrunkWithTooManyLeavesIsCorrupt) {
  for (const std::uint32_t leaves : {118u, 119u}) {
    SCOPED_TRACE(leaves);
    const std::uint32_t pages = leaves + 2;  // page 1, the trunk, the leaves
    DatabaseHeader h = new_database_header(512, 0);
    h.reserved_bytes = 32;
    h.page_count = pages;
    h.freelist_trunk = 2;
    h.freelist_count = leaves + 1;
    std::vector<std::uint8_t> image(std::size_t{pages} * 512, 0);
    const auto header = encode_header(h);
    std::copy(header.begin(), header.end(), image.begin());
    image[100] = 13;
    put_be(0, 4, image.data() + 512);
    put_be(leaves, 4, image.data() + 512 + 4);
    for (std::uint32_t i = 0; i < leaves; ++i) put_be(3 + i, 4, image.data() + 512 + 8 + 4 * i);
    MemoryVfs vfs;
    auto file = std::move(vfs.open("db", {true, false})).value();
    ASSERT_TRUE(file->write_at(0, ByteView(image.data(), image.size())).ok());
    auto pager = open_pager(*file);
    EXPECT_EQ(pager->freelist().status().code(), leaves == 118 ? StatusCode::kOk : StatusCode::kCorrupt);
  }
}

// Several threads read through one small cache; every page they get has the
// file's bytes (TSan checks the locking in CI).
TEST(PagerTest, ConcurrentReadersGetCorrectPages) {
  TempDir dir;
  const std::string path = make_database(dir, "concurrent.db", 1024, 800);
  const std::vector<unsigned char> bytes = test_support::read_file(path);
  OsVfs vfs;
  auto file = open_file(vfs, path);
  PagerOptions options;
  options.cache_bytes = 3 * 1024;
  auto pager = open_pager(*file, options);
  const PageNumber pages = pager->page_count();
  std::atomic<int> errors{0};
  std::vector<std::thread> threads;
  for (int t = 0; t < 4; ++t) {
    threads.emplace_back([&, t] {
      unsigned state = static_cast<unsigned>(t) * 2654435761u + 1u;
      for (int i = 0; i < 2000; ++i) {
        state = state * 1103515245u + 12345u;
        const PageNumber n = 1 + (state >> 8) % pages;
        const Result<PageRef> page = pager->page(n);
        if (!page.ok() || !std::equal(page.value()->begin(), page.value()->end(),
                                      bytes.begin() + static_cast<std::ptrdiff_t>((n - 1) * 1024))) {
          ++errors;
        }
      }
    });
  }
  for (std::thread& thread : threads) thread.join();
  EXPECT_EQ(errors.load(), 0);
  EXPECT_LE(pager->cache_stats().cached_pages, 3u);
}

// A cache of at least 64 pages of the largest size is split into shards,
// each with its own lock and LRU list (M4.5-5): readers on several threads
// get the file's bytes, every read is counted once, and the cache keeps
// within its budget while pages spread over the shards (more cached than
// one shard may hold).
TEST(PagerTest, AShardedCacheStaysBoundedAndCorrectUnderThreads) {
  TempDir dir;
  const std::string path = make_database(dir, "sharded.db", 512, 36000);
  const std::vector<unsigned char> bytes = test_support::read_file(path);
  OsVfs vfs;
  auto file = open_file(vfs, path);
  PagerOptions options;
  options.cache_bytes = 64 * 65536;  // the smallest sharded cache: 8,192 pages of 512 bytes, 16 shards of 512
  auto pager = open_pager(*file, options);
  const PageNumber pages = pager->page_count();
  ASSERT_GT(pages, 8192u + 512u) << "more pages than the cache holds";
  constexpr int kReads = 20000;
  std::atomic<int> errors{0};
  std::vector<std::thread> threads;
  for (int t = 0; t < 4; ++t) {
    threads.emplace_back([&, t] {
      unsigned state = static_cast<unsigned>(t) * 2654435761u + 7u;
      for (int i = 0; i < kReads; ++i) {
        state = state * 1103515245u + 12345u;
        const PageNumber n = 1 + (state >> 4) % pages;
        const Result<PageRef> page = pager->page(n);
        if (!page.ok() || !std::equal(page.value()->begin(), page.value()->end(),
                                      bytes.begin() + static_cast<std::ptrdiff_t>((n - 1) * 512))) {
          ++errors;
        }
      }
    });
  }
  for (std::thread& thread : threads) thread.join();
  EXPECT_EQ(errors.load(), 0);
  const Pager::CacheStats stats = pager->cache_stats();
  EXPECT_EQ(stats.hits + stats.misses, 4u * kReads);
  EXPECT_LE(stats.cached_pages, 8192u);
  EXPECT_GT(stats.cached_pages, 512u) << "spread over the shards";
  EXPECT_EQ(stats.shards, 16u);
  PagerOptions small;
  small.cache_bytes = 64 * 65536 - 1;  // below 64 pages of the largest size: one shard, an exact LRU
  EXPECT_EQ(open_pager(*file, small)->cache_stats().shards, 1u);
}

// I/O failures reach the caller.
TEST(PagerTest, ReadFailuresAreReported) {
  MemoryVfs vfs;
  auto file = std::move(vfs.open("db", {true, false})).value();
  const auto header = encode_header(new_database_header(512, 0));
  std::vector<std::uint8_t> image(1024, 0);
  std::copy(header.begin(), header.end(), image.begin());
  image[100] = 13;
  put_be(2, 4, image.data() + 28);
  ASSERT_TRUE(file->write_at(0, ByteView(image.data(), image.size())).ok());
  vfs.fail_operation(VfsOp::kRead, 1, Status(StatusCode::kIoError, "read failed (injected)"));
  EXPECT_EQ(Pager::open(*file).status().code(), StatusCode::kIoError);
  auto pager = open_pager(*file);
  vfs.fail_operation(VfsOp::kRead, 1, Status(StatusCode::kIoError, "read failed (injected)"));
  EXPECT_EQ(pager->page(2).status().code(), StatusCode::kIoError);
  EXPECT_TRUE(pager->page(2).ok());  // not cached as failed
}

}  // namespace
}  // namespace sqlite_mt
