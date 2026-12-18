#ifndef SQLITE_MT_TESTS_SUPPORT_HISTORY_H
#define SQLITE_MT_TESTS_SUPPORT_HISTORY_H

// History recorder types and serializability checker (roadmap M2-7,
// ADR-0001 "Why this is serializable", INV-04, docs/testing/strategy.md
// "History checking").
//
// A driver records every transaction: its snapshot, each operation with
// the result the engine returned, and how it ended. The checker replays
// the history against the reference model.
//
// Serializability (every history):
//   - committed read-write transactions in commit-timestamp order, each on
//     the state after commits 1..CTS-1: every read result and statement
//     outcome must match (INV-04), and their writes build the next state;
//   - committed read-only transactions on the state after the commit the
//     engine serialized them at, with the same strict comparison;
//   - rolled-back and aborted transactions: reads on the state at their
//     snapshot (snapshot consistency, FR-TX-03);
//   - commit timestamps are exactly 1..m, and the engine's final state
//     equals the state after commit m.
//
// The engine's contract, when the driver knows the newest commit at every
// step (a single-threaded driver does; a multi-threaded one cannot, and
// then only the serializability checks above apply, with any failed insert
// on a key absent at the snapshot accepted):
//   - a transaction's snapshot is the newest commit when it began (a client
//     sees its own earlier commits);
//   - every insert's statement outcome follows ADR-0001 "Insert uniqueness
//     at the statement", judged on the snapshot, the transaction's own
//     writes and the newest state when the statement ran;
//   - every commit outcome is predicted from ADR-0001 steps 1-4 on the
//     model: which reads, scans and writes are stale at the newest commit,
//     whether each failure concerns a key the transaction inserted, and
//     whether those keys are live. OK, CONFLICT and CONSTRAINT must match
//     exactly, as must the CTS and the serialization point.
//
// Scans are recorded only when they returned the whole range in one batch
// (`more` false); batching itself is covered by the M2-4 tests.

#include "core/status.h"
#include "storage/key_range.h"
#include "storage/timestamp.h"
#include "support/reference_model.h"

#include <algorithm>
#include <cstddef>
#include <map>
#include <optional>
#include <set>
#include <sstream>
#include <string>
#include <vector>

namespace sqlite_mt {
namespace test_support {

enum class OpKind { kGet, kPut, kErase, kInsert, kScan };

struct Op {
  OpKind kind = OpKind::kGet;
  int table = 0;
  std::string key;    // get, put, erase, insert; scan: range start (inclusive)
  std::string value;  // put, insert
  std::string end;    // scan: range end (exclusive)

  // What the engine returned.
  std::optional<std::string> got;         // get
  std::vector<ReferenceTable::Row> rows;  // scan
  bool more = false;                      // scan
  StatusCode code = StatusCode::kOk;      // insert

  // The newest commit timestamp when the operation ran, if known.
  bool newest_known = false;
  Timestamp newest = kNoTimestamp;
};

enum class End { kCommitted, kAborted, kRolledBack };

struct TxnRecord {
  int id = 0;
  Timestamp snapshot = kNoTimestamp;
  bool begin_newest_known = false;  // the newest commit when it began
  Timestamp begin_newest = kNoTimestamp;
  std::vector<Op> ops;
  End end = End::kRolledBack;
  StatusCode commit_code = StatusCode::kOk;  // for kAborted
  Timestamp cts = kNoTimestamp;              // committed read-write
  Timestamp serialized_at = kNoTimestamp;    // committed: after this commit
  bool newest_known = false;                 // the newest commit before commit()
  Timestamp newest = kNoTimestamp;
};

namespace history_detail {

using State = std::vector<ReferenceTable>;
using Overlay = std::vector<std::map<std::string, std::optional<std::string>>>;

inline std::string show(const std::optional<std::string>& value) {
  return value.has_value() ? "\"" + *value + "\"" : std::string("(absent)");
}

inline std::string show(const std::vector<ReferenceTable::Row>& rows) {
  std::string out = "{";
  for (const ReferenceTable::Row& row : rows) out += " " + row.first + "=" + row.second;
  return out + " }";
}

inline bool live(const State& state, int table, const std::string& key) {
  return state[static_cast<std::size_t>(table)].get(key).has_value();
}

inline std::optional<std::string> lookup(const State& base, const Overlay& overlay, int table,
                                         const std::string& key) {
  const auto& own = overlay[static_cast<std::size_t>(table)];
  const auto it = own.find(key);
  if (it != own.end()) return it->second;
  return base[static_cast<std::size_t>(table)].get(key);
}

inline bool in_range(const std::string& key, const std::string& start, const std::string& end) {
  return !bytes_less(key, start) && bytes_less(key, end);
}

inline std::vector<ReferenceTable::Row> scan(const State& base, const Overlay& overlay, int table,
                                             const std::string& start, const std::string& end) {
  std::map<std::string, std::string> rows;
  for (const ReferenceTable::Row& row :
       base[static_cast<std::size_t>(table)].range(KeyRange{start, true, end})) {
    rows[row.first] = row.second;
  }
  for (const auto& own : overlay[static_cast<std::size_t>(table)]) {
    if (!in_range(own.first, start, end)) continue;
    if (own.second.has_value()) {
      rows[own.first] = *own.second;
    } else {
      rows.erase(own.first);
    }
  }
  std::vector<ReferenceTable::Row> out(rows.begin(), rows.end());
  std::sort(out.begin(), out.end(), [](const ReferenceTable::Row& a, const ReferenceTable::Row& b) {
    return bytes_less(a.first, b.first);
  });
  return out;
}

// What the engine records for validation, as the model sees it.
struct ReadEntry {
  int table;
  std::string key;
  bool found;       // a live version was seen
  Timestamp since;  // the state it was seen in (snapshot, or newest for a failed insert)
};

struct ScanEntry {
  int table;
  std::string start;
  std::string end;
};

struct Replayed {
  Overlay overlay;                            // net writes
  std::vector<std::set<std::string>> inserts;  // keys inserted and not deleted since
  std::vector<ReadEntry> reads;
  std::vector<ScanEntry> scans;
  bool observed_beyond_snapshot = false;
};

enum class Mode {
  kStrict,   // serialized at `base`: every result must match exactly
  kSnapshot  // not serialized: reads must match the snapshot (`base`)
};

inline const char* code_name(StatusCode code) { return status_code_name(code); }

// Replays `txn` with reads compared on `base`. Returns "" or the first
// mismatch; fills `out` with what the engine recorded.
inline std::string replay(const TxnRecord& txn, const State& base, Mode mode,
                          const std::vector<State>& states, Replayed* out) {
  out->overlay.assign(base.size(), {});
  out->inserts.assign(base.size(), {});
  out->reads.clear();
  out->scans.clear();
  out->observed_beyond_snapshot = false;
  const State& at_snapshot = states[txn.snapshot];

  for (std::size_t i = 0; i < txn.ops.size(); ++i) {
    const Op& op = txn.ops[i];
    std::ostringstream where;
    where << "T" << txn.id << " op " << i << ": ";
    if (op.table < 0 || static_cast<std::size_t>(op.table) >= base.size()) {
      return where.str() + "bad table";
    }
    const auto t = static_cast<std::size_t>(op.table);
    auto& own = out->overlay[t];
    switch (op.kind) {
      case OpKind::kGet: {
        const std::optional<std::string> expected = lookup(base, out->overlay, op.table, op.key);
        if (op.got != expected) {
          return where.str() + "get(" + op.key + ") returned " + show(op.got) + ", expected " +
                 show(expected);
        }
        if (own.find(op.key) == own.end()) {
          out->reads.push_back(ReadEntry{op.table, op.key, live(at_snapshot, op.table, op.key),
                                         txn.snapshot});
        }
        break;
      }
      case OpKind::kPut:
        own[op.key] = op.value;
        break;
      case OpKind::kErase:
        own[op.key] = std::nullopt;
        out->inserts[t].erase(op.key);
        break;
      case OpKind::kInsert: {
        if (op.code != StatusCode::kOk && op.code != StatusCode::kConstraint) {
          return where.str() + "insert(" + op.key + ") returned " + code_name(op.code);
        }
        const auto staged = own.find(op.key);
        const bool staged_exists = staged != own.end();
        const bool staged_live = staged_exists && staged->second.has_value();
        const bool committed_at_snapshot = live(at_snapshot, op.table, op.key);

        // Serializability: consistent with the state the transaction is
        // judged on.
        const bool live_in_base = lookup(base, out->overlay, op.table, op.key).has_value();
        if (op.code == StatusCode::kOk && live_in_base) {
          return where.str() + "insert(" + op.key + ") succeeded on a live key";
        }
        if (op.code == StatusCode::kConstraint && !live_in_base && mode == Mode::kStrict) {
          return where.str() + "insert(" + op.key + ") failed on an absent key";
        }

        // The statement-time rule (ADR-0001), when the newest state is known.
        bool newer_live = false;
        if (op.newest_known) {
          if (op.newest >= states.size()) return where.str() + "newest commit unknown to the checker";
          newer_live = live(states[op.newest], op.table, op.key);
          const bool replacement = staged_exists && !staged_live && committed_at_snapshot;
          const bool fails = staged_live || (!replacement && (committed_at_snapshot || newer_live));
          const StatusCode expected = fails ? StatusCode::kConstraint : StatusCode::kOk;
          if (op.code != expected) {
            return where.str() + "insert(" + op.key + ") returned " + code_name(op.code) +
                   ", the statement rule gives " + code_name(expected);
          }
        }

        // What the engine records.
        if (op.code == StatusCode::kOk) {
          const bool replacement = staged_exists && committed_at_snapshot;
          own[op.key] = op.value;
          if (!replacement) {
            out->reads.push_back(ReadEntry{op.table, op.key, false, txn.snapshot});
            out->inserts[t].insert(op.key);
          }
        } else if (!staged_live) {
          if (committed_at_snapshot) {
            out->reads.push_back(ReadEntry{op.table, op.key, true, txn.snapshot});
          } else {
            out->reads.push_back(ReadEntry{op.table, op.key, true, op.newest});
            out->observed_beyond_snapshot = true;
          }
        }
        break;
      }
      case OpKind::kScan: {
        if (op.more) return where.str() + "scan not complete in one batch";
        const std::vector<ReferenceTable::Row> expected =
            scan(base, out->overlay, op.table, op.key, op.end);
        if (op.rows != expected) {
          return where.str() + "scan[" + op.key + "," + op.end + ") returned " + show(op.rows) +
                 ", expected " + show(expected);
        }
        out->scans.push_back(ScanEntry{op.table, op.key, op.end});
        break;
      }
    }
  }
  return "";
}

inline bool has_writes(const Overlay& overlay) {
  for (const auto& own : overlay) {
    if (!own.empty()) return true;
  }
  return false;
}

inline State apply_writes(const State& base, const Overlay& overlay) {
  State next = base;
  for (std::size_t t = 0; t < overlay.size(); ++t) {
    for (const auto& write : overlay[t]) {
      if (write.second.has_value()) {
        next[t].put(write.first, *write.second);
      } else {
        next[t].erase(write.first);
      }
    }
  }
  return next;
}

// The commit outcome ADR-0001 prescribes for `txn`, given the newest
// commit N before its commit() and the writes of every commit.
struct Prediction {
  StatusCode code = StatusCode::kOk;
  Timestamp cts = kNoTimestamp;
  Timestamp serialized_at = kNoTimestamp;
};

inline Prediction predict_commit(const TxnRecord& txn, const Replayed& replayed,
                                 const std::vector<State>& states,
                                 const std::vector<Overlay>& writes_by_cts) {
  const Timestamp snapshot = txn.snapshot;
  const Timestamp newest = txn.newest;
  const State& now = states[newest];
  auto written = [&](int table, const std::string& key, Timestamp after) {
    for (Timestamp c = after + 1; c <= newest; ++c) {
      const auto& writes = writes_by_cts[c][static_cast<std::size_t>(table)];
      if (writes.find(key) != writes.end()) return true;
    }
    return false;
  };

  Prediction p;
  const bool writes = has_writes(replayed.overlay);
  if (!writes && !replayed.observed_beyond_snapshot) {
    p.serialized_at = snapshot;  // read-only: no validation
    return p;
  }

  bool other_failure = false;
  std::vector<std::pair<int, std::string>> insert_failures;
  auto fail = [&](int table, const std::string& key) {
    if (replayed.inserts[static_cast<std::size_t>(table)].count(key) != 0) {
      insert_failures.emplace_back(table, key);
    } else {
      other_failure = true;
    }
  };
  // Step 1: reads.
  for (const ReadEntry& read : replayed.reads) {
    const bool stale = read.found ? written(read.table, read.key, read.since)
                                  : live(now, read.table, read.key);
    if (stale) fail(read.table, read.key);
  }
  // Step 2: scans, own written keys removed from both sides.
  for (const ScanEntry& scan_entry : replayed.scans) {
    const auto t = static_cast<std::size_t>(scan_entry.table);
    std::set<std::string> keys;
    const KeyRange range{scan_entry.start, true, scan_entry.end};
    for (const auto& row : states[snapshot][t].range(range)) keys.insert(row.first);
    for (const auto& row : now[t].range(range)) keys.insert(row.first);
    for (const std::string& key : keys) {
      if (replayed.overlay[t].count(key) != 0) continue;
      const bool before = live(states[snapshot], scan_entry.table, key);
      const bool after = live(now, scan_entry.table, key);
      if (before != after || (before && written(scan_entry.table, key, snapshot))) {
        other_failure = true;
      }
    }
  }
  // Step 3: writes.
  for (std::size_t t = 0; t < replayed.overlay.size(); ++t) {
    for (const auto& write : replayed.overlay[t]) {
      if (written(static_cast<int>(t), write.first, snapshot)) fail(static_cast<int>(t), write.first);
    }
  }
  // Step 4: classify.
  if (other_failure) {
    p.code = StatusCode::kConflict;
    return p;
  }
  if (!insert_failures.empty()) {
    p.code = StatusCode::kConstraint;
    for (const auto& failure : insert_failures) {
      if (!live(now, failure.first, failure.second)) p.code = StatusCode::kConflict;
    }
    return p;
  }
  if (writes) {
    p.cts = newest + 1;
    p.serialized_at = newest + 1;
  } else {
    p.serialized_at = newest;  // read-only, validated at the commit point
  }
  return p;
}

}  // namespace history_detail

// Checks a history recorded on fresh, empty tables. `final_rows[t]` is the
// engine's final content of table t (all rows, in key order). Returns ""
// or the first violation found.
inline std::string check_history(std::size_t table_count, const std::vector<TxnRecord>& txns,
                                 const std::vector<std::vector<ReferenceTable::Row>>& final_rows) {
  using namespace history_detail;

  // Commit timestamps must be exactly 1..m.
  std::vector<const TxnRecord*> by_cts;
  for (const TxnRecord& txn : txns) {
    if (txn.end == End::kCommitted && txn.cts != kNoTimestamp) by_cts.push_back(&txn);
  }
  std::sort(by_cts.begin(), by_cts.end(),
            [](const TxnRecord* a, const TxnRecord* b) { return a->cts < b->cts; });
  for (std::size_t i = 0; i < by_cts.size(); ++i) {
    if (by_cts[i]->cts != i + 1) {
      std::ostringstream out;
      out << "commit timestamps are not 1..m: T" << by_cts[i]->id << " has CTS " << by_cts[i]->cts
          << " at position " << i + 1;
      return out.str();
    }
  }

  // Serial replay in CTS order builds states[0..m].
  std::vector<State> states(1, State(table_count));
  std::vector<Overlay> writes_by_cts(1, Overlay(table_count));
  for (const TxnRecord* txn : by_cts) {
    const std::string id = "T" + std::to_string(txn->id);
    if (txn->snapshot >= txn->cts) {
      return id + ": snapshot " + std::to_string(txn->snapshot) + " not before its CTS " +
             std::to_string(txn->cts);
    }
    if (txn->serialized_at != txn->cts) return id + ": serialization point is not its CTS";
    Replayed replayed;
    const std::string error = replay(*txn, states.back(), Mode::kStrict, states, &replayed);
    if (!error.empty()) return error + " (replayed at CTS " + std::to_string(txn->cts) + ")";
    if (!has_writes(replayed.overlay)) return id + ": a CTS but no writes";
    states.push_back(apply_writes(states.back(), replayed.overlay));
    writes_by_cts.push_back(replayed.overlay);
  }

  for (const TxnRecord& txn : txns) {
    const std::string id = "T" + std::to_string(txn.id);
    if (txn.snapshot >= states.size()) return id + ": snapshot after the last commit";
    if (txn.begin_newest_known && txn.snapshot != txn.begin_newest) {
      return id + ": snapshot " + std::to_string(txn.snapshot) + " is not the newest commit " +
             std::to_string(txn.begin_newest) + " at begin";
    }
    const bool committed = txn.end == End::kCommitted;
    const bool read_write = committed && txn.cts != kNoTimestamp;
    Replayed replayed;
    if (read_write) {
      replay(txn, states[txn.cts - 1], Mode::kStrict, states, &replayed);  // checked above
    } else {
      const Timestamp at = committed ? txn.serialized_at : txn.snapshot;
      if (committed && at < txn.snapshot) return id + ": serialized before its snapshot";
      if (at >= states.size()) return id + ": placed after the last commit";
      const std::string error =
          replay(txn, states[at], committed ? Mode::kStrict : Mode::kSnapshot, states, &replayed);
      if (!error.empty()) {
        return error + (committed ? " (read-only, replayed after commit " : " (replayed at its snapshot ") +
               std::to_string(at) + ")";
      }
      if (committed && has_writes(replayed.overlay)) return id + ": committed writes without a CTS";
    }

    if (txn.end == End::kRolledBack || !txn.newest_known) continue;
    if (txn.newest >= states.size()) return id + ": newest commit unknown to the checker";
    const Prediction p = predict_commit(txn, replayed, states, writes_by_cts);
    const StatusCode actual = committed ? StatusCode::kOk : txn.commit_code;
    if (actual != p.code) {
      return id + ": commit returned " + code_name(actual) + ", ADR-0001 steps 1-4 give " +
             code_name(p.code);
    }
    if (committed && (txn.cts != p.cts || txn.serialized_at != p.serialized_at)) {
      std::ostringstream out;
      out << id << ": committed with CTS " << txn.cts << " at " << txn.serialized_at
          << ", expected CTS " << p.cts << " at " << p.serialized_at;
      return out.str();
    }
  }

  // The engine ends in the state after the last commit.
  for (std::size_t t = 0; t < table_count; ++t) {
    const std::vector<ReferenceTable::Row> expected = states.back()[t].range(KeyRange{});
    if (final_rows[t] != expected) {
      return "final table " + std::to_string(t) + " is " + show(final_rows[t]) + ", expected " +
             show(expected);
    }
  }
  return "";
}

// A readable dump of a history, for failure messages.
inline std::string describe_history(const std::vector<TxnRecord>& txns) {
  std::ostringstream out;
  for (const TxnRecord& txn : txns) {
    out << "T" << txn.id << " snapshot " << txn.snapshot << ":";
    for (const Op& op : txn.ops) {
      out << " ";
      switch (op.kind) {
        case OpKind::kGet:
          out << "get(" << op.table << "," << op.key << ")=" << history_detail::show(op.got);
          break;
        case OpKind::kPut:
          out << "put(" << op.table << "," << op.key << "," << op.value << ")";
          break;
        case OpKind::kErase:
          out << "erase(" << op.table << "," << op.key << ")";
          break;
        case OpKind::kInsert:
          out << "insert(" << op.table << "," << op.key << "," << op.value
              << ")=" << status_code_name(op.code);
          break;
        case OpKind::kScan:
          out << "scan(" << op.table << ",[" << op.key << "," << op.end << "))="
              << history_detail::show(op.rows);
          break;
      }
      if (op.newest_known) out << "@" << op.newest;
    }
    switch (txn.end) {
      case End::kCommitted:
        out << " -> committed";
        if (txn.cts != kNoTimestamp) {
          out << " CTS " << txn.cts;
        } else {
          out << " read-only at " << txn.serialized_at;
        }
        break;
      case End::kAborted:
        out << " -> " << status_code_name(txn.commit_code);
        break;
      case End::kRolledBack:
        out << " -> rolled back";
        break;
    }
    if (txn.newest_known) out << " (newest " << txn.newest << ")";
    out << "\n";
  }
  return out.str();
}

}  // namespace test_support
}  // namespace sqlite_mt

#endif  // SQLITE_MT_TESTS_SUPPORT_HISTORY_H
