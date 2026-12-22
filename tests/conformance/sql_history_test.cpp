// SQL histories from many connections checked against SQLite in commit
// order (ADR-0009 layer 4, roadmap M4-12; conformance/sql_history.h). Run
// under ThreadSanitizer in CI ("Conformance (Linux TSan)").

#include "conformance/sql_history.h"

#include <gtest/gtest.h>

#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <string>

namespace sqlite_mt {
namespace conformance {
namespace {

// Many seeds at 2, 4 and 8 connections: every history must be one SQLite
// gives when the transactions run one after another in commit order, and
// the workloads must conflict enough to test that, with DDL and exclusive
// transactions among them (FR-TX-09, ADR-0008).
TEST(SqlHistoryTest, HistoriesAreSerialInCommitOrder) {
  int writes = 0, reads = 0, failed = 0, failed_statements = 0, rolled_back = 0, statements = 0, ddl = 0, exclusive = 0;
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
      ddl += report.ddl;
      exclusive += report.exclusive;
    }
  }
  std::cout << "[ sql histories ] committed read-write " << writes << ", read-only " << reads << ", failed commits "
            << failed << ", failed autocommit statements " << failed_statements << ", rolled back " << rolled_back
            << ", DDL committed " << ddl << ", exclusive transactions committed " << exclusive << ", statements compared " << statements << "\n";
  EXPECT_GT(writes, 1000);
  EXPECT_GT(failed, 10);  // the transactions conflict (how often depends on the threads' timing)
  EXPECT_GT(rolled_back, 50);
  EXPECT_GT(ddl, 50);
  EXPECT_GT(exclusive, 100);
}

// A seed of the test above, run until it fails, with a trace of its history
// (SQLITE_MT_HISTORY_TRACE=seed*10+connections; skipped without it).
TEST(SqlHistoryTest, TraceOneSeed) {
  std::string env;
#ifdef _MSC_VER
  char* raw = nullptr;
  std::size_t length = 0;
  if (_dupenv_s(&raw, &length, "SQLITE_MT_HISTORY_TRACE") == 0 && raw != nullptr) {
    env = raw;
    std::free(raw);
  }
#else
  if (const char* value = std::getenv("SQLITE_MT_HISTORY_TRACE")) env = value;
#endif
  if (env.empty()) GTEST_SKIP() << "set SQLITE_MT_HISTORY_TRACE";
  HistoryOptions options;
  options.seed = std::strtoull(env.c_str(), nullptr, 10);
  options.connections = static_cast<int>(options.seed % 10);
  if (options.connections < 1) GTEST_SKIP() << "SQLITE_MT_HISTORY_TRACE is seed*10+connections, connections 1..9";
  options.transactions = 60 / options.connections;
  options.trace = true;
  for (int attempt = 0; attempt < 200; ++attempt) {
    const HistoryReport report = run_history(options);
    if (!report.ok()) {
      for (const std::string& d : report.differences) ADD_FAILURE() << d;
      return;
    }
  }
}

}  // namespace
}  // namespace conformance
}  // namespace sqlite_mt
