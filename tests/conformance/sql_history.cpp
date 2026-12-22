#include "conformance/sql_history.h"

#include "api/session.h"
#include "conformance/sql_differential.h"
#include "conformance/sql_generator.h"
#include "sql/parser.h"
#include "transaction/database.h"
#include "vfs/memory_vfs.h"

#include <sqlite3.h>

#include <cstdio>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <map>
#include <memory>
#include <random>
#include <set>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace sqlite_mt {
namespace conformance {
namespace {

// One planned transaction: one autocommit statement, or BEGIN, the
// statements and COMMIT or ROLLBACK.
struct Plan {
  bool explicit_txn = false;
  std::string begin = "BEGIN";  // or BEGIN DEFERRED, IMMEDIATE, EXCLUSIVE (ADR-0008)
  bool rollback = false;
  std::vector<std::string> statements;
};

// What a connection did with one plan.
struct Run {
  int connection = 0;
  int index = 0;  // in the connection's plans
  const Plan* plan = nullptr;
  std::vector<SqlOutcome> outcomes;  // one per statement run (explicit: without BEGIN and the end)
  bool ran_transaction = true;       // autocommit: false if the statement failed before any transaction
  bool ended_early = false;          // a statement ended the explicit transaction
  SqlOutcome end;                    // COMMIT or ROLLBACK
  api::TransactionRecord record;
  bool committed = false;
};

std::string where(const HistoryOptions& options, const Run& run) {
  return "seed " + std::to_string(options.seed) + ", connection " + std::to_string(run.connection) +
         ", transaction " + std::to_string(run.index) + (run.plan->explicit_txn ? " (explicit)" : " (autocommit)");
}

std::string table_rows(const std::string& table) { return "SELECT rowid, * FROM " + table + " ORDER BY rowid"; }

// The workload of a seed: the schema and every connection's plans. Only
// the generator and std::mt19937_64's raw output decide it.
void plan_workload(const HistoryOptions& options, std::vector<std::string>* schema,
                   std::vector<std::vector<Plan>>* plans) {
  SqlGenerator gen(options.seed);
  std::mt19937_64 rng(options.seed * 0x9e3779b97f4a7c15ULL + 1);
  *schema = gen.schema();
  plans->assign(static_cast<std::size_t>(options.connections), {});
  for (std::vector<Plan>& list : *plans) {
    for (int t = 0; t < options.transactions; ++t) {
      Plan plan;
      plan.explicit_txn = rng() % 3 != 0;
      plan.rollback = plan.explicit_txn && rng() % 10 == 0;
      if (plan.explicit_txn) {
        const unsigned kind = static_cast<unsigned>(rng() % 20);
        plan.begin = kind < 12 ? "BEGIN" : kind < 14 ? "BEGIN DEFERRED" : kind < 17 ? "BEGIN IMMEDIATE" : "BEGIN EXCLUSIVE";
      }
      const unsigned n = plan.explicit_txn ? 1 + static_cast<unsigned>(rng() % 5) : 1;
      for (unsigned i = 0; i < n; ++i) {
        // Now and then DDL on the workload's tables, in an explicit transaction.
        if (plan.explicit_txn && rng() % 25 == 0) {
          for (std::string& sql : split_statements(gen.ddl())) plan.statements.push_back(std::move(sql));
        } else {
          plan.statements.push_back(gen.dml());
        }
      }
      list.push_back(std::move(plan));
    }
  }
}

// One connection's thread: its plans in order, on its own session.
void run_connection(Database& db, const std::vector<Plan>& plans, int connection, std::uint64_t seed,
                    std::atomic<int>* ready, int connections, std::vector<Run>* runs, int* begin_timeouts) {
  api::Session session(db);
  std::mt19937_64 rng(seed + static_cast<std::uint64_t>(connection) * 7919);
  ready->fetch_add(1);
  const auto start_by = std::chrono::steady_clock::now() + std::chrono::seconds(30);
  while (ready->load() < connections) {  // start together
    if (std::chrono::steady_clock::now() > start_by) throw std::runtime_error("a connection never started");
    std::this_thread::yield();
  }
  for (std::size_t i = 0; i < plans.size(); ++i) {
    Run run;
    run.connection = connection;
    run.index = static_cast<int>(i);
    run.plan = &plans[i];
    if (run.plan->explicit_txn) {
      const SqlOutcome begin = run_on(session, run.plan->begin);
      if (begin.code != 0) {
        // BEGIN IMMEDIATE or EXCLUSIVE timing out on the writer token is the
        // engine's right (ADR-0008); the plan then runs nothing.
        if (begin.code != 5) throw std::runtime_error("BEGIN failed: " + begin.message);
        ++*begin_timeouts;
        continue;
      }
    }
    const std::uint64_t ended_before = session.last_transaction().ended;
    for (const std::string& sql : run.plan->statements) {
      if (rng() % 4 == 0) std::this_thread::yield();
      run.outcomes.push_back(run_on(session, sql));
      if (run.plan->explicit_txn && session.autocommit()) {
        run.ended_early = true;
        break;
      }
    }
    if (run.plan->explicit_txn && !run.ended_early) {
      run.end = run_on(session, run.plan->rollback ? "ROLLBACK" : "COMMIT");
      if (!session.autocommit()) (void)run_on(session, "ROLLBACK");  // COMMIT timed out: give up
    }
    run.record = session.last_transaction();
    run.ran_transaction = run.record.ended != ended_before;
    if (run.plan->explicit_txn) {
      run.committed = !run.ended_early && !run.plan->rollback && run.end.code == 0 && run.record.committed;
    } else {
      run.committed = run.outcomes.back().code == 0 && run.record.committed;
    }
    runs->push_back(std::move(run));
  }
}

class Oracle {
 public:
  Oracle() {
    if (sqlite3_open(":memory:", &db_) != SQLITE_OK) throw std::runtime_error("sqlite3_open failed");
  }
  ~Oracle() { sqlite3_close(db_); }
  Oracle(const Oracle&) = delete;
  Oracle& operator=(const Oracle&) = delete;
  SqlOutcome run(const std::string& sql) { return run_on(db_, sql); }

 private:
  sqlite3* db_ = nullptr;
};

// Every planned statement must be something sqlite-mt runs: one it refused
// as UNSUPPORTED would leave SQLite's replay ahead of it.
// A failure the engine may judge on the newest state rather than the
// snapshot (ADR-0001 "Insert uniqueness at the statement"), or a conflict
// or timeout: no replay at a snapshot reproduces it.
constexpr int kSqliteBusy = 5;
constexpr int kSqliteConstraint = 19;
bool judged_on_newest_state(const SqlOutcome& o) { return o.code == kSqliteBusy || o.code == kSqliteConstraint; }

// A read of a table dropped after the transaction's snapshot: SNAPSHOT_TOO_OLD
// (SQLITE_ABORT; spec §9), which no serial run reproduces. Such a statement
// changed nothing; in a read-only transaction or one that did not commit it
// is neither run on SQLite nor compared; in a committed read-write one it is
// a difference (its commit must have failed).
bool snapshot_too_old(const SqlOutcome& o) { return o.message.rfind("SNAPSHOT_TOO_OLD", 0) == 0; }

bool unsupported(const Run& run) {
  for (const SqlOutcome& o : run.outcomes) {
    if (o.unsupported) return true;
  }
  return false;
}

}  // namespace

HistoryReport run_history(const HistoryOptions& options) {
  HistoryReport report;
  std::vector<std::string> schema;
  std::vector<std::vector<Plan>> plans;
  plan_workload(options, &schema, &plans);

  MemoryVfs vfs;
  StorageOptions create;
  create.create = true;
  Result<std::unique_ptr<Database>> opened = Database::open(vfs, "history.db", create);
  if (!opened.ok()) throw std::runtime_error("Database::open failed: " + opened.status().to_string());
  std::unique_ptr<Database> db = std::move(opened).value();
  Timestamp base = kNoTimestamp;
  {
    api::Session setup(*db);
    for (const std::string& sql : schema) {
      const SqlOutcome o = run_on(setup, sql);
      if (o.code != 0) throw std::runtime_error("schema statement failed: " + sql + ": " + o.message);
    }
    base = setup.last_transaction().commit;
  }

  // The connections, at once.
  std::vector<std::vector<Run>> runs(plans.size());
  {
    std::atomic<int> ready{0};
    std::vector<std::string> errors(plans.size());
    std::vector<int> begin_timeouts(plans.size(), 0);
    std::vector<std::thread> threads;
    for (std::size_t c = 0; c < plans.size(); ++c) {
      threads.emplace_back([&, c] {
        try {
          run_connection(*db, plans[c], static_cast<int>(c), options.seed, &ready, options.connections, &runs[c],
                         &begin_timeouts[c]);
        } catch (const std::exception& e) {
          errors[c] = e.what();
        }
      });
    }
    for (std::thread& t : threads) t.join();
    for (const std::string& e : errors) {
      if (!e.empty()) throw std::runtime_error(e);
    }
    for (const int n : begin_timeouts) report.begin_timeouts += n;
  }

  // The serial order: read-write commits at their timestamp, then what is
  // serialized after that commit (read-only commits) and what read at it
  // (snapshots of transactions that did not commit).
  struct Event {
    Timestamp at = kNoTimestamp;
    int rank = 0;  // 0: the read-write commit at `at`; 1: reads at `at`
    const Run* run = nullptr;
  };
  std::vector<Event> events;
  std::set<Timestamp> commits;
  for (const std::vector<Run>& list : runs) {
    for (const Run& run : list) {
      if (unsupported(run)) {
        report.differences.push_back(where(options, run) + ": a statement sqlite-mt refuses as UNSUPPORTED");
        continue;
      }
      if (run.committed) {
        if (run.plan->begin == "BEGIN IMMEDIATE" || run.plan->begin == "BEGIN EXCLUSIVE") ++report.exclusive;
        for (const std::string& sql : run.plan->statements) {
          if (sql.rfind("CREATE", 0) == 0 || sql.rfind("DROP", 0) == 0) ++report.ddl;
        }
        if (run.record.commit != kNoTimestamp) {
          ++report.committed_writes;
          if (!commits.insert(run.record.commit).second) {
            report.differences.push_back(where(options, run) + ": commit timestamp " +
                                         std::to_string(run.record.commit) + " given twice");
          }
          events.push_back({run.record.commit, 0, &run});
        } else {
          ++report.committed_reads;
          events.push_back({run.record.serialized, 1, &run});
        }
      } else if (run.plan->explicit_txn) {
        if (run.plan->rollback || run.ended_early) {
          ++report.rolled_back;
        } else {
          ++report.failed_commits;
        }
        events.push_back({run.record.snapshot, 1, &run});
      } else {
        // A failed autocommit statement: what it read was its last attempt's
        // snapshot (one that failed to prepare read nothing, and fails on
        // any state alike).
        // One that failed to prepare ran in no transaction: its error comes
        // from the schema when it was prepared, which no snapshot names.
        ++report.failed_statements;
        if (run.ran_transaction && !judged_on_newest_state(run.outcomes.back()) && !snapshot_too_old(run.outcomes.back())) {
          events.push_back({run.record.snapshot, 1, &run});
        }
      }
    }
  }
  // The workload's commits are exactly the next timestamps after the schema's.
  Timestamp expected = base;
  for (const Timestamp t : commits) {
    if (t != ++expected) {
      report.differences.push_back("seed " + std::to_string(options.seed) + ": commit timestamps are not " +
                                   std::to_string(base + 1) + ".." + std::to_string(base + commits.size()) +
                                   " (found " + std::to_string(t) + ")");
      break;
    }
  }
  std::stable_sort(events.begin(), events.end(), [](const Event& a, const Event& b) {
    return a.at != b.at ? a.at < b.at : a.rank < b.rank;
  });

  const auto dump = [&]() {
    if (!options.trace || report.differences.empty()) return;
    std::fprintf(stderr, "--- seed %llu: base %llu\n", static_cast<unsigned long long>(options.seed),
                 static_cast<unsigned long long>(base));
    for (const Event& e : events) {
      const Run& r = *e.run;
      std::fprintf(stderr, "at %llu rank %d: c%d t%d %s %s snap %llu commit %llu ser %llu end %d %s\n",
                   static_cast<unsigned long long>(e.at), e.rank, r.connection, r.index,
                   r.plan->explicit_txn ? r.plan->begin.c_str() : "auto", r.committed ? "COMMITTED" : "not",
                   static_cast<unsigned long long>(r.record.snapshot), static_cast<unsigned long long>(r.record.commit),
                   static_cast<unsigned long long>(r.record.serialized), r.end.code, r.end.message.c_str());
      for (std::size_t i = 0; i < r.outcomes.size(); ++i) {
        std::fprintf(stderr, "    [%d %lld] %s\n", r.outcomes[i].code, static_cast<long long>(r.outcomes[i].changes),
                     r.plan->statements[i].c_str());
      }
    }
  };

  Oracle oracle;
  for (const std::string& sql : schema) {
    if (oracle.run(sql).code != 0) throw std::runtime_error("SQLite refused the schema: " + sql);
  }
  const auto compare = [&](const Run& run, std::size_t i, const SqlOutcome& theirs) {
    ++report.statements;
    const std::string& sql = run.plan->statements[i];
    const SqlDifferential::Result r = compare_outcomes(sql, theirs, run.outcomes[i], false);
    if (r.verdict == SqlDifferential::Verdict::kDifferent) {
      report.differences.push_back(where(options, run) + ", statement " + std::to_string(i + 1) + " `" + sql +
                                   "`: " + r.detail);
    }
  };
  for (const Event& e : events) {
    const Run& run = *e.run;
    if (run.committed && e.rank == 0) {  // a read-write commit: it changes the state
      if (run.plan->explicit_txn) (void)oracle.run("BEGIN");
      for (std::size_t i = 0; i < run.outcomes.size(); ++i) {
        // It read a table dropped after its snapshot: that read (of the
        // catalog too) must have failed its commit (FR-TX-09).
        if (snapshot_too_old(run.outcomes[i])) {
          report.differences.push_back(where(options, run) + ", statement " + std::to_string(i + 1) +
                                       ": SNAPSHOT_TOO_OLD in a transaction that committed its writes");
          continue;
        }
        compare(run, i, oracle.run(run.plan->statements[i]));
      }
      if (run.plan->explicit_txn) {
        const SqlOutcome end = oracle.run("COMMIT");
        if (end.code != 0) report.differences.push_back(where(options, run) + ": SQLite's COMMIT failed: " + end.message);
      }
      continue;
    }
    // A read-only commit, or a transaction that did not commit: compared,
    // then taken back on SQLite too.
    (void)oracle.run("BEGIN");
    for (std::size_t i = 0; i < run.outcomes.size(); ++i) {
      if (snapshot_too_old(run.outcomes[i])) continue;
      SqlOutcome theirs = oracle.run(run.plan->statements[i]);
      if (!run.plan->explicit_txn) theirs.autocommit = true;  // ran inside the replay's BEGIN
      // A transaction that did not commit read at its snapshot until a
      // statement failed in a way only the newest state explains.
      if (!run.committed && judged_on_newest_state(run.outcomes[i]) && theirs.code != run.outcomes[i].code) break;
      compare(run, i, theirs);
    }
    (void)oracle.run("ROLLBACK");
  }

  // The final state: the schema and every table's rows (a table the DDL
  // left dropped fails alike on both).
  api::Session reader(*db);
  std::vector<std::string> finals = {"SELECT type, name, tbl_name, sql FROM sqlite_schema ORDER BY name"};
  for (const std::string& sql : schema) {
    const sql::ParseResult parsed = sql::parse_statement(sql);
    if (!parsed.status.ok() || parsed.statement.kind != sql::StatementKind::kCreateTable) continue;
    finals.push_back(table_rows(parsed.statement.create_table.table.name));
  }
  for (const std::string& query : finals) {
    const SqlDifferential::Result r = compare_outcomes(query, oracle.run(query), run_on(reader, query), false);
    if (r.verdict != SqlDifferential::Verdict::kSame && r.verdict != SqlDifferential::Verdict::kBothFailed) {
      report.differences.push_back("seed " + std::to_string(options.seed) + ": final rows of `" + query +
                                   "`: " + r.detail);
    }
  }
  dump();
  return report;
}

}  // namespace conformance
}  // namespace sqlite_mt
