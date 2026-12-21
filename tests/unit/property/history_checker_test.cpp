// Random concurrent histories checked for serializability (roadmap M2-7,
// FR-TX-04, INV-04). See tests/support/history.h for what is checked.
//
// Two drivers record histories on fresh tables:
//   - interleaved: one thread keeps several transactions open and runs
//     their operations in a seeded random order, so conflicts, phantoms
//     and insert races are frequent and every history is reproducible;
//   - threaded: several threads run transactions at once (real
//     concurrency, run under TSan in CI).
// CI runs 1 000 interleaved histories from fixed seeds plus 100 threaded
// ones. SQLITE_MT_SEED=<n> replays one interleaved history; a failure
// prints the seed and the whole history.

#include "format/sqlite_codec.h"
#include "storage/rowid.h"
#include "storage/versioned_table.h"
#include "transaction/database.h"
#include "transaction/transaction_manager.h"
#include "vfs/memory_vfs.h"
#include "support/history.h"
#include "support/seed.h"

#include <gtest/gtest.h>

#include <array>
#include <atomic>
#include <cstdint>
#include <iostream>
#include <memory>
#include <optional>
#include <random>
#include <string>
#include <thread>
#include <vector>

namespace sqlite_mt {
namespace {

using test_support::check_history;
using test_support::describe_history;
using test_support::End;
using test_support::Op;
using test_support::OpKind;
using test_support::ReferenceTable;
using test_support::TxnRecord;

constexpr std::size_t kTables = 2;
constexpr int kInterleavedHistories = 1000;
constexpr int kThreadedHistories = 100;
const std::array<const char*, 5> kKeys = {"a", "b", "c", "d", "e"};

// The tables of one history: in memory (M2), or durable tables of a
// database on MemoryVfs whose commits go through the WAL (M3-12b). Durable
// tables take encoded row ids as keys and records as values, so keys "a".."e"
// become row ids 1..5 (the same order) and values records; what is read is
// decoded back for the checker.
struct World {
  bool durable = false;
  std::unique_ptr<MemoryVfs> vfs;
  std::unique_ptr<Database> db;
  std::unique_ptr<TransactionManager> memory_manager;
  std::array<std::unique_ptr<VersionedTable>, kTables> memory_tables;
  std::array<VersionedTable*, kTables> tables{};
  TransactionManager* manager = nullptr;

  explicit World(bool durable_tables) : durable(durable_tables) {
    if (!durable) {
      memory_manager = std::make_unique<TransactionManager>();
      manager = memory_manager.get();
      for (std::size_t t = 0; t < kTables; ++t) {
        memory_tables[t] = std::make_unique<VersionedTable>();
        tables[t] = memory_tables[t].get();
      }
      return;
    }
    vfs = std::make_unique<MemoryVfs>();
    StorageOptions options;
    options.create = true;
    options.new_page_size = 1024;
    options.pager.autocheckpoint_frames = 5;  // checkpoints between commits, often
    db = std::move(Database::open(*vfs, "/db/history.db", options)).value();
    for (std::size_t t = 0; t < kTables; ++t) {
      const std::string name = "t" + std::to_string(t);
      const Status created = db->create_table(name, "CREATE TABLE " + name + "(a INTEGER PRIMARY KEY, b TEXT)");
      if (!created.ok()) throw std::runtime_error("create: " + created.to_string());
    }
    // Creating the tables commits; reopening starts the commit timestamps
    // the history records again from 1.
    restart(false);
  }

  std::string key(const std::string& letter) const {
    if (!durable) return letter;
    return encode_rowid(letter[0] - 'a' + 1);
  }
  // The exclusive end of a scan up to and including `letter`.
  std::string end_after(const std::string& letter) const {
    if (!durable) return letter + "~";
    return encode_rowid(letter[0] - 'a' + 2);
  }
  std::string value(const std::string& v) const {
    if (!durable) return v;
    return sqlite_format::encode_record({sqlite_format::Value::null(), sqlite_format::Value::of_text(v)});
  }
  std::string decode_key(const std::string& k) const {
    if (!durable) return k;
    return std::string(1, static_cast<char>('a' + decode_rowid(k).value() - 1));
  }
  // Closes the database, or crashes it (only what was synced survives), and
  // opens it again (durable worlds only): the tables then come from the
  // file, recovered from the WAL after a crash.
  void restart(bool crash) {
    if (crash) {
      vfs->crash(CrashMode::kLoseUnsynced);
    } else {
      const Status closed = db->close();
      if (!closed.ok()) throw std::runtime_error("close: " + closed.to_string());
    }
    db.reset();
    db = std::move(Database::open(*vfs, "/db/history.db")).value();
    for (std::size_t t = 0; t < kTables; ++t) tables[t] = db->table("t" + std::to_string(t)).value();
    manager = &db->manager();
  }
  std::string decode_value(const std::string& v) const {
    if (!durable) return v;
    return sqlite_format::decode_record(reinterpret_cast<const std::uint8_t*>(v.data()), v.size()).value().at(1).bytes;
  }
};

// Runs random operations on behalf of one transaction and records them.
class OpRunner {
 public:
  OpRunner(std::mt19937_64& rng, World& world) : rng_(rng), world_(world) {}

  // One random operation; `newest` is recorded if known.
  void step(Transaction& txn, TxnRecord& record, bool newest_known, Timestamp newest) {
    Op op;
    op.table = static_cast<int>(rng_() % kTables);
    op.key = kKeys[rng_() % kKeys.size()];
    op.newest_known = newest_known;
    op.newest = newest;
    VersionedTable& table = *world_.tables[static_cast<std::size_t>(op.table)];
    const unsigned choice = static_cast<unsigned>(rng_() % 100);
    if (choice < 30) {
      op.kind = OpKind::kGet;
      const Lookup found = txn.get(table, world_.key(op.key)).value();
      if (found.found) op.got = world_.decode_value(found.value);
    } else if (choice < 50) {
      op.kind = OpKind::kPut;
      op.value = next_value(record);
      txn.put(table, world_.key(op.key), world_.value(op.value));
    } else if (choice < 60) {
      op.kind = OpKind::kErase;
      txn.erase(table, world_.key(op.key));
    } else if (choice < 82) {
      op.kind = OpKind::kInsert;
      op.value = next_value(record);
      op.code = txn.insert(table, world_.key(op.key), world_.value(op.value)).code();
    } else {
      op.kind = OpKind::kScan;
      std::string a = kKeys[rng_() % kKeys.size()];
      std::string b = kKeys[rng_() % kKeys.size()];
      if (b < a) std::swap(a, b);
      op.key = a;
      op.end = b + "~";  // inclusive of b (as the checker reads it)
      const VersionedTable::ScanBatch batch =
          txn.scan(table, KeyRange{world_.key(a), true, world_.end_after(b)}, /*max_rows=*/100).value();
      for (const VersionedTable::Row& row : batch.rows) {
        op.rows.emplace_back(world_.decode_key(row.key), world_.decode_value(row.value));
      }
      op.more = batch.more;
    }
    record.ops.push_back(std::move(op));
  }

 private:
  std::string next_value(const TxnRecord& record) {
    return "T" + std::to_string(record.id) + "." + std::to_string(record.ops.size());
  }

  std::mt19937_64& rng_;
  World& world_;
};

std::vector<std::vector<ReferenceTable::Row>> final_rows(World& world) {
  std::vector<std::vector<ReferenceTable::Row>> rows(kTables);
  auto reader = world.manager->begin();
  for (std::size_t t = 0; t < kTables; ++t) {
    const VersionedTable::ScanBatch batch = reader->scan(*world.tables[t], KeyRange{}, 1000).value();
    for (const VersionedTable::Row& row : batch.rows) {
      rows[t].emplace_back(world.decode_key(row.key), world.decode_value(row.value));
    }
  }
  world.manager->rollback(*reader);
  return rows;
}

void finish(TransactionManager& manager, Transaction& txn, TxnRecord& record, bool commit,
            Timestamp* newest) {
  if (!commit) {
    manager.rollback(txn);
    record.end = End::kRolledBack;
    return;
  }
  const Status status = manager.commit(txn);
  if (status.ok()) {
    record.end = End::kCommitted;
    record.cts = txn.commit_timestamp();
    record.serialized_at = txn.serialization_timestamp();
    if (newest != nullptr && record.cts > *newest) *newest = record.cts;
  } else {
    record.end = End::kAborted;
    record.commit_code = status.code();
  }
}

// How often each outcome occurred, so that the workload provably reaches
// the cases the checker is meant to judge.
struct Stats {
  int committed_read_write = 0;
  int read_only_at_snapshot = 0;  // with at least one operation
  int empty = 0;
  int read_only_validated = 0;  // observed newer state, serialized at commit
  int conflicts = 0;
  int commit_constraints = 0;  // lost insert races
  int statement_constraints = 0;
  int rolled_back = 0;
  int nonempty_scans = 0;
  int failed_commits = 0;  // aborted otherwise (MISUSE from a base write)

  void add(const std::vector<TxnRecord>& records) {
    for (const TxnRecord& record : records) {
      for (const Op& op : record.ops) {
        if (op.kind == OpKind::kInsert && op.code == StatusCode::kConstraint) ++statement_constraints;
        if (op.kind == OpKind::kScan && !op.rows.empty()) ++nonempty_scans;
      }
      switch (record.end) {
        case End::kCommitted:
          if (record.cts != kNoTimestamp) {
            ++committed_read_write;
          } else if (record.ops.empty()) {
            ++empty;
          } else if (record.serialized_at == record.snapshot) {
            ++read_only_at_snapshot;
          } else {
            ++read_only_validated;
          }
          break;
        case End::kAborted:
          if (record.commit_code == StatusCode::kConflict) ++conflicts;
          if (record.commit_code == StatusCode::kConstraint) ++commit_constraints;
          if (record.commit_code == StatusCode::kMisuse) ++failed_commits;
          break;
        case End::kRolledBack:
          ++rolled_back;
          break;
      }
    }
  }

  std::string str() const {
    return "committed read-write " + std::to_string(committed_read_write) +
           ", read-only at snapshot " + std::to_string(read_only_at_snapshot) +
           ", read-only validated " + std::to_string(read_only_validated) + ", CONFLICT " +
           std::to_string(conflicts) + ", CONSTRAINT at commit " +
           std::to_string(commit_constraints) + ", CONSTRAINT at statement " +
           std::to_string(statement_constraints) + ", rolled back " + std::to_string(rolled_back) +
           ", non-empty scans " + std::to_string(nonempty_scans) + ", failed commits " +
           std::to_string(failed_commits);
  }
};

// One history: up to three transactions open at once, eight in total, each
// with up to five operations, interleaved in a seeded random order.
std::string run_interleaved(std::uint64_t seed, Stats* stats, bool durable = false) {
  std::mt19937_64 rng(seed);
  World world(durable);
  TransactionManager& manager = *world.manager;
  OpRunner runner(rng, world);
  std::vector<TxnRecord> records;
  struct Slot {
    std::unique_ptr<Transaction> txn;
    std::size_t record = 0;
  };
  std::array<Slot, 3> slots;
  constexpr int kTransactions = 8;
  constexpr std::size_t kMaxOps = 5;
  int begun = 0;
  Timestamp newest = kNoTimestamp;

  for (;;) {
    bool any_open = false;
    for (const Slot& slot : slots) any_open = any_open || slot.txn != nullptr;
    if (!any_open && begun == kTransactions) break;

    if (rng() % 12 == 0) {  // garbage collection at any point (with durable tables: chains back to the base)
      manager.collect_garbage(std::vector<VersionedTable*>(world.tables.begin(), world.tables.end()));
    }
    Slot& slot = slots[rng() % slots.size()];
    if (slot.txn == nullptr) {
      if (begun == kTransactions) continue;
      slot.txn = manager.begin();
      TxnRecord record;
      record.id = ++begun;
      record.snapshot = slot.txn->snapshot();
      record.begin_newest_known = true;
      record.begin_newest = newest;
      slot.record = records.size();
      records.push_back(std::move(record));
      continue;
    }
    TxnRecord& record = records[slot.record];
    if (record.ops.size() >= kMaxOps || rng() % 4 == 0) {
      record.newest_known = true;
      record.newest = newest;
      finish(manager, *slot.txn, record, /*commit=*/rng() % 8 != 0, &newest);
      slot.txn.reset();
    } else {
      runner.step(*slot.txn, record, /*newest_known=*/true, newest);
    }
  }

  if (stats != nullptr) stats->add(records);
  std::string error = check_history(kTables, records, final_rows(world));
  if (error.empty() && durable) {  // the final state survives a restart
    const auto before = final_rows(world);
    world.restart(/*crash=*/seed % 2 == 1);
    if (final_rows(world) != before) error = "the final state differs after a restart";
  }
  if (error.empty()) return "";
  return error + (durable ? "\ndurable" : "") + "\nseed " + std::to_string(seed) + " (replay with SQLITE_MT_SEED=" +
         std::to_string(seed) + ")\n" + describe_history(records);
}

// One history with real threads: three threads, three transactions each,
// released together so that their transactions overlap. Meanwhile another
// thread collects garbage all along (with durable tables: chains handed
// back to the bases under readers), and with durable tables one checkpoints
// all along and some commits fail after writing a base (a value that is not
// a record, staged last and not recorded: the commit aborts with MISUSE and
// drops its pages while the others read).
// Exclusive transactions run by threaded histories, across all of them.
std::atomic<int> g_exclusive_transactions{0};

std::string run_threaded(std::uint64_t seed, Stats* stats, bool durable = false) {
  World world(durable);
  TransactionManager& manager = *world.manager;
  constexpr int kThreads = 3;
  constexpr int kPerThread = 3;
  std::vector<std::vector<TxnRecord>> per_thread(kThreads);
  std::vector<std::thread> threads;
  std::atomic<int> ready{0};
  std::atomic<int> running{kThreads};
  std::atomic<int> exclusive_transactions{0};
  std::atomic<int> exclusive_conflicts{0};
  threads.emplace_back([&] {  // garbage collection, then checkpoints, all along
    std::uint64_t round = 0;
    while (running.load() > 0) {
      manager.collect_garbage(std::vector<VersionedTable*>(world.tables.begin(), world.tables.end()));
      if (durable) {
        (void)world.db->checkpoint(++round % 2 == 0 ? CheckpointMode::kTruncate : CheckpointMode::kPassive);
      }
      std::this_thread::yield();
    }
  });
  for (int t = 0; t < kThreads; ++t) {
    threads.emplace_back([&, t] {
      std::mt19937_64 rng(seed * 31 + static_cast<std::uint64_t>(t));
      ++ready;
      while (ready.load() < kThreads) std::this_thread::yield();
      OpRunner runner(rng, world);
      for (int i = 0; i < kPerThread; ++i) {
        TxnRecord record;
        record.id = t * kPerThread + i + 1;
        // Some are exclusive (ADR-0008, M4-9): they take the token, and
        // other commits with writes wait for them.
        const bool exclusive = rng() % 6 == 0;
        std::unique_ptr<Transaction> txn = exclusive ? std::move(manager.begin_exclusive()).value() : manager.begin();
        record.snapshot = txn->snapshot();
        const std::size_t ops = 1 + rng() % 5;
        for (std::size_t k = 0; k < ops; ++k) runner.step(*txn, record, false, kNoTimestamp);
        const bool commit = rng() % 8 != 0;
        if (commit && durable && rng() % 6 == 0) {
          // Staged last: the base write fails after the others' (key order:
          // "e" is the largest key, the table with the larger id goes last).
          txn->put(*world.tables[kTables - 1], world.key("e"), "not a record");
        }
        finish(manager, *txn, record, commit, nullptr);
        if (exclusive) {
          ++exclusive_transactions;
          if (record.end == End::kAborted && record.commit_code == StatusCode::kConflict) ++exclusive_conflicts;
        }
        per_thread[static_cast<std::size_t>(t)].push_back(std::move(record));
      }
      --running;
    });
  }
  for (std::thread& thread : threads) thread.join();

  std::vector<TxnRecord> records;
  for (auto& list : per_thread) {
    for (TxnRecord& record : list) records.push_back(std::move(record));
  }
  if (stats != nullptr) stats->add(records);
  g_exclusive_transactions += exclusive_transactions.load();
  if (exclusive_conflicts.load() != 0) return "an exclusive transaction conflicted\nthreaded seed " + std::to_string(seed);
  const std::string error = check_history(kTables, records, final_rows(world));
  if (error.empty()) return "";
  return error + (durable ? "\ndurable" : "") + "\nthreaded seed " + std::to_string(seed) + "\n" +
         describe_history(records);
}

TEST(HistoryCheckTest, RandomInterleavedHistoriesAreSerializableInCommitOrder) {
  const std::string variable = test_support::seed_variable();
  if (!variable.empty()) {
    std::string error;
    const std::optional<std::uint64_t> seed = test_support::parse_seed(variable, &error);
    ASSERT_TRUE(seed.has_value()) << error;
    EXPECT_EQ(run_interleaved(*seed, nullptr), "");
    EXPECT_EQ(run_interleaved(*seed, nullptr, /*durable=*/true), "");
    return;
  }
  Stats stats;
  for (int i = 1; i <= kInterleavedHistories; ++i) {
    const std::string error = run_interleaved(static_cast<std::uint64_t>(i), &stats);
    ASSERT_EQ(error, "");
  }
  RecordProperty("outcomes", stats.str());
  std::cout << "[ outcomes ] " << stats.str() << "\n";
  // Every kind of outcome must occur, or the checker judged nothing there.
  EXPECT_GT(stats.committed_read_write, 0) << stats.str();
  EXPECT_GT(stats.read_only_at_snapshot, 0) << stats.str();
  EXPECT_GT(stats.read_only_validated, 0) << stats.str();
  EXPECT_GT(stats.conflicts, 0) << stats.str();
  EXPECT_GT(stats.commit_constraints, 0) << stats.str();
  EXPECT_GT(stats.statement_constraints, 0) << stats.str();
  EXPECT_GT(stats.rolled_back, 0) << stats.str();
  EXPECT_GT(stats.nonempty_scans, 0) << stats.str();
}

TEST(HistoryCheckTest, RandomThreadedHistoriesAreSerializableInCommitOrder) {
  Stats stats;
  for (int i = 1; i <= kThreadedHistories; ++i) {
    const std::string error = run_threaded(static_cast<std::uint64_t>(i), &stats);
    ASSERT_EQ(error, "");
  }
  RecordProperty("outcomes", stats.str());
  std::cout << "[ outcomes ] " << stats.str() << "\n";
  EXPECT_GT(stats.committed_read_write, 0) << stats.str();
  EXPECT_GT(stats.conflicts, 0) << stats.str();  // the threads did overlap
  EXPECT_GT(g_exclusive_transactions.load(), 0) << "exclusive transactions ran among them";
}

// The same random histories on durable tables (M3-12b): SQLite b-trees as
// the tables' bases, commits through the WAL, checkpoints between commits
// every few frames, garbage collection handing chains back to the bases,
// and after each history a restart (a close, or a crash and recovery) that
// must give the same final state. SQLITE_MT_SEED replays both variants.
TEST(HistoryCheckTest, DurableInterleavedHistoriesAreSerializableInCommitOrder) {
  Stats stats;
  for (int i = 1; i <= 300; ++i) {
    const std::string error = run_interleaved(static_cast<std::uint64_t>(i), &stats, /*durable=*/true);
    ASSERT_EQ(error, "");
  }
  std::cout << "[ outcomes, durable ] " << stats.str() << "\n";
  EXPECT_GT(stats.committed_read_write, 0) << stats.str();
  EXPECT_GT(stats.read_only_validated, 0) << stats.str();
  EXPECT_GT(stats.conflicts, 0) << stats.str();
  EXPECT_GT(stats.commit_constraints, 0) << stats.str();
  EXPECT_GT(stats.nonempty_scans, 0) << stats.str();
}

TEST(HistoryCheckTest, DurableThreadedHistoriesAreSerializableInCommitOrder) {
  Stats stats;
  for (int i = 1; i <= 40; ++i) {
    const std::string error = run_threaded(static_cast<std::uint64_t>(i), &stats, /*durable=*/true);
    ASSERT_EQ(error, "");
  }
  std::cout << "[ outcomes, durable ] " << stats.str() << "\n";
  EXPECT_GT(stats.committed_read_write, 0) << stats.str();
  EXPECT_GT(stats.conflicts, 0) << stats.str();
  EXPECT_GT(stats.failed_commits, 0) << stats.str();
}

// --- The checker itself must reject what is not serializable ---------------------------

Op get_op(int table, const std::string& key, std::optional<std::string> got) {
  Op op;
  op.kind = OpKind::kGet;
  op.table = table;
  op.key = key;
  op.got = std::move(got);
  return op;
}

Op erase_op(int table, const std::string& key) {
  Op op;
  op.kind = OpKind::kErase;
  op.table = table;
  op.key = key;
  return op;
}

Op put_op(int table, const std::string& key, const std::string& value) {
  Op op;
  op.kind = OpKind::kPut;
  op.table = table;
  op.key = key;
  op.value = value;
  return op;
}

TxnRecord committed(int id, Timestamp snapshot, Timestamp cts, std::vector<Op> ops) {
  TxnRecord record;
  record.id = id;
  record.snapshot = snapshot;
  record.cts = cts;
  record.serialized_at = cts;
  record.end = End::kCommitted;
  record.ops = std::move(ops);
  return record;
}

// Write skew: both read x and y absent, each writes the other. Committed
// in that order, the second transaction's read is wrong at its CTS.
TEST(HistoryCheckerSelfTest, RejectsWriteSkew) {
  const std::vector<TxnRecord> history = {
      committed(1, 0, 1, {get_op(0, "x", std::nullopt), put_op(0, "y", "1")}),
      committed(2, 0, 2, {get_op(0, "y", std::nullopt), put_op(0, "x", "2")}),
  };
  const std::string error = check_history(1, history, {{{"x", "2"}, {"y", "1"}}});
  EXPECT_NE(error.find("T2 op 0"), std::string::npos) << error;
}

TEST(HistoryCheckerSelfTest, RejectsALostUpdate) {
  const std::vector<TxnRecord> history = {
      committed(1, 0, 1, {put_op(0, "x", "0")}),
      committed(2, 1, 2, {get_op(0, "x", "0"), put_op(0, "x", "1")}),
      committed(3, 1, 3, {get_op(0, "x", "0"), put_op(0, "x", "2")}),
  };
  EXPECT_NE(check_history(1, history, {{{"x", "2"}}}).find("T3 op 0"), std::string::npos);
}

TEST(HistoryCheckerSelfTest, RejectsAPhantom) {
  Op scan;
  scan.kind = OpKind::kScan;
  scan.key = "a";
  scan.end = "z";  // saw nothing
  const std::vector<TxnRecord> history = {
      committed(1, 0, 1, {put_op(0, "m", "1")}),
      committed(2, 0, 2, {scan, put_op(0, "count", "0")}),
  };
  EXPECT_NE(check_history(1, history, {{{"count", "0"}, {"m", "1"}}}).find("T2 op 0"),
            std::string::npos);
}

TEST(HistoryCheckerSelfTest, RejectsAReadOnlyTransactionSeeingAPartialCommit) {
  TxnRecord reader;
  reader.id = 2;
  reader.snapshot = 1;
  reader.serialized_at = 1;
  reader.end = End::kCommitted;
  reader.ops = {get_op(0, "x", "1"), get_op(0, "y", std::nullopt)};  // y was written with x
  const std::vector<TxnRecord> history = {
      committed(1, 0, 1, {put_op(0, "x", "1"), put_op(0, "y", "1")}), reader};
  EXPECT_NE(check_history(1, history, {{{"x", "1"}, {"y", "1"}}}).find("T2 op 1"), std::string::npos);
}

TEST(HistoryCheckerSelfTest, RejectsAWrongFinalStateAndCommitTimestampGaps) {
  const std::vector<TxnRecord> one = {committed(1, 0, 1, {put_op(0, "x", "1")})};
  EXPECT_NE(check_history(1, one, {{{"x", "other"}}}).find("final table"), std::string::npos);
  const std::vector<TxnRecord> gap = {committed(1, 0, 2, {put_op(0, "x", "1")})};
  EXPECT_NE(check_history(1, gap, {{{"x", "1"}}}).find("not 1..m"), std::string::npos);
}

TEST(HistoryCheckerSelfTest, RejectsAConstraintOutcomeWithoutALostRace) {
  Op insert;
  insert.kind = OpKind::kInsert;
  insert.key = "k";
  insert.value = "v";
  insert.newest_known = true;
  TxnRecord loser;
  loser.id = 1;
  loser.ops = {insert};
  loser.end = End::kAborted;
  loser.commit_code = StatusCode::kConstraint;
  loser.newest_known = true;  // nothing committed: k is absent
  EXPECT_NE(check_history(1, {loser}, {{}}).find("CONSTRAINT"), std::string::npos);
}

Op insert_op(int table, const std::string& key, StatusCode code, Timestamp newest) {
  Op op;
  op.kind = OpKind::kInsert;
  op.table = table;
  op.key = key;
  op.value = "v";
  op.code = code;
  op.newest_known = true;
  op.newest = newest;
  return op;
}

Op scan_op(const std::string& start, const std::string& end,
           std::vector<ReferenceTable::Row> rows) {
  Op op;
  op.kind = OpKind::kScan;
  op.key = start;
  op.end = end;
  op.rows = std::move(rows);
  return op;
}

TxnRecord ended(int id, Timestamp snapshot, End end, StatusCode code, Timestamp newest,
                std::vector<Op> ops) {
  TxnRecord record;
  record.id = id;
  record.snapshot = snapshot;
  record.end = end;
  record.commit_code = code;
  record.newest_known = true;
  record.newest = newest;
  record.ops = std::move(ops);
  return record;
}

bool rejects(const std::vector<TxnRecord>& history,
             const std::vector<std::vector<ReferenceTable::Row>>& final_rows, const std::string& why) {
  const std::string error = check_history(final_rows.size(), history, final_rows);
  if (error.find(why) != std::string::npos) return true;
  ADD_FAILURE() << "expected a violation containing '" << why << "', got '" << error << "'";
  return false;
}

// --- Snapshot consistency of transactions that did not commit ---

TEST(HistoryCheckerSelfTest, RejectsARolledBackTransactionReadingPastItsSnapshot) {
  const std::vector<TxnRecord> history = {
      committed(1, 0, 1, {put_op(0, "x", "1")}),
      ended(2, 0, End::kRolledBack, StatusCode::kOk, 1, {get_op(0, "x", "1")})};
  EXPECT_TRUE(rejects(history, {{{"x", "1"}}}, "T2 op 0"));
}

// --- The statement rule for inserts ---

TEST(HistoryCheckerSelfTest, RejectsAFailedInsertOnAKeyAbsentEverywhere) {
  const std::vector<TxnRecord> history = {ended(
      1, 0, End::kRolledBack, StatusCode::kOk, 0, {insert_op(0, "k", StatusCode::kConstraint, 0)})};
  EXPECT_TRUE(rejects(history, {{}}, "statement rule"));
}

TEST(HistoryCheckerSelfTest, RejectsAnInsertThatShouldHaveFailedOnANewerKey) {
  const std::vector<TxnRecord> history = {
      committed(1, 0, 1, {put_op(0, "k", "theirs")}),
      ended(2, 0, End::kRolledBack, StatusCode::kOk, 1, {insert_op(0, "k", StatusCode::kOk, 1)})};
  EXPECT_TRUE(rejects(history, {{{"k", "theirs"}}}, "statement rule"));
}

// --- Commit outcomes (ADR-0001 steps 1-4) ---

// A lost insert race together with a stale read is CONFLICT, not CONSTRAINT.
TEST(HistoryCheckerSelfTest, RejectsConstraintWhenAnotherReadIsStale) {
  const std::vector<TxnRecord> history = {
      committed(1, 0, 1, {put_op(0, "a", "theirs"), put_op(0, "x", "theirs")}),
      ended(2, 0, End::kAborted, StatusCode::kConstraint, 1,
            {insert_op(0, "a", StatusCode::kOk, 0), get_op(0, "x", std::nullopt)})};
  EXPECT_TRUE(rejects(history, {{{"a", "theirs"}, {"x", "theirs"}}}, "give CONFLICT"));
}

TEST(HistoryCheckerSelfTest, RejectsConflictWhenOnlyAnInsertRaceWasLost) {
  const std::vector<TxnRecord> history = {
      committed(1, 0, 1, {put_op(0, "a", "theirs")}),
      ended(2, 0, End::kAborted, StatusCode::kConflict, 1, {insert_op(0, "a", StatusCode::kOk, 0)})};
  EXPECT_TRUE(rejects(history, {{{"a", "theirs"}}}, "give CONSTRAINT"));
}

// The raced key was inserted and deleted again by others: it is not live,
// so the answer is CONFLICT.
TEST(HistoryCheckerSelfTest, RejectsConstraintWhenTheRacedKeyIsDeletedAgain) {
  const std::vector<TxnRecord> history = {
      committed(1, 0, 1, {put_op(0, "a", "theirs")}),
      committed(2, 1, 2, {erase_op(0, "a")}),
      ended(3, 0, End::kAborted, StatusCode::kConstraint, 2, {insert_op(0, "a", StatusCode::kOk, 0)})};
  EXPECT_TRUE(rejects(history, {{}}, "give CONFLICT"));
}

// Two blind writes of the same key are serializable, but ADR-0001 step 3
// (first committer wins) rejects the second.
TEST(HistoryCheckerSelfTest, RejectsACommitThatStep3ForbidsEvenIfSerializable) {
  TxnRecord second = committed(2, 0, 2, {put_op(0, "x", "2")});
  second.newest_known = true;
  second.newest = 1;
  const std::vector<TxnRecord> history = {committed(1, 0, 1, {put_op(0, "x", "1")}), second};
  EXPECT_TRUE(rejects(history, {{{"x", "2"}}}, "give CONFLICT"));
}

TEST(HistoryCheckerSelfTest, RejectsAStaleSnapshotAtBegin) {
  TxnRecord late = ended(2, 0, End::kRolledBack, StatusCode::kOk, 1, {});
  late.begin_newest_known = true;
  late.begin_newest = 1;
  const std::vector<TxnRecord> history = {committed(1, 0, 1, {put_op(0, "x", "1")}), late};
  EXPECT_TRUE(rejects(history, {{{"x", "1"}}}, "not the newest commit"));
}

TEST(HistoryCheckerSelfTest, RejectsMisplacedCommits) {
  const TxnRecord base = committed(1, 0, 1, {put_op(0, "x", "1")});
  TxnRecord reader = committed(2, 1, kNoTimestamp, {get_op(0, "x", "1")});
  reader.serialized_at = 0;
  EXPECT_TRUE(rejects({base, reader}, {{{"x", "1"}}}, "serialized before its snapshot"));
  reader.serialized_at = 5;
  EXPECT_TRUE(rejects({base, reader}, {{{"x", "1"}}}, "placed after the last commit"));
  TxnRecord writer = committed(2, 1, kNoTimestamp, {put_op(0, "y", "1")});
  writer.serialized_at = 1;
  EXPECT_TRUE(rejects({base, writer}, {{{"x", "1"}}}, "committed writes without a CTS"));
  EXPECT_TRUE(rejects({base, committed(2, 1, 2, {get_op(0, "x", "1")})}, {{{"x", "1"}}},
                      "a CTS but no writes"));
}

// Scans see the transaction's own writes: an own delete hides a row and an
// own put shows one.
TEST(HistoryCheckerSelfTest, ScanReplayLaysOwnWritesOverTheState) {
  const TxnRecord base = committed(1, 0, 1, {put_op(0, "a", "1")});
  const std::vector<std::vector<ReferenceTable::Row>> final_rows = {{{"b", "2"}}};
  EXPECT_EQ(check_history(1,
                          {base, committed(2, 1, 2,
                                           {erase_op(0, "a"), put_op(0, "b", "2"),
                                            scan_op("a", "z", {{"b", "2"}})})},
                          final_rows),
            "");
  EXPECT_TRUE(rejects({base, committed(2, 1, 2,
                                       {erase_op(0, "a"), put_op(0, "b", "2"),
                                        scan_op("a", "z", {{"a", "1"}, {"b", "2"}})})},
                      final_rows, "T2 op 2"));
}

TEST(HistoryCheckerSelfTest, AcceptsASerialHistory) {
  const std::vector<TxnRecord> history = {
      committed(1, 0, 1, {get_op(0, "x", std::nullopt), put_op(0, "x", "1")}),
      committed(2, 1, 2, {get_op(0, "x", "1"), put_op(0, "x", "2")}),
  };
  EXPECT_EQ(check_history(1, history, {{{"x", "2"}}}), "");
}

}  // namespace
}  // namespace sqlite_mt
