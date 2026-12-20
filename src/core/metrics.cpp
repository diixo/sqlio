#include "core/metrics.h"

namespace sqlite_mt {

const char* counter_name(Counter counter) noexcept {
  switch (counter) {
    case Counter::kTransactionsBegun: return "transactions_begun";
    case Counter::kReadWriteCommits: return "read_write_commits";
    case Counter::kReadOnlyCommits: return "read_only_commits";
    case Counter::kRollbacks: return "rollbacks";
    case Counter::kConflicts: return "conflicts";
    case Counter::kConstraintFailures: return "constraint_failures";
    case Counter::kCommitsOutOfMemory: return "commits_out_of_memory";
    case Counter::kCommitsTooOld: return "commits_too_old";
    case Counter::kReadsTooOld: return "reads_too_old";
    case Counter::kAutocommitRetries: return "autocommit_retries";
    case Counter::kInterrupts: return "interrupts";
    case Counter::kBusyTimeouts: return "busy_timeouts";
    case Counter::kGcRuns: return "gc_runs";
    case Counter::kVersionsReclaimed: return "versions_reclaimed";
    case Counter::kRegistrationsExpired: return "registrations_expired";
    case Counter::kCommitCriticalSectionNanos: return "commit_critical_section_nanos";
    case Counter::kReadSetEntriesValidated: return "read_set_entries_validated";
    case Counter::kScanSetEntriesValidated: return "scan_set_entries_validated";
    case Counter::kCommitsFailed: return "commits_failed";
    case Counter::kCount: break;
  }
  return "unknown";
}

}  // namespace sqlite_mt
