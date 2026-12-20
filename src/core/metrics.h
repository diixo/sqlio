#ifndef SQLITE_MT_CORE_METRICS_H
#define SQLITE_MT_CORE_METRICS_H

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>

namespace sqlite_mt {

// Engine counters (roadmap M2-11, NFR-OBS-01). Append new counters before
// kCount; the names are part of the diagnostic output. Counters for locks,
// WAL, cache and queries arrive with the milestones that add those parts.
//
// Every transaction begun ends as exactly one of: a read-write or read-only
// commit, a rollback, or a failed commit (conflicts, constraint failures,
// commits out of memory, commits too old, other failed commits).
enum class Counter : std::size_t {
  kTransactionsBegun,
  kReadWriteCommits,       // committed with a CTS
  kReadOnlyCommits,        // committed without writes (validated or not)
  kRollbacks,              // active transactions rolled back: by the caller, by a
                           // Connection (failed or interrupted statement, closing),
                           // or by being destroyed while active
  kConflicts,              // commits failed with CONFLICT, including autocommit
                           // attempts that were then retried
  kConstraintFailures,     // commits failed with CONSTRAINT (lost insert race)
  kCommitsOutOfMemory,     // commits failed with NO_MEMORY
  kCommitsTooOld,          // commits failed with SNAPSHOT_TOO_OLD
  kReadsTooOld,            // reads, scans, inserts, cursor opens and cursor reads
                           // failed with SNAPSHOT_TOO_OLD
  kAutocommitRetries,      // autocommit statements re-run after a conflict
  kInterrupts,             // statements stopped with INTERRUPTED
  kBusyTimeouts,           // statements stopped with BUSY_TIMEOUT
  kGcRuns,                 // collect_garbage calls
  kVersionsReclaimed,      // versions freed by garbage collection
  kRegistrationsExpired,   // snapshot registrations expired by garbage collection
  kCommitCriticalSectionNanos,  // total time the commit mutex was held by commits
  kReadSetEntriesValidated,     // point reads checked at commit (step 1)
  kScanSetEntriesValidated,     // scan batches re-scanned at commit (step 2)
  kCommitsFailed,          // commits failed otherwise: IO_ERROR, COMMIT_OUTCOME_UNKNOWN,
                           // BUSY_TIMEOUT, MISUSE, CORRUPT, ...
  kCount
};

inline constexpr std::size_t kCounterCount = static_cast<std::size_t>(Counter::kCount);

// Lower-case name such as "read_write_commits"; "unknown" outside the enum.
const char* counter_name(Counter counter) noexcept;

// Indexed by Counter. Internal: its type changes when a counter is added, so
// the C ABI will expose names and values instead.
using MetricsSnapshot = std::array<std::uint64_t, kCounterCount>;

// A set of counters, updated from any thread. Each counter is exact; a
// snapshot reads them one by one, so it is not a consistent cut across
// counters taken while the engine runs.
class Metrics {
 public:
  Metrics() noexcept {
    for (auto& value : values_) value.store(0, std::memory_order_relaxed);
  }
  Metrics(const Metrics&) = delete;
  Metrics& operator=(const Metrics&) = delete;

  void add(Counter counter, std::uint64_t n = 1) noexcept {
    values_[index(counter)].fetch_add(n, std::memory_order_relaxed);
  }
  std::uint64_t get(Counter counter) const noexcept {
    return values_[index(counter)].load(std::memory_order_relaxed);
  }
  MetricsSnapshot snapshot() const noexcept {
    MetricsSnapshot result{};
    for (std::size_t i = 0; i < kCounterCount; ++i) {
      result[i] = values_[i].load(std::memory_order_relaxed);
    }
    return result;
  }

 private:
  static std::size_t index(Counter counter) noexcept { return static_cast<std::size_t>(counter); }
  std::array<std::atomic<std::uint64_t>, kCounterCount> values_;
};

}  // namespace sqlite_mt

#endif  // SQLITE_MT_CORE_METRICS_H
