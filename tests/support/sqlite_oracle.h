#ifndef SQLITE_MT_TESTS_SUPPORT_SQLITE_ORACLE_H
#define SQLITE_MT_TESTS_SUPPORT_SQLITE_ORACLE_H

// The real SQLite 3 as a test oracle (roadmap M3-3, ADR-0007): tests use it
// to create databases that sqlite-mt must read, and to check databases that
// sqlite-mt wrote. Test code only; the engine never links SQLite.

#include <sqlite3.h>

#include <atomic>
#include <cctype>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace sqlite_mt {
namespace test_support {

// A fresh directory under the system temporary directory, removed with its
// contents when the object goes away.
class TempDir {
 public:
  TempDir() {
    static std::atomic<unsigned> counter{0};
    const auto base = std::filesystem::temp_directory_path();
    for (int attempt = 0; attempt < 1000; ++attempt) {
      path_ = base / ("sqlite_mt_test_" + std::to_string(unique_id()) + "_" +
                      std::to_string(counter.fetch_add(1)));
      if (std::filesystem::create_directory(path_)) return;
    }
    throw std::runtime_error("cannot create a temporary directory");
  }
  TempDir(const TempDir&) = delete;
  TempDir& operator=(const TempDir&) = delete;
  ~TempDir() {
    std::error_code ignored;
    std::filesystem::remove_all(path_, ignored);
  }
  const std::filesystem::path& path() const noexcept { return path_; }
  std::string file(const std::string& name) const { return (path_ / name).string(); }

 private:
  static std::uintptr_t unique_id() {
    static const int anchor = 0;
    return reinterpret_cast<std::uintptr_t>(&anchor) ^
           static_cast<std::uintptr_t>(std::filesystem::file_time_type::clock::now()
                                           .time_since_epoch()
                                           .count());
  }
  std::filesystem::path path_;
};

// One SQLite connection. Errors throw std::runtime_error with SQLite's
// message, so a failing oracle step fails the test with a readable reason.
class OracleDb {
 public:
  explicit OracleDb(const std::string& path) {
    if (sqlite3_open_v2(path.c_str(), &db_, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE, nullptr) !=
        SQLITE_OK) {
      const std::string message = db_ != nullptr ? sqlite3_errmsg(db_) : "out of memory";
      sqlite3_close(db_);
      throw std::runtime_error("sqlite3_open_v2(" + path + "): " + message);
    }
  }
  OracleDb(const OracleDb&) = delete;
  OracleDb& operator=(const OracleDb&) = delete;
  ~OracleDb() { sqlite3_close_v2(db_); }

  void exec(const std::string& sql) {
    char* error = nullptr;
    if (sqlite3_exec(db_, sql.c_str(), nullptr, nullptr, &error) != SQLITE_OK) {
      const std::string message = error != nullptr ? error : sqlite3_errmsg(db_);
      sqlite3_free(error);
      throw std::runtime_error("sqlite3_exec(" + sql + "): " + message);
    }
  }

  // Every row of the result of one statement, as text (NULL becomes
  // "NULL"). `sql` must be exactly one statement (use exec() for several).
  std::vector<std::vector<std::string>> query(const std::string& sql) {
    sqlite3_stmt* raw = nullptr;
    const char* tail = nullptr;
    if (sqlite3_prepare_v2(db_, sql.c_str(), -1, &raw, &tail) != SQLITE_OK) {
      throw std::runtime_error("prepare(" + sql + "): " + sqlite3_errmsg(db_));
    }
    const Statement statement(raw);  // finalized however this function ends
    if (raw == nullptr) throw std::runtime_error("query(" + sql + "): no statement");
    for (const char* rest = tail; rest != nullptr && *rest != '\0'; ++rest) {
      if (std::isspace(static_cast<unsigned char>(*rest)) == 0 && *rest != ';') {
        throw std::runtime_error("query(" + sql + "): more than one statement");
      }
    }
    std::vector<std::vector<std::string>> rows;
    int step;
    while ((step = sqlite3_step(raw)) == SQLITE_ROW) {
      std::vector<std::string> row;
      for (int i = 0; i < sqlite3_column_count(raw); ++i) {
        const unsigned char* text = sqlite3_column_text(raw, i);
        row.emplace_back(text != nullptr ? reinterpret_cast<const char*>(text) : "NULL");
      }
      rows.push_back(std::move(row));
    }
    if (step != SQLITE_DONE) throw std::runtime_error("step(" + sql + "): " + sqlite3_errmsg(db_));
    return rows;
  }

  // "ok", or SQLite's list of problems joined by newlines.
  std::string integrity_check() {
    std::string result;
    for (const auto& row : query("PRAGMA integrity_check")) {
      if (!result.empty()) result += '\n';
      result += row.at(0);
    }
    return result;
  }

 private:
  struct Statement {
    explicit Statement(sqlite3_stmt* s) noexcept : statement(s) {}
    Statement(const Statement&) = delete;
    Statement& operator=(const Statement&) = delete;
    ~Statement() { sqlite3_finalize(statement); }  // harmless on nullptr
    sqlite3_stmt* statement;
  };
  sqlite3* db_ = nullptr;
};

// Overwrites bytes of a file in place (to build corrupt files in tests).
inline void overwrite_file(const std::string& path, std::size_t offset,
                           const std::vector<unsigned char>& bytes) {
  std::fstream file(path, std::ios::binary | std::ios::in | std::ios::out);
  if (!file) throw std::runtime_error("cannot open " + path);
  file.seekp(static_cast<std::streamoff>(offset));
  file.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
  if (!file) throw std::runtime_error("cannot write " + path);
}

// The bytes of a file, for checking headers and pages directly.
inline std::vector<unsigned char> read_file(const std::string& path) {
  std::ifstream in(path, std::ios::binary);
  if (!in) throw std::runtime_error("cannot read " + path);
  return std::vector<unsigned char>(std::istreambuf_iterator<char>(in),
                                    std::istreambuf_iterator<char>());
}

// A big-endian unsigned integer of `size` bytes at `offset`.
inline std::uint64_t read_be(const std::vector<unsigned char>& bytes, std::size_t offset,
                             std::size_t size) {
  if (offset + size > bytes.size()) throw std::runtime_error("read_be out of range");
  std::uint64_t value = 0;
  for (std::size_t i = 0; i < size; ++i) value = (value << 8) | bytes[offset + i];
  return value;
}

}  // namespace test_support
}  // namespace sqlite_mt

#endif  // SQLITE_MT_TESTS_SUPPORT_SQLITE_ORACLE_H
