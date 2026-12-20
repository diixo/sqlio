#ifndef SQLITE_MT_TESTS_SUPPORT_STORAGE_TEST_UTIL_H
#define SQLITE_MT_TESTS_SUPPORT_STORAGE_TEST_UTIL_H

// Helpers for storage tests: opening through open_storage, writing and
// counting rows of t(a INTEGER PRIMARY KEY, b TEXT), and handing MemoryVfs
// files to SQLite.

#include "format/sqlite_codec.h"
#include "storage/btree.h"
#include "storage/btree_write.h"
#include "storage/schema.h"
#include "storage/storage.h"
#include "support/sqlite_oracle.h"
#include "vfs/memory_vfs.h"

#include <cstdint>
#include <fstream>
#include <memory>
#include <stdexcept>
#include <string>
#include <vector>

namespace sqlite_mt {
namespace test_support {

inline void require_ok(const Status& status, const char* what) {
  if (!status.ok()) throw std::runtime_error(std::string(what) + ": " + status.to_string());
}

inline StorageOptions created_options(std::uint32_t page_size = 1024, std::uint64_t autocheckpoint = 0) {
  StorageOptions o;
  o.create = true;
  o.new_page_size = page_size;
  o.pager.autocheckpoint_frames = autocheckpoint;
  return o;
}

inline Storage open_or_throw(Vfs& vfs, const std::string& path, StorageOptions options = StorageOptions()) {
  Result<Storage> storage = open_storage(vfs, path, options);
  if (!storage.ok()) throw std::runtime_error("open_storage: " + storage.status().to_string());
  return std::move(storage).value();
}

// Rows [first, last] of t, created if missing; b is `size` bytes long.
inline void write_rows(Storage& s, std::int64_t first, std::int64_t last, std::size_t size = 60) {
  Result<TableDefinition> t = table_definition(*s.pager, "t");
  if (t.status().code() == StatusCode::kNotFound) {
    require_ok(btree::create_table_in_schema(*s.pager, "t", "CREATE TABLE t(a INTEGER PRIMARY KEY, b TEXT)")
                   .status(),
               "create");
    t = table_definition(*s.pager, "t");
  }
  if (!t.ok()) throw std::runtime_error("table: " + t.status().to_string());
  for (std::int64_t i = first; i <= last; ++i) {
    std::string text = std::to_string(i) + ":";
    text.resize(size, static_cast<char>('a' + i % 26));
    require_ok(btree::write_row(*s.pager, t.value(), i, {sqlite_format::Value::null(), sqlite_format::Value::of_text(text)}),
               "row");
  }
}

// sqlite-mt's count of t's rows (-1 without t).
inline long long rows_of(Storage& s) {
  Result<TableDefinition> t = table_definition(*s.pager, "t");
  if (!t.ok()) return -1;
  long long rows = 0;
  require_ok(btree::scan_table(*s.pager, t.value().root,
                               [&](std::int64_t, const std::string&) {
                                 ++rows;
                                 return Status::Ok();
                               }),
             "scan");
  return rows;
}

// SQLite's count of t's rows (-1 without t), after checking integrity.
inline long long sqlite_rows_checked(const std::string& path) {
  OracleDb db(path);
  const std::string integrity = db.integrity_check();
  if (integrity != "ok") throw std::runtime_error("integrity: " + integrity);
  if (db.query("SELECT count(*) FROM sqlite_schema WHERE name = 't'").at(0).at(0) != "1") return -1;
  return std::stoll(db.query("SELECT count(*) FROM t").at(0).at(0));
}

// The bytes of a MemoryVfs file (empty if missing).
inline std::vector<std::uint8_t> memory_file(MemoryVfs& vfs, const std::string& path) {
  if (!vfs.exists(path).value()) return {};
  std::unique_ptr<File> f = vfs.open(path, {false, true}).value();
  std::vector<std::uint8_t> bytes(static_cast<std::size_t>(f->size().value()));
  if (!bytes.empty()) require_ok(f->read_at(0, bytes.data(), bytes.size()).status(), "read");
  return bytes;
}

// Copies /db/test.db and its -wal out of `vfs` to `to` on disk, for SQLite.
inline void copy_out(MemoryVfs& vfs, const std::string& to) {
  for (const char* suffix : {"", "-wal"}) {
    const std::string from = std::string("/db/test.db") + suffix;
    if (!vfs.exists(from).value()) continue;
    const std::vector<std::uint8_t> bytes = memory_file(vfs, from);
    std::ofstream out(to + suffix, std::ios::binary);
    out.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
  }
}

}  // namespace test_support
}  // namespace sqlite_mt

#endif  // SQLITE_MT_TESTS_SUPPORT_STORAGE_TEST_UTIL_H
