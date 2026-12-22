// SQL histories from many connections checked against SQLite in commit
// order (ADR-0009 layer 4, roadmap M4-12; conformance/sql_history.h). Run
// under ThreadSanitizer in CI ("Conformance (Linux TSan)").

#include "conformance/sql_history.h"

#include <gtest/gtest.h>

#include <cstdint>
#include <iostream>
#include <string>

namespace sqlite_mt {
namespace conformance {
namespace {

// Many seeds at 2, 4 and 8 connections: every history must be one SQLite
// gives when the transactions run one after another in commit order, and
// the workloads must conflict enough to test that.
TEST(SqlHistoryTest, HistoriesAreSerialInCommitOrder) {
  int writes = 0, reads = 0, failed = 0, failed_statements = 0, rolled_back = 0, statements = 0;
  for (const int connections : {2, 4, 8}) {
    for (std::uint64_t seed = 1; seed <= 40; ++seed) {
      HistoryOptions options;
      options.seed = seed * 10 + static_cast<std::uint64_t>(connections);
      options.connections = connections;
      options.transactions = 60 / connections;
      const HistoryReport report = run_history(options);
      for (const std::string& d : report.differences) ADD_FAILURE() << d;
      writes += report.committed_writes;
      reads += report.committed_reads;
      failed += report.failed_commits;
      failed_statements += report.failed_statements;
      rolled_back += report.rolled_back;
      statements += report.statements;
    }
  }
  std::cout << "[ sql histories ] committed read-write " << writes << ", read-only " << reads << ", failed commits "
            << failed << ", failed autocommit statements " << failed_statements << ", rolled back " << rolled_back << ", statements compared " << statements << "\n";
  EXPECT_GT(writes, 1000);
  EXPECT_GT(failed, 10);  // the transactions conflict (how often depends on the threads' timing)
  EXPECT_GT(rolled_back, 50);
}

}  // namespace
}  // namespace conformance
}  // namespace sqlite_mt
