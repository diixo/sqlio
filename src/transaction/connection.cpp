#include "transaction/connection.h"

#include <algorithm>
#include <thread>
#include <utility>

namespace sqlite_mt {
namespace {

constexpr Status kInterrupted(StatusCode::kInterrupted, "statement interrupted");
constexpr Status kConcurrentUse(StatusCode::kMisuse,
                                "connection used by two threads at the same time");
constexpr Status kTransactionOpen(StatusCode::kMisuse, "a transaction is already open");
constexpr Status kNoTransaction(StatusCode::kMisuse, "no transaction is open");
constexpr Status kTimedOut(StatusCode::kBusyTimeout,
                           "statement timeout reached while retrying after a conflict");

// now + timeout, saturating instead of overflowing (milliseconds::max()
// means "no timeout"); a negative timeout counts as zero.
std::chrono::steady_clock::time_point deadline_after(std::chrono::milliseconds timeout) {
  using Clock = std::chrono::steady_clock;
  const Clock::time_point now = Clock::now();
  if (timeout <= std::chrono::milliseconds::zero()) return now;
  const auto room = std::chrono::duration_cast<std::chrono::milliseconds>(Clock::time_point::max() - now);
  if (timeout >= room) return Clock::time_point::max();
  return now + std::chrono::duration_cast<Clock::duration>(timeout);
}

}  // namespace

// --- StatementContext ----------------------------------------------------------

Status StatementContext::check_interrupt() const {
  return interrupted_.load(std::memory_order_acquire) ? kInterrupted : Status::Ok();
}

Result<Lookup> StatementContext::get(VersionedTable& table, std::string_view key) {
  const Status interrupted = check_interrupt();
  if (!interrupted.ok()) return interrupted;
  return txn_.get(table, key);
}

Status StatementContext::put(VersionedTable& table, std::string key, std::string value) {
  const Status interrupted = check_interrupt();
  if (!interrupted.ok()) return interrupted;
  txn_.put(table, std::move(key), std::move(value));
  return Status::Ok();
}

Status StatementContext::erase(VersionedTable& table, std::string key) {
  const Status interrupted = check_interrupt();
  if (!interrupted.ok()) return interrupted;
  txn_.erase(table, std::move(key));
  return Status::Ok();
}

Status StatementContext::insert(VersionedTable& table, std::string key, std::string value) {
  const Status interrupted = check_interrupt();
  if (!interrupted.ok()) return interrupted;
  return txn_.insert(table, std::move(key), std::move(value));
}

Result<VersionedTable::ScanBatch> StatementContext::scan(VersionedTable& table,
                                                         const KeyRange& range,
                                                         std::size_t max_rows) {
  const Status interrupted = check_interrupt();
  if (!interrupted.ok()) return interrupted;
  return txn_.scan(table, range, max_rows);
}

// --- Connection ------------------------------------------------------------------

// Marks the connection in use for one call; a second thread entering at the
// same time is refused.
class Connection::Entry {
 public:
  explicit Entry(Connection& connection) noexcept : connection_(connection) {
    bool expected = false;
    entered_ = connection_.in_use_.compare_exchange_strong(expected, true,
                                                           std::memory_order_acquire);
  }
  ~Entry() {
    if (entered_) connection_.in_use_.store(false, std::memory_order_release);
  }
  Entry(const Entry&) = delete;
  Entry& operator=(const Entry&) = delete;
  explicit operator bool() const noexcept { return entered_; }

 private:
  Connection& connection_;
  bool entered_ = false;
};

Connection::Connection(TransactionManager& manager, ConnectionOptions options)
    : manager_(manager), options_(options) {}

Connection::~Connection() {
  if (txn_ != nullptr) manager_.rollback(*txn_);
}

Status Connection::begin() {
  const Entry entry(*this);
  if (!entry) return kConcurrentUse;
  if (txn_ != nullptr) return kTransactionOpen;
  txn_ = manager_.begin();
  return Status::Ok();
}

Status Connection::commit() {
  const Entry entry(*this);
  if (!entry) return kConcurrentUse;
  if (txn_ == nullptr) return kNoTransaction;
  txn_->set_wait_deadline(deadline_after(options_.timeout));
  const Status status = manager_.commit(*txn_);  // rolled back if it failed...
  if (!txn_->active()) txn_.reset();  // ...unless it timed out waiting for the exclusive writer (ADR-0008)
  count_timeout(status);
  return status;
}

Status Connection::rollback() {
  const Entry entry(*this);
  if (!entry) return kConcurrentUse;
  if (txn_ == nullptr) return kNoTransaction;
  manager_.rollback(*txn_);
  txn_.reset();
  return Status::Ok();
}

// A statement or commit that timed out in a wait for durability (the retry's
// own timeout is counted where it is decided).
void Connection::count_timeout(const Status& status) {
  if (status.code() == StatusCode::kBusyTimeout) manager_.metrics().add(Counter::kBusyTimeouts);
}

void Connection::after_failure(const Status& status) {
  if (status.code() != StatusCode::kInterrupted) return;
  manager_.metrics().add(Counter::kInterrupts);
  interrupted_.store(false, std::memory_order_relaxed);
  if (txn_ != nullptr) {
    manager_.rollback(*txn_);
    txn_.reset();
  }
}

Status Connection::execute(const Body& body) {
  const Entry entry(*this);
  if (!entry) return kConcurrentUse;
  interrupted_.store(false, std::memory_order_relaxed);  // only running statements
  if (txn_ == nullptr) return execute_autocommit(body);

  txn_->set_wait_deadline(deadline_after(options_.timeout));  // per statement
  StatementContext context(*txn_, interrupted_, 1);
  const Status status = body(context);
  if (!status.ok()) after_failure(status);
  count_timeout(status);
  return status;  // explicit transactions are never retried
}

Status Connection::execute_autocommit(const Body& body) {
  const auto deadline = deadline_after(options_.timeout);
  std::chrono::microseconds pause = options_.backoff;
  for (int attempt = 1;; ++attempt) {
    std::unique_ptr<Transaction> txn = manager_.begin();
    txn->set_wait_deadline(deadline);  // its waits count against the timeout too
    StatementContext context(*txn, interrupted_, attempt);
    Status status = body(context);  // on exception, ~Transaction releases it
    if (!status.ok()) {
      manager_.rollback(*txn);
      after_failure(status);
      count_timeout(status);
      return status;
    }
    status = manager_.commit(*txn);
    if (txn->active()) manager_.rollback(*txn);  // timed out waiting for the exclusive writer
    if (status.code() != StatusCode::kConflict) {
      count_timeout(status);
      return status;
    }
    if (context.delivered_ || attempt > options_.max_autocommit_retries) return status;

    // Retry: first let the conflicting commit become visible, so the new
    // snapshot sees it, then back off. Both count against the timeout.
    // It ends early with IO_ERROR if the database enters the
    // read-only-until-reopen state (a commit log failed; ADR-0001).
    const Result<bool> visible = manager_.wait_published(txn->conflict_timestamp(), deadline);
    if (!visible.ok()) return visible.status();
    if ((!visible.value() && !manager_.snapshots().wait_visible(txn->conflict_timestamp(), deadline)) ||
        deadline - std::chrono::steady_clock::now() <= pause) {
      manager_.metrics().add(Counter::kBusyTimeouts);
      return kTimedOut;
    }
    std::this_thread::sleep_for(pause);
    pause = std::min(pause * 2, options_.max_backoff);
    const Status interrupted = context.check_interrupt();
    if (!interrupted.ok()) {
      after_failure(interrupted);
      return interrupted;
    }
    manager_.metrics().add(Counter::kAutocommitRetries);
  }
}

}  // namespace sqlite_mt
