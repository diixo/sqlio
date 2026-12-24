// sqlio C++ facade (FR-API-02, ADR-0010; roadmap M4-10b): header-only
// RAII classes over the C functions of sqlio.h and nothing else, for
// C++17 and newer.
//
// - Connection owns a sqlio_db (opened with extended result codes on),
//   Statement a sqlio_stmt, Transaction a BEGIN ... COMMIT/ROLLBACK.
//   They are movable, not copyable; a moved-from object holds nothing. A
//   Transaction follows its connection's handle, so the Connection object
//   may move; the connection must outlive the Transaction.
// - Failures throw Error, which carries the extended result code and the
//   connection's message; code() is the primary code (SQLIO_BUSY for
//   SQLIO_BUSY_SNAPSHOT). The try_* functions return the code instead
//   and never throw, for retry loops. Destructors never throw.
// - A Connection may go before its Statements (it closes with the last of
//   them, sqlio_close_v2). The C API's rules hold: one thread at a time
//   per connection, its statements included; text and blob views stay
//   valid until the statement's next step, reset or destruction.
//
// Plain BEGIN transactions run concurrently with other connections' and
// may fail at COMMIT with SQLIO_BUSY_SNAPSHOT (then they are rolled
// back): run them again. TransactionMode::kImmediate and kExclusive take
// the exclusive-writer token and never conflict.
//
// bind() takes any integer type as an INTEGER (unsigned values above
// INT64_MAX throw SQLIO_TOOBIG), bool as 0 or 1, floating types as
// REAL, nullptr as NULL and strings as TEXT; character types do not bind
// (bind a string). On MSVC the macro NULL is 0, an INTEGER: use nullptr.

#ifndef SQLIO_SQLIO_HPP
#define SQLIO_SQLIO_HPP

#include "sqlio/config.h"
#include "sqlio/sqlio.h"

#include <algorithm>
#include <chrono>
#include <climits>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>

namespace sqlio {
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
[[noreturn]] inline void throw_error(sqlio_db* db, int rc) {
  const char* message = db != nullptr && sqlio_extended_errcode(db) == rc ? sqlio_errmsg(db) : nullptr;
  throw Error(rc, message != nullptr ? message : sqlio_errstr(rc));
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

// Every statement of `sql`, each stepped to its end: SQLIO_OK or the
// first error's code (the statements before it ran).
inline int try_exec(sqlio_db* db, std::string_view sql) noexcept {
  while (!sql.empty()) {
    if (sql.size() > static_cast<std::size_t>(INT_MAX)) return SQLIO_TOOBIG;
    sqlio_stmt* stmt = nullptr;
    const char* tail = nullptr;
    int rc = sqlio_prepare_v2(db, sql.data(), static_cast<int>(sql.size()), &stmt, &tail);
    if (rc != SQLIO_OK) return rc;
    if (stmt == nullptr) break;
    while ((rc = sqlio_step(stmt)) == SQLIO_ROW) {
    }
    sqlio_finalize(stmt);
    if (rc != SQLIO_DONE) return rc;
    sql.remove_prefix(static_cast<std::size_t>(tail - sql.data()));
  }
  return SQLIO_OK;
}

inline int checked_length(std::size_t size) {
  if (size > static_cast<std::size_t>(INT_MAX)) throw Error(SQLIO_TOOBIG, sqlio_errstr(SQLIO_TOOBIG));
  return static_cast<int>(size);
}

}  // namespace detail

class Statement {
 public:
  Statement() noexcept = default;
  ~Statement() { sqlio_finalize(stmt_); }
  Statement(Statement&& other) noexcept
      : db_(std::exchange(other.db_, nullptr)), stmt_(std::exchange(other.stmt_, nullptr)) {}
  Statement& operator=(Statement&& other) noexcept {
    if (this != &other) {
      sqlio_finalize(stmt_);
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
  sqlio_stmt* handle() const noexcept { return stmt_; }

  // Parameters, from 1. Text and blobs are copied.
  Statement& bind(int index, std::nullptr_t) { return check(sqlio_bind_null(stmt_, index)); }
  Statement& bind(int index, bool value) { return check(sqlio_bind_int64(stmt_, index, value ? 1 : 0)); }
  template <typename T, typename std::enable_if<std::is_integral<T>::value && !std::is_same<T, bool>::value &&
                                                    !detail::is_character<T>::value,
                                                int>::type = 0>
  Statement& bind(int index, T value) {
    if constexpr (std::is_unsigned<T>::value) {
      if (static_cast<unsigned long long>(value) > static_cast<unsigned long long>(INT64_MAX)) {
        throw Error(SQLIO_TOOBIG, "integer too big for a 64-bit signed INTEGER");
      }
    }
    return check(sqlio_bind_int64(stmt_, index, static_cast<std::int64_t>(value)));
  }
  template <typename T, typename std::enable_if<std::is_floating_point<T>::value, int>::type = 0>
  Statement& bind(int index, T value) {
    return check(sqlio_bind_double(stmt_, index, static_cast<double>(value)));
  }
  // Character types would otherwise bind as their code: bind a string.
  template <typename T, typename std::enable_if<detail::is_character<T>::value, int>::type = 0>
  Statement& bind(int index, T value) = delete;
  Statement& bind(int index, std::string_view text) {
    // An empty view may hold no pointer; it is still '' (a null pointer
    // would bind NULL).
    return check(sqlio_bind_text(stmt_, index, text.data() != nullptr ? text.data() : "",
                                     detail::checked_length(text.size()), SQLIO_TRANSIENT));
  }
  Statement& bind(int index, const char* text) {
    return text == nullptr ? bind(index, nullptr) : bind(index, std::string_view(text));
  }
  Statement& bind(int index, const std::string& text) { return bind(index, std::string_view(text)); }
  Statement& bind_blob(int index, const void* data, std::size_t size) {
    if (data == nullptr && size != 0) throw Error(SQLIO_MISUSE, "a nonempty blob needs a buffer");
    // A null pointer would bind NULL; an empty blob is still a blob.
    static const unsigned char kEmpty = 0;
    return check(sqlio_bind_blob(stmt_, index, data != nullptr ? data : &kEmpty, detail::checked_length(size),
                                     SQLIO_TRANSIENT));
  }
  Statement& clear_bindings() noexcept {
    sqlio_clear_bindings(stmt_);
    return *this;
  }
  int parameter_count() const noexcept { return sqlio_bind_parameter_count(stmt_); }
  // A parameter's name (":a", "?3"), or null; its number from its name, 0 if none.
  const char* parameter_name(int index) const noexcept { return sqlio_bind_parameter_name(stmt_, index); }
  int parameter_index(const char* name) const noexcept { return sqlio_bind_parameter_index(stmt_, name); }

  // True with a row, false once done.
  bool step() {
    if (stmt_ == nullptr) throw Error(SQLIO_MISUSE, "no statement");
    const int rc = sqlio_step(stmt_);
    if (rc == SQLIO_ROW) return true;
    if (rc == SQLIO_DONE) return false;
    detail::throw_error(db_, rc);
  }
  // SQLIO_ROW, SQLIO_DONE or the error's extended code.
  int try_step() noexcept { return stmt_ == nullptr ? SQLIO_MISUSE : sqlio_step(stmt_); }
  // Back to the start; the bindings stay. The last step's error, if any,
  // was thrown or returned by that step already.
  Statement& reset() noexcept {
    sqlio_reset(stmt_);
    return *this;
  }

  int column_count() const noexcept { return sqlio_column_count(stmt_); }
  const char* column_name(int column) const noexcept { return sqlio_column_name(stmt_, column); }
  int column_type(int column) const noexcept { return sqlio_column_type(stmt_, column); }
  bool column_is_null(int column) const noexcept { return column_type(column) == SQLIO_NULL; }
  std::int64_t column_int64(int column) const noexcept { return sqlio_column_int64(stmt_, column); }
  double column_double(int column) const noexcept { return sqlio_column_double(stmt_, column); }
  // Empty for NULL.
  std::string_view column_text(int column) const noexcept {
    const auto* text = reinterpret_cast<const char*>(sqlio_column_text(stmt_, column));
    if (text == nullptr) return std::string_view();
    return std::string_view(text, static_cast<std::size_t>(sqlio_column_bytes(stmt_, column)));
  }
  std::string_view column_blob(int column) const noexcept {
    const void* blob = sqlio_column_blob(stmt_, column);
    if (blob == nullptr) return std::string_view();
    return std::string_view(static_cast<const char*>(blob),
                            static_cast<std::size_t>(sqlio_column_bytes(stmt_, column)));
  }

  bool readonly() const noexcept { return sqlio_stmt_readonly(stmt_) != 0; }

 private:
  friend class Connection;
  Statement(sqlio_db* db, sqlio_stmt* stmt) noexcept : db_(db), stmt_(stmt) {}

  Statement& check(int rc) {
    if (rc != SQLIO_OK) detail::throw_error(db_, rc);
    return *this;
  }

  sqlio_db* db_ = nullptr;
  sqlio_stmt* stmt_ = nullptr;
};

class Connection {
 public:
  // sqlio_open_v2's flags; extended result codes are always on.
  explicit Connection(const std::string& filename,
                      int flags = SQLIO_OPEN_READWRITE | SQLIO_OPEN_CREATE) {
    const int rc = sqlio_open_v2(filename.c_str(), &db_, flags | SQLIO_OPEN_EXRESCODE, nullptr);
    if (rc != SQLIO_OK) {
      // Even copying the error message can throw before this object exists.
      const std::unique_ptr<sqlio_db, decltype(&sqlio_close)> failed(db_, &sqlio_close);
      throw Error(db_ != nullptr ? sqlio_extended_errcode(db_) : rc,
                  db_ != nullptr ? sqlio_errmsg(db_) : sqlio_errstr(rc));
    }
  }
  ~Connection() { sqlio_close_v2(db_); }
  Connection(Connection&& other) noexcept : db_(std::exchange(other.db_, nullptr)) {}
  Connection& operator=(Connection&& other) noexcept {
    if (this != &other) {
      sqlio_close_v2(db_);
      db_ = std::exchange(other.db_, nullptr);
    }
    return *this;
  }
  Connection(const Connection&) = delete;
  Connection& operator=(const Connection&) = delete;

  sqlio_db* handle() const noexcept { return db_; }

  // Closes now (sqlio_close): throws SQLIO_BUSY, and stays open,
  // while statements of the connection exist. The destructor instead closes
  // once the last of them goes.
  void close() {
    const int rc = sqlio_close(db_);
    if (rc != SQLIO_OK) detail::throw_error(db_, rc);
    db_ = nullptr;
  }

  // The first statement of `sql`; `*rest` (if given) is the text after it.
  Statement prepare(std::string_view sql, std::string_view* rest = nullptr) {
    if (sql.data() == nullptr) sql = std::string_view("", 0);  // an empty view may hold no pointer
    sqlio_stmt* stmt = nullptr;
    const char* tail = nullptr;
    const int rc = sqlio_prepare_v2(db_, sql.data(), detail::checked_length(sql.size()), &stmt, &tail);
    if (rc != SQLIO_OK) detail::throw_error(db_, rc);
    if (rest != nullptr) *rest = sql.substr(static_cast<std::size_t>(tail - sql.data()));
    return Statement(db_, stmt);
  }

  // Every statement of `sql`, each stepped to its end.
  void exec(std::string_view sql) {
    const int rc = try_exec(sql);
    if (rc != SQLIO_OK) detail::throw_error(db_, rc);
  }
  // SQLIO_OK or the first error's extended code; the statements before
  // it ran.
  int try_exec(std::string_view sql) noexcept { return detail::try_exec(db_, sql); }

  std::int64_t changes() const noexcept { return sqlio_changes64(db_); }
  std::int64_t total_changes() const noexcept { return sqlio_total_changes64(db_); }
  std::int64_t last_insert_rowid() const noexcept { return sqlio_last_insert_rowid(db_); }
  bool autocommit() const noexcept { return sqlio_get_autocommit(db_) != 0; }
  // SQLIO_TXN_NONE, _READ or _WRITE.
  int txn_state() const noexcept { return sqlio_txn_state(db_, nullptr); }
  bool readonly() const noexcept { return sqlio_db_readonly(db_, nullptr) == 1; }

  void busy_timeout(std::chrono::milliseconds timeout) {
    const auto ms = std::clamp<std::chrono::milliseconds::rep>(timeout.count(), 0, INT_MAX);
    const int rc = sqlio_busy_timeout(db_, static_cast<int>(ms));
    if (rc != SQLIO_OK) detail::throw_error(db_, rc);
  }
  // The limit's old value; a negative new value changes nothing.
  int limit(int id, int new_value = -1) noexcept { return sqlio_limit(db_, id, new_value); }
  void interrupt() noexcept { sqlio_interrupt(db_); }
  bool is_interrupted() const noexcept { return sqlio_is_interrupted(db_) != 0; }

 private:
  sqlio_db* db_ = nullptr;
};

enum class TransactionMode { kDeferred, kImmediate, kExclusive };

// Prepare ROLLBACK before BEGIN so that reducing a limit later cannot
// prevent rollback during stack unwinding. If preparation fails the
// transaction never starts. Commit with commit(). The prepared ROLLBACK is
// held until the transaction ends through this object (commit, rollback or
// destruction), so sqlio_close (not _v2) on the connection fails with BUSY
// meanwhile. It holds the
// connection's handle, so the Connection object may move; the connection
// must outlive it. If the transaction ends other than through this object
// (a COMMIT run directly, a rollback by the engine) and the caller begins
// another before this object goes, the destructor rolls that one back:
// end transactions through their Transaction.
class Transaction {
 public:
  explicit Transaction(Connection& connection, TransactionMode mode = TransactionMode::kDeferred)
      : db_(connection.handle()), rollback_(connection.prepare("ROLLBACK")) {
    connection.exec(mode == TransactionMode::kImmediate   ? "BEGIN IMMEDIATE"
                    : mode == TransactionMode::kExclusive ? "BEGIN EXCLUSIVE"
                                                          : "BEGIN");
  }
  ~Transaction() {
    if (rollback_ && sqlio_get_autocommit(db_) == 0) rollback_.try_step();
  }
  Transaction(Transaction&& other) noexcept
      : db_(std::exchange(other.db_, nullptr)), rollback_(std::move(other.rollback_)) {}
  Transaction& operator=(Transaction&&) = delete;
  Transaction(const Transaction&) = delete;
  Transaction& operator=(const Transaction&) = delete;

  void commit() {
    if (!rollback_) throw Error(SQLIO_MISUSE, "the transaction has ended");
    const int rc = try_commit();
    if (rc != SQLIO_OK) detail::throw_error(db_, rc);
  }
  // SQLIO_OK or the extended code; SQLIO_MISUSE once it has ended.
  // After SQLIO_BUSY_SNAPSHOT the transaction was rolled back; after
  // SQLIO_BUSY (a timeout waiting for an exclusive transaction) it is
  // still open and COMMIT may run again.
  int try_commit() noexcept {
    if (!rollback_) return SQLIO_MISUSE;
    const int rc = detail::try_exec(db_, "COMMIT");
    if (sqlio_get_autocommit(db_) != 0) rollback_ = Statement();
    return rc;
  }
  // Nothing to do if it has ended, also when the engine rolled it back.
  void rollback() {
    if (rollback_ && sqlio_get_autocommit(db_) == 0) rollback_.step();
    rollback_ = Statement();
  }

 private:
  sqlio_db* db_;
  Statement rollback_;  // empty after the transaction ends or moves
};

}  // namespace cxx
}  // namespace sqlio

#endif  // SQLIO_SQLIO_HPP
