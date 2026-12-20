#ifndef SQLITE_MT_TRANSACTION_COMMIT_LOG_H
#define SQLITE_MT_TRANSACTION_COMMIT_LOG_H

// Where a TransactionManager makes commits durable (roadmap M3-12b;
// ADR-0001 commit protocol, architecture §4: Accepted → Durable →
// Committed). Without one, commits are published at once (M2, in memory).

#include "core/status.h"

namespace sqlite_mt {

class CommitLog {
 public:
  virtual ~CommitLog() = default;

  // Inside the commit critical section, after the commit's writes were
  // installed with its timestamp: appends what the commit changed (for a
  // Pager, its dirty pages as WAL frames), in commit-timestamp order. Not
  // durable yet. A failure leaves the commit's outcome unknown.
  virtual Status append() = 0;

  // Outside the critical section: makes every commit appended so far
  // durable (one sync can cover several commits: group commit). A failure
  // leaves the outcome unknown.
  virtual Status sync() = 0;

  // After a durable commit: whether a checkpoint is due (it then runs
  // inside the commit critical section, so no commit is between its steps;
  // its failure does not undo any commit).
  virtual bool checkpoint_due() = 0;
  virtual Status checkpoint() = 0;
};

}  // namespace sqlite_mt

#endif  // SQLITE_MT_TRANSACTION_COMMIT_LOG_H
