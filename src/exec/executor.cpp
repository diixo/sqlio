#include "exec/executor.h"

#include "catalog/catalog.h"
#include "schema/table_schema.h"
#include "exec/planner.h"
#include "format/compare.h"
#include "format/database_header.h"
#include "format/sqlite_codec.h"
#include "sql/value.h"
#include "storage/key_range.h"
#include "storage/rowid.h"

#include <algorithm>
#include <cstddef>
#include <limits>
#include <optional>
#include <string>
#include <utility>

namespace sqlio {
namespace exec {
namespace {

using sql::ExprId;

constexpr Status kMismatch(StatusCode::kMismatch, "datatype mismatch");
constexpr Status kInterrupted(StatusCode::kInterrupted, "interrupted");
constexpr Status kUtf16(StatusCode::kUnsupported, "SQL on a UTF-16 database is not supported");
constexpr Status kSchemaRowid(StatusCode::kUnsupported, "the rowids of sqlite_schema are not kept");
constexpr Status kDefaultColumn(StatusCode::kUnsupported, "a row without a value for a column with a DEFAULT");
constexpr Status kNoRows(StatusCode::kMisuse, "the table has no rows to read");
constexpr std::size_t kBatch = 64;

Status check_interrupt(const Context& c) {
  if (c.interrupted != nullptr && c.interrupted->load(std::memory_order_acquire)) return kInterrupted;
  return Status::Ok();
}

// OP_MustBeInt: the value as an integer after NUMERIC affinity, if it is one.
std::optional<std::int64_t> must_be_int(Value v) {
  v = sql::apply_column_affinity(std::move(v), sql::Affinity::kInteger);
  if (v.type != Value::Type::kInteger) return std::nullopt;
  return v.integer;
}

// The table's rows, as the transaction sees them: what the statement's
// table needs to be read and written.
struct TableRows {
  const sql::BindTable* table = nullptr;
  VersionedTable* rows = nullptr;  // nullptr for sqlite_schema
  std::uint32_t schema_format = 4;
};

Result<TableRows> open_rows(const Context& c, const sql::BindTable& table) {
  TableRows t;
  t.table = &table;
  if (c.db->text_encoding() != 1) return kUtf16;
  t.schema_format = c.db->schema_format();
  if (table.schema_table) return t;
  if (c.resolved != nullptr) {
    for (const ResolvedTable& r : *c.resolved) {
      if (r.entry.name != table.name) continue;
      if (r.table == nullptr) return r.table_status;
      t.rows = r.table;
      return t;
    }
  }
  Result<std::optional<ResolvedTable>> resolved = c.db->resolve_table(*c.txn, table.name);
  if (!resolved.ok()) return resolved.status();
  if (!resolved.value()) return kNoRows;
  if (resolved.value()->table == nullptr) return resolved.value()->table_status;
  t.rows = resolved.value()->table;
  return t;
}

// A stored row as the statement sees it: columns past the record's end are
// NULL, the INTEGER PRIMARY KEY is the rowid, a REAL column's integers
// read as REAL (OP_RealAffinity). The record is decoded into the row's own
// vector (its memory reused from row to row); a column `wanted` marks false
// is left NULL without being built (M4.5-6), every check still made.
Status decode_row(const sql::BindTable& table, std::int64_t rowid, const std::string& record, Row* row,
                  const std::vector<bool>* wanted = nullptr) {
  std::vector<Value>& columns = row->columns;
  const Status decoded = sqlite_format::decode_record_into(reinterpret_cast<const std::uint8_t*>(record.data()),
                                                           record.size(), &columns, wanted);
  if (!decoded.ok()) return decoded;
  row->rowid = rowid;
  for (std::size_t j = columns.size(); j < table.columns.size(); ++j) {
    if (static_cast<std::int32_t>(j) != table.rowid_alias && table.columns[j].has_default) {
      return kDefaultColumn;  // added by ALTER TABLE ... DEFAULT
    }
  }
  columns.resize(table.columns.size(), Value::null());
  for (std::size_t j = 0; j < table.columns.size(); ++j) {
    if (static_cast<std::int32_t>(j) == table.rowid_alias) {
      columns[j] = Value::of_integer(rowid);
    } else if (table.columns[j].affinity == sql::Affinity::kReal && columns[j].type == Value::Type::kInteger) {
      columns[j] = Value::of_real(static_cast<double>(columns[j].integer));
    }
  }
  return Status::Ok();
}

// The columns of a table with `count` columns that the statement's
// expressions read, and those a `*` gave (M4.5-6). More than needed is
// harmless: an expression of another clause, or of a SELECT's other table.
std::vector<bool> used_columns(const sql::BoundStatement& bound, std::size_t count) {
  std::vector<bool> used(count, false);
  const auto mark = [&](std::int32_t column) {
    if (column >= 0 && static_cast<std::size_t>(column) < count) used[static_cast<std::size_t>(column)] = true;
  };
  for (const sql::BoundExpr& e : bound.exprs) {
    if (e.ref == sql::Ref::kColumn || e.ref == sql::Ref::kRowid) mark(e.column);
  }
  for (const std::vector<sql::ResultItem>* results : {&bound.select.results, &bound.insert.select.results}) {
    for (const sql::ResultItem& item : *results) {
      if (item.expr == sql::kNoExpr) mark(item.column);
    }
  }
  return used;
}

// The record of a row: each column with its affinity, the INTEGER PRIMARY
// KEY as NULL (its value is the rowid).
std::string encode_row(const TableRows& t, std::vector<Value> columns) {
  for (std::size_t j = 0; j < columns.size(); ++j) {
    if (static_cast<std::int32_t>(j) == t.table->rowid_alias) {
      columns[j] = Value::null();
    } else {
      columns[j] = sql::apply_column_affinity(std::move(columns[j]), t.table->columns[j].affinity);
    }
  }
  return sqlite_format::encode_record(columns, t.schema_format);
}

// The rows of an access path, one at a time: a point is a read, a range a
// scan in batches (each validated, ADR-0001); sqlite_schema's from the
// catalog.
class Scanner {
 public:
  // `wanted`: the columns decoded (all if null); it must outlive the scanner.
  Scanner(const Context& c, const TableRows& t, const Access& access, const std::vector<bool>* wanted,
          ScanOrder order = ScanOrder::kAscending, std::int64_t limit = -1)
      : c_(c), t_(t), access_(access), wanted_(wanted) {
    if (access.all()) {
      range_ = KeyRange::all();
    } else {
      range_.start = encode_rowid(access.low);
      if (access.high != std::numeric_limits<std::int64_t>::max()) range_.end = encode_rowid(access.high + 1);
    }
    range_.reverse = order == ScanOrder::kDescending;
    if (range_.reverse && limit > 0 && limit < static_cast<std::int64_t>(kBatch)) {
      batch_size_ = static_cast<std::size_t>(limit);
    }
  }

  // The next row: true, or false at the end.
  Result<bool> next(Row* row) {
    // A ROLLBACK that kept reads since the batch came: its unread rows may hold
    // the transaction's own writes. Drop them and read the snapshot on from
    // right after the last row returned, as SQLite re-seeks its cursor in the
    // rolled-back tree (sqlite3BtreeTripAllCursors; M5-6).
    if (cursor_ && cursor_->rollbacks() != rollbacks_seen_) {
      rollbacks_seen_ = cursor_->rollbacks();
      rows_.clear();
      index_ = 0;
      done_ = false;
      cursor_->restart(last_key_ ? range_.resume_after(*last_key_) : range_);
    }
    for (;;) {
      if (index_ < rows_.size()) {
        const VersionedTable::Row& r = rows_[index_++];
        last_key_ = r.key;
        if (t_.rows == nullptr) {
          const Result<catalog::CatalogEntry> entry = catalog::decode_entry(r.value);
          if (!entry.ok()) return entry.status();
          schema_row(entry.value(), row);
          return true;
        }
        const Result<std::int64_t> rowid = decode_rowid(r.key);
        if (!rowid.ok()) return rowid.status();
        const Status decoded = decode_row(*t_.table, rowid.value(), r.value, row, wanted_);
        if (!decoded.ok()) return decoded;
        return true;
      }
      if (done_ || access_.empty) return false;
      const Status loaded = load();
      if (!loaded.ok()) return loaded;
    }
  }

 private:
  Status load() {
    rows_.clear();
    index_ = 0;
    if (t_.rows == nullptr) {  // sqlite_schema: the catalog's entries
      Result<catalog::Catalog*> catalog = c_.db->catalog();
      if (!catalog.ok()) return catalog.status();
      catalog_ = catalog.value();
      return scan_batch(catalog_->table());
    }
    if (access_.low == access_.high) {  // a point: one read
      done_ = true;
      const std::string key = encode_rowid(access_.low);
      Result<Lookup> found = c_.txn->get(*t_.rows, key);
      if (!found.ok()) return found.status();
      if (found.value().found) rows_.push_back(VersionedTable::Row{key, std::move(found.value().value), 0});
      return Status::Ok();
    }
    return scan_batch(*t_.rows);
  }

  // A batch through a cursor (ADR-0001 "Statements and cursors"): each
  // batch is validated like a scan, and a SELECT still reading when its
  // transaction commits goes on with the state at the commit point.
  Status scan_batch(VersionedTable& table) {
    if (!cursor_) {
      Result<std::unique_ptr<Cursor>> opened = c_.txn->open_cursor(table, range_);
      if (!opened.ok()) return opened.status();
      cursor_ = std::move(opened).value();
    }
    Result<VersionedTable::ScanBatch> batch = cursor_->next(batch_size_);
    if (!batch.ok()) return batch.status();
    rows_ = std::move(batch.value().rows);
    if (!batch.value().more) done_ = true;
    return Status::Ok();
  }

  void schema_row(const catalog::CatalogEntry& e, Row* row) const {
    std::int64_t root = e.root_page;
    if (root == 0) root = catalog_->created_root(e.object_id).value_or(0);
    row->rowid = 0;
    row->columns = {Value::of_text(e.type), Value::of_text(e.name), Value::of_text(e.table_name),
                    Value::of_integer(root), e.sql.empty() ? Value::null() : Value::of_text(e.sql)};
  }

  const Context& c_;
  const TableRows& t_;
  Access access_;
  const std::vector<bool>* wanted_;
  KeyRange range_;
  std::optional<std::string> last_key_;  // the key of the last row returned
  std::uint64_t rollbacks_seen_ = 0;     // cursor_->rollbacks() when the batch came
  std::size_t batch_size_ = kBatch;
  catalog::Catalog* catalog_ = nullptr;
  std::unique_ptr<Cursor> cursor_;
  std::vector<VersionedTable::Row> rows_;
  std::size_t index_ = 0;
  bool done_ = false;
};

// What a statement buffers, against Context::max_result_buffer.
class Buffered {
 public:
  explicit Buffered(const Context& c) : limit_(std::max(c.max_result_buffer, c.max_value_size)) {}
  // Counts `bytes` more; kResultBufferFull past the limit.
  Status add(std::uint64_t bytes) {
    used_ += bytes;
    return used_ > limit_ ? kResultBufferFull : Status::Ok();
  }
  void remove(std::uint64_t bytes) { used_ -= std::min(bytes, used_); }

  static std::uint64_t of(const std::vector<Value>& values) {
    std::uint64_t n = 0;
    for (const Value& v : values) n += 16 + v.bytes.size();
    return n;
  }

 private:
  std::uint64_t limit_;
  std::uint64_t used_ = 0;
};

const std::vector<Value>& no_parameters() {
  static const std::vector<Value> none;
  return none;
}

// --- SELECT -----------------------------------------------------------------------------------

class SelectQuery final : public Query {
 public:
  // `defer`: with a LIMIT, a sorted row's result columns wait until its
  // keys show it is kept (pDeferredRowLoad). Not for the rows of an INSERT
  // whose columns are in the table's order (dest.iSdst preset): SQLite
  // computes their results first.
  SelectQuery(const Context& c, const sql::BoundSelect& select, bool defer = true)
      : c_(c),
        select_(select),
        defer_(defer),
        evaluator_(*c.statement, *c.bound, c.parameters != nullptr ? *c.parameters : no_parameters(), &select.results),
        buffered_(c) {
    evaluator_.set_max_value_size(c.max_value_size);
    evaluator_.set_nondeterministic_flag(c.nondeterministic);
  }

  Status start() {
    // computeLimitRegisters: LIMIT then OFFSET, before any row.
    if (select_.limit != sql::kNoExpr) {
      Result<Value> v = evaluator_.evaluate(select_.limit, nullptr);
      if (!v.ok()) return v.status();
      const std::optional<std::int64_t> n = must_be_int(std::move(v).value());
      if (!n) return kMismatch;
      limit_ = *n;  // negative: none
      if (limit_ == 0) return Status::Ok();  // LIMIT 0 ends there: no OFFSET, no reading
    }
    if (select_.offset != sql::kNoExpr) {
      Result<Value> v = evaluator_.evaluate(select_.offset, nullptr);
      if (!v.ok()) return v.status();
      const std::optional<std::int64_t> n = must_be_int(std::move(v).value());
      if (!n) return kMismatch;
      offset_ = *n;  // negative: as 0
    }
    ScanOrder order = ScanOrder::kNone;
    if (select_.table) {
      for (const sql::BoundExpr& b : c_.bound->exprs) {
        if (select_.table->schema_table && b.ref == sql::Ref::kRowid) return kSchemaRowid;
      }
      Result<TableRows> t = open_rows(c_, *select_.table);
      if (!t.ok()) return t.status();
      table_ = t.value();
      const Result<Access> access = plan_access(*c_.statement, *c_.bound, &select_.results, select_.where, evaluator_);
      if (!access.ok()) return access.status();
      wanted_ = used_columns(*c_.bound, select_.table->columns.size());
      // sqlite_schema's entries are not read in rowid order: always sorted.
      if (!select_.order_by.empty() && !select_.table->schema_table) {
        order = scan_order(*c_.statement, *c_.bound, *select_.table, select_.results, select_.where,
                           select_.order_by, access.value());
      }
      // A filter or OFFSET may need many visits even for LIMIT 1. Keep
      // normal batches then, so skipped rows do not each cause a re-seek.
      const auto take = select_.where == sql::kNoExpr && offset_ <= 0 ? limit_ : -1;
      scanner_ = std::make_unique<Scanner>(c_, table_, access.value(), &wanted_, order, take);
    } else {
      order = ScanOrder::kAscending;  // no FROM: one row, its ORDER BY never evaluated (nOBSat)
    }
    if (select_.order_by.empty() || order != ScanOrder::kNone) return Status::Ok();
    return sort();
  }

  Result<bool> next(std::vector<Value>* out) override {
    if (sorted_) {
      for (;;) {
        if (limit_ == 0 || index_ >= rows_.size()) return false;
        Sorted& s = rows_[index_++];
        if (offset_ > 0) {
          --offset_;
          continue;
        }
        if (limit_ > 0) --limit_;
        *out = std::move(s.values);
        return true;
      }
    }
    for (;;) {
      if (limit_ == 0) return false;
      Row& row = row_;  // its memory reused from row to row
      Result<bool> found = next_row(&row);
      if (!found.ok()) return found.status();
      if (!found.value()) return false;
      if (offset_ > 0) {  // codeOffset: before the result is computed
        --offset_;
        continue;
      }
      const Status computed = results(row, out);
      if (!computed.ok()) return computed;
      // A COMMIT before the next step must not extend the cursor over
      // rows this statement can no longer return.
      if (limit_ > 0 && --limit_ == 0) scanner_.reset();
      return true;
    }
  }

 private:
  struct Sorted {
    std::vector<Value> keys;
    std::vector<Value> values;
    std::uint64_t sequence = 0;  // the order it was read in (OP_Sequence)
  };

  // The next row that passes WHERE.
  Result<bool> next_row(Row* row) {
    for (;;) {
      const Status interrupted = check_interrupt(c_);
      if (!interrupted.ok()) return interrupted;
      if (!scanner_) {  // no FROM: one row, if WHERE lets it
        if (single_done_) return false;
        single_done_ = true;
      } else {
        Result<bool> found = scanner_->next(row);
        if (!found.ok() || !found.value()) return found;
      }
      if (select_.where == sql::kNoExpr) return true;
      Result<bool> keep = evaluator_.test(select_.where, scanner_ ? row : nullptr);
      if (!keep.ok()) return keep.status();
      if (keep.value()) return true;
    }
  }

  Status results(const Row& row, std::vector<Value>* out) {
    out->clear();
    for (const sql::ResultItem& item : select_.results) {
      Result<Value> v = evaluator_.result(item, scanner_ ? &row : nullptr);
      if (!v.ok()) return v.status();
      out->push_back(std::move(v).value());
    }
    return Status::Ok();
  }

  // pushOntoSorter: each row's ORDER BY keys first (a term naming a result
  // column computes that column), then, with a LIMIT, a row whose keys do
  // not come before the last of the LIMIT+OFFSET rows kept so far is passed
  // over before its other result columns are computed (OP_IdxLE: a tie is
  // passed over too); otherwise the result is computed and the row kept,
  // the last one dropped if there are too many. Then sorted; ties keep the
  // order rows were read in.
  Status sort() {
    // OP_OffsetLimit: LIMIT plus a positive OFFSET; none for a negative
    // LIMIT or an overflowing sum.
    std::int64_t keep = -1;
    if (limit_ > 0) {
      keep = limit_;
      if (offset_ > 0 && keep > std::numeric_limits<std::int64_t>::max() - offset_) {
        keep = -1;
      } else if (offset_ > 0) {
        keep += offset_;
      }
    }
    const bool deferred = defer_ && select_.limit != sql::kNoExpr;  // p->iLimit, nPrefixReg > 0
    const auto later = [this](const Sorted& a, const Sorted& b) {  // a after b
      const int c = compare_keys(a.keys, b.keys);
      return c != 0 ? c > 0 : a.sequence > b.sequence;
    };
    // With a LIMIT, a max-heap of the rows kept: the last one on top.
    const auto heap_order = [&later](const Sorted& a, const Sorted& b) { return later(b, a); };
    std::uint64_t sequence = 0;
    Row row;  // its memory reused from row to row
    for (;;) {
      Result<bool> found = next_row(&row);
      if (!found.ok()) return found.status();
      if (!found.value()) break;
      Sorted s;
      s.sequence = sequence++;
      std::vector<std::optional<Value>> computed(select_.results.size());
      if (!deferred) {  // the result first (innerLoopLoadRow), then the keys
        for (std::size_t r = 0; r < select_.results.size(); ++r) {
          Result<Value> v = evaluator_.result(select_.results[r], scanner_ ? &row : nullptr);
          if (!v.ok()) return v.status();
          computed[r] = std::move(v).value();
        }
      }
      for (const sql::OrderItem& item : select_.order_by) {
        if (item.result >= 0) {
          const auto r = static_cast<std::size_t>(item.result);
          if (!computed[r]) {
            Result<Value> v = evaluator_.result(select_.results[r], scanner_ ? &row : nullptr);
            if (!v.ok()) return v.status();
            computed[r] = std::move(v).value();
          }
          s.keys.push_back(*computed[r]);
          continue;
        }
        Result<Value> v = evaluator_.evaluate(item.expr, scanner_ ? &row : nullptr);
        if (!v.ok()) return v.status();
        s.keys.push_back(std::move(v).value());
      }
      if (keep >= 0 && rows_.size() == static_cast<std::size_t>(keep) &&
          compare_keys(s.keys, rows_.front().keys) >= 0) {
        continue;  // it would not be kept: no result computed
      }
      for (std::size_t r = 0; r < select_.results.size(); ++r) {
        if (computed[r]) {
          s.values.push_back(std::move(*computed[r]));
          continue;
        }
        Result<Value> v = evaluator_.result(select_.results[r], scanner_ ? &row : nullptr);
        if (!v.ok()) return v.status();
        s.values.push_back(std::move(v).value());
      }
      // The sorter's record (pushOntoSorter, OP_MakeRecord): the keys, a
      // sequence number when there is a LIMIT (no SORTFLAG_UseSorter), and
      // the result columns no key stands for.
      if (c_.max_value_size < Buffered::of(s.keys) + Buffered::of(s.values) + 32) {
        std::vector<Value> record = s.keys;
        if (select_.limit != sql::kNoExpr) record.push_back(Value::of_integer(static_cast<std::int64_t>(s.sequence)));
        for (std::size_t r = 0; r < s.values.size(); ++r) {
          if (!keyed(r)) record.push_back(s.values[r]);
        }
        if (record_size(record) > c_.max_value_size) return kValueTooBig;
      }
      const Status room = buffered_.add(Buffered::of(s.keys) + Buffered::of(s.values));
      if (!room.ok()) return room;
      rows_.push_back(std::move(s));
      if (keep >= 0) {
        std::push_heap(rows_.begin(), rows_.end(), heap_order);
        if (rows_.size() > static_cast<std::size_t>(keep)) {
          std::pop_heap(rows_.begin(), rows_.end(), heap_order);
          buffered_.remove(Buffered::of(rows_.back().keys) + Buffered::of(rows_.back().values));
          rows_.pop_back();
        }
      }
    }
    std::sort(rows_.begin(), rows_.end(), [&later](const Sorted& a, const Sorted& b) { return later(b, a); });
    sorted_ = true;
    return Status::Ok();
  }

  // Whether a key stands for result column `r`, so the sorter's record
  // leaves it out (iOrderByCol): the term names it, or both are the same
  // column of the table (sqlite3ExprCompare; a COLLATE on the term makes
  // them differ).
  bool keyed(std::size_t r) const {
    const sql::ResultItem& result = select_.results[r];
    const auto column_of = [this](ExprId id) -> std::int32_t {
      if (id == sql::kNoExpr) return -2;
      const sql::Expr& e = c_.statement->exprs[static_cast<std::size_t>(id)];
      const sql::BoundExpr& b = c_.bound->exprs[static_cast<std::size_t>(id)];
      if ((e.kind != sql::ExprKind::kId && e.kind != sql::ExprKind::kDot) || b.ref != sql::Ref::kColumn) return -2;
      return b.column;
    };
    const std::int32_t column = result.expr != sql::kNoExpr ? column_of(result.expr) : result.column;
    for (const sql::OrderItem& item : select_.order_by) {
      if (item.result == static_cast<std::int32_t>(r)) return true;
      if (column >= 0 && item.result < 0 && column_of(item.expr) == column) return true;
    }
    return false;
  }

  // The ORDER BY comparison of two rows' keys: <0, 0 or >0.
  int compare_keys(const std::vector<Value>& a, const std::vector<Value>& b) const {
    const std::vector<sql::OrderItem>& order = select_.order_by;
    for (std::size_t i = 0; i < order.size(); ++i) {
      const Value& x = a[i];
      const Value& y = b[i];
      const bool desc = order[i].order == sql::SortOrder::kDesc;
      const bool nulls_first = order[i].nulls == sql::NullsOrder::kFirst ||
                               (order[i].nulls == sql::NullsOrder::kUndefined && !desc);
      const bool xn = x.type == Value::Type::kNull;
      const bool yn = y.type == Value::Type::kNull;
      if (xn || yn) {
        if (xn && yn) continue;
        return xn == nulls_first ? -1 : 1;
      }
      int c = sqlite_format::compare_values(x, y, order[i].collation);
      if (desc) c = -c;
      if (c != 0) return c < 0 ? -1 : 1;
    }
    return 0;
  }

  Context c_;
  const sql::BoundSelect& select_;
  const bool defer_;
  Evaluator evaluator_;
  TableRows table_;
  std::vector<bool> wanted_;  // the columns the scanner decodes
  std::unique_ptr<Scanner> scanner_;
  Row row_;  // the row being read (next)
  std::int64_t limit_ = -1;  // negative: none
  std::int64_t offset_ = 0;
  bool single_done_ = false;
  bool sorted_ = false;
  std::vector<Sorted> rows_;
  Buffered buffered_;
  std::size_t index_ = 0;
};

// --- INSERT, UPDATE, DELETE ---------------------------------------------------------------------

Status rowid_conflict(const sql::BindTable& t) { return t.rowid_alias >= 0 ? kPrimaryKeyConflict : kRowidConflict; }

// One row of values into the table.
Status insert_row(const Context& c, const TableRows& t, const std::vector<Value>& values, WriteResult* out) {
  const sql::BoundInsert& ins = c.bound->insert;
  const Status interrupted = check_interrupt(c);
  if (!interrupted.ok()) return interrupted;
  std::vector<Value> columns(t.table->columns.size(), Value::null());
  for (std::size_t j = 0; j < columns.size(); ++j) {
    const std::int32_t place = ins.column_values[j];
    if (place >= 0) columns[j] = values[static_cast<std::size_t>(place)];
  }
  std::optional<std::int64_t> rowid;
  if (ins.rowid_value >= 0) {
    const Value& v = values[static_cast<std::size_t>(ins.rowid_value)];
    if (v.type != Value::Type::kNull) {
      rowid = must_be_int(v);
      if (!rowid) return kMismatch;
    }
  }
  std::string record = encode_row(t, std::move(columns));
  // OP_MakeRecord comes after the rowid's OP_NotExists: a taken rowid is
  // CONSTRAINT even for a record over the limit (the row staged here is
  // taken back with the statement).
  const bool too_long = record.size() > c.max_value_size;
  if (rowid) {
    const Status inserted = c.txn->insert_with_rowid(*t.rows, *rowid, std::move(record));
    if (inserted.code() == StatusCode::kConstraint) return rowid_conflict(*t.table);
    if (!inserted.ok()) return inserted;
    if (too_long) return kValueTooBig;
    out->last_rowid = *rowid;
  } else {
    if (too_long) return kValueTooBig;
    Result<std::int64_t> id = c.txn->insert_with_new_rowid(*t.rows, std::move(record),
                                                           /*random_when_full=*/!t.table->autoincrement);
    if (!id.ok()) return id.status();
    out->last_rowid = id.value();
  }
  out->inserted = true;
  ++out->changes;
  return Status::Ok();
}

// Row by row, as SQLite inserts: each row of VALUES as it is computed, each
// row of a SELECT as it is read, except from the table written itself,
// whose rows are all read first (SQLite's temporary table).
Status insert_rows(const Context& c, WriteResult* out) {
  const sql::BoundInsert& ins = c.bound->insert;
  const sql::Insert& source = c.statement->insert;
  const std::vector<Value>& parameters = c.parameters != nullptr ? *c.parameters : no_parameters();
  Result<TableRows> opened = open_rows(c, ins.table);
  if (!opened.ok()) return opened.status();
  const TableRows t = opened.value();
  if (source.source == sql::Insert::Source::kDefaultValues) return insert_row(c, t, {}, out);
  if (source.source == sql::Insert::Source::kValues) {
    Evaluator evaluator(*c.statement, *c.bound, parameters);
    evaluator.set_max_value_size(c.max_value_size);
    evaluator.set_nondeterministic_flag(c.nondeterministic);
    for (const std::vector<ExprId>& exprs : source.rows) {
      std::vector<Value> values;
      for (const ExprId e : exprs) {
        Result<Value> v = evaluator.evaluate(e, nullptr);
        if (!v.ok()) return v.status();
        values.push_back(std::move(v).value());
      }
      const Status inserted = insert_row(c, t, values, out);
      if (!inserted.ok()) return inserted;
    }
    return Status::Ok();
  }
  // bIdListInOrder: no column list, or one naming the table's columns from
  // the first in order (no rowid name, no column twice).
  bool in_order = true;
  const std::size_t selected = ins.select.results.size();
  for (std::size_t i = 0; i < selected && in_order; ++i) {
    in_order = i < ins.column_values.size() && ins.column_values[i] == static_cast<std::int32_t>(i);
  }
  SelectQuery query(c, ins.select, !in_order);
  Status status = query.start();
  if (!status.ok()) return status;
  const bool same_table = ins.select.table && !ins.select.table->schema_table &&
                          schemadef::same_name(ins.select.table->name, ins.table.name);
  std::vector<std::vector<Value>> buffered;
  Buffered room(c);
  for (;;) {
    std::vector<Value> values;
    Result<bool> found = query.next(&values);
    if (!found.ok()) return found.status();
    if (!found.value()) break;
    if (same_table) {
      // Into SQLite's temporary table: a record each (OP_MakeRecord).
      if (record_size(values) > c.max_value_size) return kValueTooBig;
      status = room.add(Buffered::of(values));
      if (!status.ok()) return status;
      buffered.push_back(std::move(values));
      continue;
    }
    status = insert_row(c, t, values, out);
    if (!status.ok()) return status;
  }
  for (const std::vector<Value>& values : buffered) {
    status = insert_row(c, t, values, out);
    if (!status.ok()) return status;
  }
  return Status::Ok();
}

// The rowids of the rows WHERE matches, in ascending order.
Status matching_rowids(const Context& c, const TableRows& t, ExprId where, Evaluator& evaluator,
                       std::vector<std::int64_t>* out) {
  const Result<Access> access = plan_access(*c.statement, *c.bound, nullptr, where, evaluator);
  if (!access.ok()) return access.status();
  const std::vector<bool> wanted = used_columns(*c.bound, t.table->columns.size());
  Scanner scanner(c, t, access.value(), &wanted);
  Buffered room(c);
  Row row;  // its memory reused from row to row
  for (;;) {
    const Status interrupted = check_interrupt(c);
    if (!interrupted.ok()) return interrupted;
    Result<bool> found = scanner.next(&row);
    if (!found.ok()) return found.status();
    if (!found.value()) return Status::Ok();
    if (where != sql::kNoExpr) {
      Result<bool> keep = evaluator.test(where, &row);
      if (!keep.ok()) return keep.status();
      if (!keep.value()) continue;
    }
    const Status more = room.add(8);
    if (!more.ok()) return more;
    out->push_back(row.rowid);
  }
}

Status update_rows(const Context& c, WriteResult* out) {
  const sql::BoundUpdate& up = c.bound->update;
  Result<TableRows> opened = open_rows(c, up.table);
  if (!opened.ok()) return opened.status();
  const TableRows t = opened.value();
  Evaluator evaluator(*c.statement, *c.bound, c.parameters != nullptr ? *c.parameters : no_parameters());
  evaluator.set_max_value_size(c.max_value_size);
  evaluator.set_nondeterministic_flag(c.nondeterministic);
  std::vector<std::int64_t> rowids;
  Status status = matching_rowids(c, t, up.where, evaluator, &rowids);
  if (!status.ok()) return status;
  for (const std::int64_t rowid : rowids) {
    status = check_interrupt(c);
    if (!status.ok()) return status;
    const std::string key = encode_rowid(rowid);
    Result<Lookup> found = c.txn->get(*t.rows, key);
    if (!found.ok()) return found.status();
    if (!found.value().found) continue;
    Row row;
    status = decode_row(*t.table, rowid, found.value().value, &row);
    if (!status.ok()) return status;
    // The new rowid first (update.c: OP_MustBeInt before the columns), then
    // every SET value, all from the row as it was.
    std::int64_t new_rowid = rowid;
    if (up.rowid_value != sql::kNoExpr) {
      Result<Value> v = evaluator.evaluate(up.rowid_value, &row);
      if (!v.ok()) return v.status();
      const std::optional<std::int64_t> n =
          v.value().type == Value::Type::kNull ? std::nullopt : must_be_int(std::move(v).value());
      if (!n) return kMismatch;
      new_rowid = *n;
    }
    std::vector<Value> columns = row.columns;
    for (std::size_t j = 0; j < columns.size(); ++j) {
      if (up.column_values[j] == sql::kNoExpr) continue;
      Result<Value> v = evaluator.evaluate(up.column_values[j], &row);
      if (!v.ok()) return v.status();
      columns[j] = std::move(v).value();
    }
    std::string record = encode_row(t, std::move(columns));
    const bool too_long = record.size() > c.max_value_size;  // OP_MakeRecord, after OP_NotExists
    if (new_rowid == rowid) {
      if (too_long) return kValueTooBig;
      c.txn->put(*t.rows, key, std::move(record));
    } else {
      c.txn->erase(*t.rows, key);
      const Status moved = c.txn->insert_with_rowid(*t.rows, new_rowid, std::move(record), /*counts_for_sequence=*/false);
      if (moved.code() == StatusCode::kConstraint) return rowid_conflict(*t.table);
      if (!moved.ok()) return moved;
      if (too_long) return kValueTooBig;
    }
    ++out->changes;
  }
  return Status::Ok();
}

Status delete_rows(const Context& c, WriteResult* out) {
  const sql::BoundDelete& del = c.bound->del;
  Result<TableRows> opened = open_rows(c, del.table);
  if (!opened.ok()) return opened.status();
  const TableRows t = opened.value();
  Evaluator evaluator(*c.statement, *c.bound, c.parameters != nullptr ? *c.parameters : no_parameters());
  evaluator.set_max_value_size(c.max_value_size);
  evaluator.set_nondeterministic_flag(c.nondeterministic);
  std::vector<std::int64_t> rowids;
  Status status = matching_rowids(c, t, del.where, evaluator, &rowids);
  if (!status.ok()) return status;
  for (const std::int64_t rowid : rowids) {
    status = check_interrupt(c);
    if (!status.ok()) return status;
    c.txn->erase(*t.rows, encode_rowid(rowid));
    ++out->changes;
  }
  return Status::Ok();
}

}  // namespace

Result<std::unique_ptr<Query>> run_select(const Context& context) {
  auto query = std::make_unique<SelectQuery>(context, context.bound->select);
  const Status started = query->start();
  if (!started.ok()) return started;
  return std::unique_ptr<Query>(std::move(query));
}

Status run_write(const Context& context, WriteResult* result) {
  *result = WriteResult();
  Status writable = context.db->writable();
  if (!writable.ok()) return writable;
  context.txn->begin_statement();
  Status status = Status::Ok();
  try {
    switch (context.bound->kind) {
      case sql::StatementKind::kInsert: status = insert_rows(context, result); break;
      case sql::StatementKind::kUpdate: status = update_rows(context, result); break;
      case sql::StatementKind::kDelete: status = delete_rows(context, result); break;
      default: status = Status(StatusCode::kMisuse, "not a statement that writes"); break;
    }
  } catch (...) {  // std::bad_alloc: the statement's writes go, then it propagates
    context.txn->rollback_statement();
    throw;
  }
  if (!status.ok()) {
    context.txn->rollback_statement();
    result->changes = 0;  // taken back; last_rowid stays the last row it inserted
    return status;
  }
  context.txn->end_statement();
  return status;
}

}  // namespace exec
}  // namespace sqlio
