#ifndef SQLITE_MT_TESTS_SUPPORT_HISTORY_H
#define SQLITE_MT_TESTS_SUPPORT_HISTORY_H

// History recorder types and serializability checker (roadmap M2-7,
// ADR-0001 "Why this is serializable", INV-04, docs/testing/strategy.md
// "History checking").
//
// A driver records every transaction: its snapshot, each operation with
// the result the engine returned, and how it ended. The checker then
// replays the history against the reference model:
//   - committed read-write transactions in commit-timestamp order, each on
//     the state after commits 1..CTS-1: every read result and statement
//     outcome must match (INV-04), and their writes build the next state;
//   - committed read-only transactions on the state after the commit the
//     engine serialized them at (their snapshot, or the commit point if
//     they observed newer state), with the same strict comparison;
//   - rolled-back and aborted transactions on the state at their snapshot
//     (snapshot consistency, FR-TX-03). An insert that failed may also
//     have seen a key committed after the snapshot (statement-time check
//     against the newest accepted version), so for these transactions a
//     failed insert is accepted if the key was live in the newest state
//     when the statement ran;
//   - commit timestamps are exactly 1..m, and the engine's final state
//     equals the state after commit m.
// A CONSTRAINT commit outcome must name a race the transaction lost: some
// key it inserted is live in the newest state at that moment.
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

  // The newest commit timestamp when the operation ran, if the driver knows
  // it (a single-threaded driver does; a multi-threaded one does not).
  bool newest_known = false;
  Timestamp newest = kNoTimestamp;
};

enum class End { kCommitted, kAborted, kRolledBack };

struct TxnRecord {
  int id = 0;
  Timestamp snapshot = kNoTimestamp;
  std::vector<Op> ops;
  End end = End::kRolledBack;
  StatusCode commit_code = StatusCode::kOk;  // for kAborted
  Timestamp cts = kNoTimestamp;              // committed read-write
  Timestamp serialized_at = kNoTimestamp;    // committed read-only: after this commit
  bool newest_known = false;                 // newest commit at the end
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

inline std::optional<std::string> lookup(const State& base, const Overlay& overlay, int table,
                                         const std::string& key) {
  const auto& own = overlay[static_cast<std::size_t>(table)];
  const auto it = own.find(key);
  if (it != own.end()) return it->second;
  return base[static_cast<std::size_t>(table)].get(key);
}

inline std::vector<ReferenceTable::Row> scan(const State& base, const Overlay& overlay, int table,
                                             const std::string& start, const std::string& end) {
  const KeyRange range{start, true, end};
  std::map<std::string, std::string> rows;
  for (const ReferenceTable::Row& row : base[static_cast<std::size_t>(table)].range(range)) {
    rows[row.first] = row.second;
  }
  for (const auto& own : overlay[static_cast<std::size_t>(table)]) {
    if (bytes_less(own.first, start) || !bytes_less(own.first, end)) continue;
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

enum class Mode {
  kStrict,   // serialized here: every result must match exactly
  kLenient,  // not serialized: a failed insert may have seen a newer key
};

// Replays `txn` on `base`. Returns "" or the first mismatch; on success
// `overlay` holds the transaction's net writes.
inline std::string replay(const TxnRecord& txn, const State& base, Mode mode,
                          const std::vector<State>& states, Overlay* overlay) {
  overlay->assign(base.size(), {});
  for (std::size_t i = 0; i < txn.ops.size(); ++i) {
    const Op& op = txn.ops[i];
    std::ostringstream where;
    where << "T" << txn.id << " op " << i << ": ";
    if (op.table < 0 || static_cast<std::size_t>(op.table) >= base.size()) {
      return where.str() + "bad table";
    }
    auto& own = (*overlay)[static_cast<std::size_t>(op.table)];
    switch (op.kind) {
      case OpKind::kGet: {
        const std::optional<std::string> expected = lookup(base, *overlay, op.table, op.key);
        if (op.got != expected) {
          return where.str() + "get(" + op.key + ") returned " + show(op.got) + ", expected " +
                 show(expected);
        }
        break;
      }
      case OpKind::kPut:
        own[op.key] = op.value;
        break;
      case OpKind::kErase:
        own[op.key] = std::nullopt;
        break;
      case OpKind::kInsert: {
        const bool live = lookup(base, *overlay, op.table, op.key).has_value();
        if (op.code == StatusCode::kOk) {
          if (live) return where.str() + "insert(" + op.key + ") succeeded on a live key";
          own[op.key] = op.value;
        } else if (op.code == StatusCode::kConstraint) {
          if (live) break;
          const auto staged = own.find(op.key);
          const bool own_live = staged != own.end() && staged->second.has_value();
          const bool newer_live =
              mode == Mode::kLenient && !own_live &&
              (!op.newest_known ||
               (op.newest < states.size() &&
                states[op.newest][static_cast<std::size_t>(op.table)].get(op.key).has_value()));
          if (!newer_live) return where.str() + "insert(" + op.key + ") failed on an absent key";
        } else {
          return where.str() + "insert(" + op.key + ") returned " + status_code_name(op.code);
        }
        break;
      }
      case OpKind::kScan: {
        if (op.more) return where.str() + "scan not complete in one batch";
        const std::vector<ReferenceTable::Row> expected =
            scan(base, *overlay, op.table, op.key, op.end);
        if (op.rows != expected) {
          return where.str() + "scan[" + op.key + "," + op.end + ") returned " + show(op.rows) +
                 ", expected " + show(expected);
        }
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

}  // namespace history_detail

// Checks a history recorded on fresh, empty tables. `final_rows[t]` is the
// engine's final content of table t (all rows, in key order). Returns ""
// if the history is serializable in commit-timestamp order, otherwise the
// first violation found.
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
  for (const TxnRecord* txn : by_cts) {
    if (txn->snapshot >= txn->cts) {
      std::ostringstream out;
      out << "T" << txn->id << ": snapshot " << txn->snapshot << " not before its CTS " << txn->cts;
      return out.str();
    }
    Overlay overlay;
    const std::string error = replay(*txn, states.back(), Mode::kStrict, states, &overlay);
    if (!error.empty()) return error + " (replayed at CTS " + std::to_string(txn->cts) + ")";
    if (!has_writes(overlay)) return "T" + std::to_string(txn->id) + ": a CTS but no writes";
    states.push_back(apply_writes(states.back(), overlay));
  }

  for (const TxnRecord& txn : txns) {
    if (txn.end == End::kCommitted && txn.cts != kNoTimestamp) continue;
    const std::string id = "T" + std::to_string(txn.id);
    const bool committed = txn.end == End::kCommitted;
    const Timestamp at = committed ? txn.serialized_at : txn.snapshot;
    if (committed && at < txn.snapshot) return id + ": serialized before its snapshot";
    if (at >= states.size()) return id + ": placed after the last commit";
    Overlay overlay;
    const std::string error =
        replay(txn, states[at], committed ? Mode::kStrict : Mode::kLenient, states, &overlay);
    if (!error.empty()) {
      return error + (committed ? " (read-only, replayed after commit " : " (replayed at its snapshot ") +
             std::to_string(at) + ")";
    }
    if (committed && has_writes(overlay)) return id + ": committed writes without a CTS";
    if (txn.end == End::kAborted && txn.commit_code == StatusCode::kConstraint && txn.newest_known) {
      // Some key it inserted (and still holds) is live at the commit attempt.
      bool lost_race = false;
      for (const Op& op : txn.ops) {
        if (op.kind != OpKind::kInsert || op.code != StatusCode::kOk) continue;
        const auto& own = overlay[static_cast<std::size_t>(op.table)];
        const auto staged = own.find(op.key);
        if (staged == own.end() || !staged->second.has_value()) continue;
        if (txn.newest < states.size() &&
            states[txn.newest][static_cast<std::size_t>(op.table)].get(op.key).has_value()) {
          lost_race = true;
        }
      }
      if (!lost_race) return id + ": CONSTRAINT at commit, but no key it inserted is live";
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
    out << "\n";
  }
  return out.str();
}

}  // namespace test_support
}  // namespace sqlite_mt

#endif  // SQLITE_MT_TESTS_SUPPORT_HISTORY_H
