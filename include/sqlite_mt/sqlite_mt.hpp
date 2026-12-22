// sqlite-mt C++ facade (FR-API-02, ADR-0010; roadmap M4-10b): header-only
// RAII classes over the C functions of sqlite_mt.h and nothing else, for
// C++17 and newer.
//
// - Connection owns a sqlite_mt_db (opened with extended result codes on),
//   Statement a sqlite_mt_stmt, Transaction a BEGIN ... COMMIT/ROLLBACK.
//   They are movable, not copyable; a moved-from object holds nothing. A
//   Transaction follows its connection's handle, so the Connection object
//   may move; the connection must outlive the Transaction.
// - Failures throw Error, which carries the extended result code and the
//   connection's message; code() is the primary code (SQLITE_MT_BUSY for
//   SQLITE_MT_BUSY_SNAPSHOT). The try_* functions return the code instead
//   and never throw, for retry loops. Destructors never throw.
// - A Connection may go before its Statements (it closes with the last of
//   them, sqlite_mt_close_v2). The C API's rules hold: one thread at a time
//   per connection, its statements included; text and blob views stay
//   valid until the statement's next step, reset or destruction.
//
// Plain BEGIN transactions run concurrently with other connections' and
// may fail at COMMIT with SQLITE_MT_BUSY_SNAPSHOT (then they are rolled
// back): run them again. TransactionMode::kImmediate and kExclusive take
// the exclusive-writer token and never conflict.
//
// bind() takes any integer type as an INTEGER (unsigned values above
// INT64_MAX throw SQLITE_MT_TOOBIG), bool as 0 or 1, floating types as
// REAL, nullptr as NULL and strings as TEXT; character types do not bind
// (bind a string). On MSVC the macro NULL is 0, an INTEGER: use nullptr.

#ifndef SQLITE_MT_SQLITE_MT_HPP
#define SQLITE_MT_SQLITE_MT_HPP

#include "sqlite_mt/config.h"
#include "sqlite_mt/sqlite_mt.h"

#include <chrono>
#include <climits>
#include <cstddef>
#include <cstdint>
#include <stdexcept>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>

namespace sqlite_mt {
namespace cxx {

class Error : public std::runtime_error {
 public:
  Error(int extended_code, const std::string& message)
      : std::runtime_error(message), extended_code_(extended_code) {}

  int code() const noexcept { return extended_code_ & 0xff; }
  int extended_code() const noexcept { return extended_code_; }

 private:
  int extended_code_;
};

namespace detail {

// The connection's message when it belongs to `rc` (a call may fail without
// recording its error there, such as MISUSE from a second thread), else the
// generic text.
[[noreturn]] inline void throw_error(sqlite_mt_db* db, int rc) {
  const char* message = db != nullptr && sqlite_mt_extended_errcode(db) == rc ? sqlite_mt_errmsg(db) : nullptr;
  throw Error(rc, message != nullptr ? message : sqlite_mt_errstr(rc));
}

template <typename T>
struct is_character
    : std::integral_constant<bool, std::is_same<T, char>::value || std::is_same<T, wchar_t>::value ||
                                       std::is_same<T, char16_t>::value || std::is_same<T, char32_t>::value
#if defined(__cpp_char8_t)
                                       || std::is_same<T, char8_t>::value
#endif
                                   > {
};

// Every statement of `sql`, each stepped to its end: SQLITE_MT_OK or the
// first error's code (the statements before it ran).
inline int try_exec(sqlite_mt_db* db, std::string_view sql) noexcept {
  while (!sql.empty()) {
    if (sql.size() > static_cast<std::size_t>(INT_MAX)) return SQLITE_MT_TOOBIG;
    sqlite_mt_stmt* stmt = nullptr;
    const char* tail = nullptr;
    int rc = sqlite_mt_prepare_v2(db, sql.data(), static_cast<int>(sql.size()), &stmt, &tail);
    if (rc != SQLITE_MT_OK) return rc;
    if (stmt == nullptr) break;
    while ((rc = sqlite_mt_step(stmt)) == SQLITE_MT_ROW) {
    }
    sqlite_mt_finalize(stmt);
    if (rc != SQLITE_MT_DONE) return rc;
    sql.remove_prefix(static_cast<std::size_t>(tail - sql.data()));
  }
  return SQLITE_MT_OK;
}

inline int checked_length(std::size_t size) {
  if (size > static_cast<std::size_t>(INT_MAX)) throw Error(SQLITE_MT_TOOBIG, sqlite_mt_errstr(SQLITE_MT_TOOBIG));
  return static_cast<int>(size);
}

}  // namespace detail

class Statement {
 public:
  Statement() noexcept = default;
  ~Statement() { sqlite_mt_finalize(stmt_); }
  Statement(Statement&& other) noexcept
      : db_(std::exchange(other.db_, nullptr)), stmt_(std::exchange(other.stmt_, nullptr)) {}
  Statement& operator=(Statement&& other) noexcept {
    if (this != &other) {
      sqlite_mt_finalize(stmt_);
      db_ = std::exchange(other.db_, nullptr);
      stmt_ = std::exchange(other.stmt_, nullptr);
    }
    return *this;
  }
  Statement(const Statement&) = delete;
  Statement& operator=(const Statement&) = delete;

  // False for a text without a statement (spaces, comments, ';') and for a
  // moved-from object.
  explicit operator bool() const noexcept { return stmt_ != nullptr; }
  sqlite_mt_stmt* handle() const noexcept { return stmt_; }

  // Parameters, from 1. Text and blobs are copied.
  Statement& bind(int index, std::nullptr_t) { return check(sqlite_mt_bind_null(stmt_, index)); }
  Statement& bind(int index, bool value) { return check(sqlite_mt_bind_int64(stmt_, index, value ? 1 : 0)); }
  template <typename T, typename std::enable_if<std::is_integral<T>::value && !std::is_same<T, bool>::value &&
                                                    !detail::is_character<T>::value,
                                                int>::type = 0>
  Statement& bind(int index, T value) {
    if constexpr (std::is_unsigned<T>::value) {
      if (static_cast<unsigned long long>(value) > static_cast<unsigned long long>(INT64_MAX)) {
        throw Error(SQLITE_MT_TOOBIG, "integer too big for a 64-bit signed INTEGER");
      }
    }
    return check(sqlite_mt_bind_int64(stmt_, index, static_cast<std::int64_t>(value)));
  }
  template <typename T, typename std::enable_if<std::is_floating_point<T>::value, int>::type = 0>
  Statement& bind(int index, T value) {
    return check(sqlite_mt_bind_double(stmt_, index, static_cast<double>(value)));
  }
  // Character types would otherwise bind as their code: bind a string.
  template <typename T, typename std::enable_if<detail::is_character<T>::value, int>::type = 0>
  Statement& bind(int index, T value) = delete;
  Statement& bind(int index, std::string_view text) {
    // An empty view may hold no pointer; it is still '' (a null pointer
    // would bind NULL).
    return check(sqlite_mt_bind_text(stmt_, index, text.data() != nullptr ? text.data() : "",
                                     detail::checked_length(text.size()), SQLITE_MT_TRANSIENT));
  }
  Statement& bind(int index, const char* text) {
    return text == nullptr ? bind(index, nullptr) : bind(index, std::string_view(text));
  }
  Statement& bind(int index, const std::string& text) { return bind(index, std::string_view(text)); }
  Statement& bind_blob(int index, const void* data, std::size_t size) {
    // A null pointer would bind NULL; an empty blob is still a blob.
    static const unsigned char kEmpty = 0;
    return check(sqlite_mt_bind_blob(stmt_, index, data != nullptr ? data : &kEmpty, detail::checked_length(size),
                                     SQLITE_MT_TRANSIENT));
  }
  Statement& clear_bindings() noexcept {
    sqlite_mt_clear_bindings(stmt_);
    return *this;
  }
  int parameter_count() const noexcept { return sqlite_mt_bind_parameter_count(stmt_); }

  // True with a row, false once done.
  bool step() {
    if (stmt_ == nullptr) throw Error(SQLITE_MT_MISUSE, "no statement");
    const int rc = sqlite_mt_step(stmt_);
    if (rc == SQLITE_MT_ROW) return true;
    if (rc == SQLITE_MT_DONE) return false;
    detail::throw_error(db_, rc);
  }
  // SQLITE_MT_ROW, SQLITE_MT_DONE or the error's extended code.
  int try_step() noexcept { return stmt_ == nullptr ? SQLITE_MT_MISUSE : sqlite_mt_step(stmt_); }
  // Back to the start; the bindings stay. The last step's error, if any,
  // was thrown or returned by that step already.
  Statement& reset() noexcept {
    sqlite_mt_reset(stmt_);
    return *this;
  }

  int column_count() const noexcept { return sqlite_mt_column_count(stmt_); }
  const char* column_name(int column) const noexcept { return sqlite_mt_column_name(stmt_, column); }
  int column_type(int column) const noexcept { return sqlite_mt_column_type(stmt_, column); }
  bool column_is_null(int column) const noexcept { return column_type(column) == SQLITE_MT_NULL; }
  std::int64_t column_int64(int column) const noexcept { return sqlite_mt_column_int64(stmt_, column); }
  double column_double(int column) const noexcept { return sqlite_mt_column_double(stmt_, column); }
  // Empty for NULL.
  std::string_view column_text(int column) const noexcept {
    const auto* text = reinterpret_cast<const char*>(sqlite_mt_column_text(stmt_, column));
    if (text == nullptr) return std::string_view();
    return std::string_view(text, static_cast<std::size_t>(sqlite_mt_column_bytes(stmt_, column)));
  }
  std::string_view column_blob(int column) const noexcept {
    const void* blob = sqlite_mt_column_blob(stmt_, column);
    if (blob == nullptr) return std::string_view();
    return std::string_view(static_cast<const char*>(blob),
                            static_cast<std::size_t>(sqlite_mt_column_bytes(stmt_, column)));
  }

  bool readonly() const noexcept { return sqlite_mt_stmt_readonly(stmt_) != 0; }

 private:
  friend class Connection;
  Statement(sqlite_mt_db* db, sqlite_mt_stmt* stmt) noexcept : db_(db), stmt_(stmt) {}

  Statement& check(int rc) {
    if (rc != SQLITE_MT_OK) detail::throw_error(db_, rc);
    return *this;
  }

  sqlite_mt_db* db_ = nullptr;
  sqlite_mt_stmt* stmt_ = nullptr;
};

class Connection {
 public:
  // sqlite_mt_open_v2's flags; extended result codes are always on.
  explicit Connection(const std::string& filename,
                      int flags = SQLITE_MT_OPEN_READWRITE | SQLITE_MT_OPEN_CREATE) {
    const int rc = sqlite_mt_open_v2(filename.c_str(), &db_, flags | SQLITE_MT_OPEN_EXRESCODE, nullptr);
    if (rc != SQLITE_MT_OK) {
      const Error error(db_ != nullptr ? sqlite_mt_extended_errcode(db_) : rc,
                        db_ != nullptr ? sqlite_mt_errmsg(db_) : sqlite_mt_errstr(rc));
      sqlite_mt_close(db_);
      db_ = nullptr;
      throw error;
    }
  }
  ~Connection() { sqlite_mt_close_v2(db_); }
  Connection(Connection&& other) noexcept : db_(std::exchange(other.db_, nullptr)) {}
  Connection& operator=(Connection&& other) noexcept {
    if (this != &other) {
      sqlite_mt_close_v2(db_);
      db_ = std::exchange(other.db_, nullptr);
    }
    return *this;
  }
  Connection(const Connection&) = delete;
  Connection& operator=(const Connection&) = delete;

  sqlite_mt_db* handle() const noexcept { return db_; }

  // Closes now (sqlite_mt_close): throws SQLITE_MT_BUSY, and stays open,
  // while statements of the connection exist. The destructor instead closes
  // once the last of them goes.
  void close() {
    const int rc = sqlite_mt_close(db_);
    if (rc != SQLITE_MT_OK) detail::throw_error(db_, rc);
    db_ = nullptr;
  }

  // The first statement of `sql`; `*rest` (if given) is the text after it.
  Statement prepare(std::string_view sql, std::string_view* rest = nullptr) {
    if (sql.data() == nullptr) sql = std::string_view("", 0);  // an empty view may hold no pointer
    sqlite_mt_stmt* stmt = nullptr;
    const char* tail = nullptr;
    const int rc = sqlite_mt_prepare_v2(db_, sql.data(), detail::checked_length(sql.size()), &stmt, &tail);
    if (rc != SQLITE_MT_OK) detail::throw_error(db_, rc);
    if (rest != nullptr) *rest = sql.substr(static_cast<std::size_t>(tail - sql.data()));
    return Statement(db_, stmt);
  }

  // Every statement of `sql`, each stepped to its end.
  void exec(std::string_view sql) {
    const int rc = try_exec(sql);
    if (rc != SQLITE_MT_OK) detail::throw_error(db_, rc);
  }
  // SQLITE_MT_OK or the first error's extended code; the statements before
  // it ran.
  int try_exec(std::string_view sql) noexcept { return detail::try_exec(db_, sql); }

  std::int64_t changes() const noexcept { return sqlite_mt_changes64(db_); }
  std::int64_t total_changes() const noexcept { return sqlite_mt_total_changes64(db_); }
  std::int64_t last_insert_rowid() const noexcept { return sqlite_mt_last_insert_rowid(db_); }
  bool autocommit() const noexcept { return sqlite_mt_get_autocommit(db_) != 0; }
  // SQLITE_MT_TXN_NONE, _READ or _WRITE.
  int txn_state() const noexcept { return sqlite_mt_txn_state(db_, nullptr); }
  bool readonly() const noexcept { return sqlite_mt_db_readonly(db_, nullptr) == 1; }

  void busy_timeout(std::chrono::milliseconds timeout) {
    const auto ms = timeout.count();
    const int rc = sqlite_mt_busy_timeout(db_, ms > INT_MAX ? INT_MAX : static_cast<int>(ms));
    if (rc != SQLITE_MT_OK) detail::throw_error(db_, rc);
  }
  // The limit's old value; a negative new value changes nothing.
  int limit(int id, int new_value = -1) noexcept { return sqlite_mt_limit(db_, id, new_value); }
  void interrupt() noexcept { sqlite_mt_interrupt(db_); }
  bool is_interrupted() const noexcept { return sqlite_mt_is_interrupted(db_) != 0; }

 private:
  sqlite_mt_db* db_ = nullptr;
};

enum class TransactionMode { kDeferred, kImmediate, kExclusive };

// BEGIN at construction; COMMIT with commit(); ROLLBACK at destruction if
// it is still open (an exception left the scope, say). It holds the
// connection's handle, so the Connection object may move; the connection
// must outlive it. If the transaction ends other than through this object
// (a COMMIT run directly, a rollback by the engine) and the caller begins
// another before this object goes, the destructor rolls that one back:
// end transactions through their Transaction.
class Transaction {
 public:
  explicit Transaction(Connection& connection, TransactionMode mode = TransactionMode::kDeferred)
      : db_(connection.handle()) {
    connection.exec(mode == TransactionMode::kImmediate   ? "BEGIN IMMEDIATE"
                    : mode == TransactionMode::kExclusive ? "BEGIN EXCLUSIVE"
                                                          : "BEGIN");
    open_ = true;
  }
  ~Transaction() {
    if (open_ && sqlite_mt_get_autocommit(db_) == 0) detail::try_exec(db_, "ROLLBACK");
  }
  Transaction(Transaction&& other) noexcept
      : db_(std::exchange(other.db_, nullptr)), open_(std::exchange(other.open_, false)) {}
  Transaction& operator=(Transaction&&) = delete;
  Transaction(const Transaction&) = delete;
  Transaction& operator=(const Transaction&) = delete;

  void commit() {
    if (!open_) throw Error(SQLITE_MT_MISUSE, "the transaction has ended");
    const int rc = try_commit();
    if (rc != SQLITE_MT_OK) detail::throw_error(db_, rc);
  }
  // SQLITE_MT_OK or the extended code; SQLITE_MT_MISUSE once it has ended.
  // After SQLITE_MT_BUSY_SNAPSHOT the transaction was rolled back; after
  // SQLITE_MT_BUSY (a timeout waiting for an exclusive transaction) it is
  // still open and COMMIT may run again.
  int try_commit() noexcept {
    if (!open_) return SQLITE_MT_MISUSE;
    const int rc = detail::try_exec(db_, "COMMIT");
    open_ = sqlite_mt_get_autocommit(db_) == 0;
    return rc;
  }
  // Nothing to do if it has ended, also when the engine rolled it back.
  void rollback() {
    if (!open_ || sqlite_mt_get_autocommit(db_) != 0) {
      open_ = false;
      return;
    }
    const int rc = detail::try_exec(db_, "ROLLBACK");
    open_ = sqlite_mt_get_autocommit(db_) == 0;
    if (rc != SQLITE_MT_OK) detail::throw_error(db_, rc);
  }

 private:
  sqlite_mt_db* db_;
  bool open_ = false;
};

}  // namespace cxx
}  // namespace sqlite_mt

#endif  // SQLITE_MT_SQLITE_MT_HPP
