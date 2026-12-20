#include "conformance/differential.h"

#include "storage/btree.h"
#include "storage/schema.h"
#include "storage/storage.h"
#include "vfs/memory_vfs.h"

#include <sqlite3.h>

#include <algorithm>
#include <cctype>
#include <cstring>
#include <exception>
#include <memory>
#include <set>

namespace sqlite_mt {
namespace conformance {
namespace {

using sqlite_format::Value;

std::string upper(std::string s) {
  std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return static_cast<char>(std::toupper(c)); });
  return s;
}

bool without_rowid(const std::string& sql) { return upper(sql).find("WITHOUT ROWID") != std::string::npos; }

std::string quoted(const std::string& name) {
  std::string out = "\"";
  for (const char c : name) {
    out += c;
    if (c == '"') out += '"';
  }
  return out + "\"";
}

// --- SQLite ---------------------------------------------------------------------------

// A connection to an in-memory copy of an image; closed on destruction.
class SqliteImage {
 public:
  explicit SqliteImage(const std::vector<std::uint8_t>& image) {
    if (sqlite3_open_v2(":memory:", &db_, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE, nullptr) != SQLITE_OK) {
      error_ = "sqlite3_open_v2 failed";
      return;
    }
    // A long integrity check or scan of a damaged file is cut off.
    sqlite3_progress_handler(db_, 1000, &SqliteImage::progress, this);
    const sqlite3_int64 size = static_cast<sqlite3_int64>(image.size());
    auto* copy = static_cast<unsigned char*>(sqlite3_malloc64(image.empty() ? 1 : image.size()));
    if (copy == nullptr) {
      error_ = "out of memory";
      return;
    }
    if (!image.empty()) std::memcpy(copy, image.data(), image.size());
    // The in-memory VFS has no WAL: a WAL-mode header (bytes 18 and 19 = 2)
    // reads as rollback mode; without a WAL file the content is the same.
    if (image.size() >= 20 && copy[18] == 2 && copy[19] == 2) copy[18] = copy[19] = 1;
    const int rc = sqlite3_deserialize(db_, "main", copy, size, size,
                                       SQLITE_DESERIALIZE_FREEONCLOSE | SQLITE_DESERIALIZE_READONLY);
    if (rc != SQLITE_OK) error_ = std::string("deserialize: ") + sqlite3_errstr(rc);
  }
  ~SqliteImage() {
    if (db_ != nullptr) sqlite3_close(db_);
  }
  SqliteImage(const SqliteImage&) = delete;
  SqliteImage& operator=(const SqliteImage&) = delete;

  const std::string& error() const { return error_; }
  sqlite3* db() const { return db_; }
  void reset_budget() { steps_ = 0; }

 private:
  static int progress(void* self) {
    auto* image = static_cast<SqliteImage*>(self);
    return ++image->steps_ > 200000 ? 1 : 0;  // 200 million VM steps
  }
  sqlite3* db_ = nullptr;
  std::string error_;
  std::uint64_t steps_ = 0;
};

class Statement {
 public:
  Statement(sqlite3* db, const std::string& sql) {
    if (sqlite3_prepare_v2(db, sql.c_str(), -1, &stmt_, nullptr) != SQLITE_OK) {
      error_ = sqlite3_errmsg(db);
      stmt_ = nullptr;
    }
  }
  ~Statement() { sqlite3_finalize(stmt_); }
  Statement(const Statement&) = delete;
  Statement& operator=(const Statement&) = delete;
  sqlite3_stmt* get() const { return stmt_; }
  const std::string& error() const { return error_; }

 private:
  sqlite3_stmt* stmt_ = nullptr;
  std::string error_;
};

Value column_value(sqlite3_stmt* stmt, int i) {
  switch (sqlite3_column_type(stmt, i)) {
    case SQLITE_INTEGER: return Value::of_integer(sqlite3_column_int64(stmt, i));
    case SQLITE_FLOAT: return Value::of_real(sqlite3_column_double(stmt, i));
    case SQLITE_TEXT: {
      const auto* text = reinterpret_cast<const char*>(sqlite3_column_text(stmt, i));
      return Value::of_text(std::string(text != nullptr ? text : "", static_cast<std::size_t>(sqlite3_column_bytes(stmt, i))));
    }
    case SQLITE_BLOB: {
      const auto* blob = static_cast<const char*>(sqlite3_column_blob(stmt, i));
      return Value::of_blob(std::string(blob != nullptr ? blob : "", static_cast<std::size_t>(sqlite3_column_bytes(stmt, i))));
    }
    default: return Value::null();
  }
}

// The first line of a one-column query, or "error: ..." / "" (no row).
std::string first_text(sqlite3* db, const std::string& sql) {
  Statement s(db, sql);
  if (s.get() == nullptr) return "error: " + s.error();
  const int rc = sqlite3_step(s.get());
  if (rc == SQLITE_ROW) {
    const auto* text = reinterpret_cast<const char*>(sqlite3_column_text(s.get(), 0));
    return text != nullptr ? text : "NULL";
  }
  if (rc == SQLITE_DONE) return "";
  return std::string("error: ") + sqlite3_errmsg(db);
}

// SQLite's affinity of a declared type (sqlite3AffinityType): INT, then
// CHAR/CLOB/TEXT, then BLOB or nothing, then REAL/FLOA/DOUB, else NUMERIC.
bool is_real_affinity(const std::string& declared) {
  const std::string type = upper(declared);
  if (type.find("INT") != std::string::npos) return false;
  if (type.find("CHAR") != std::string::npos || type.find("CLOB") != std::string::npos ||
      type.find("TEXT") != std::string::npos) {
    return false;
  }
  if (type.find("BLOB") != std::string::npos || type.empty()) return false;
  return type.find("REAL") != std::string::npos || type.find("FLOA") != std::string::npos ||
         type.find("DOUB") != std::string::npos;
}

TableReading read_sqlite_table(sqlite3* db, const std::string& name) {
  TableReading table;
  // The columns SELECT * returns (hidden 0, 2 and 3), whether a VIRTUAL
  // generated column moves the stored values (hidden 2), the INTEGER
  // PRIMARY KEY and the REAL columns; and the names, to pick a rowid alias
  // no column shadows.
  std::set<std::string> columns;
  int primary_keys = 0;
  int integer_key = -1;
  {
    Statement info(db, "PRAGMA table_xinfo(" + quoted(name) + ")");
    if (info.get() == nullptr) {
      table.error = info.error();
      return table;
    }
    int rc;
    int position = 0;
    while ((rc = sqlite3_step(info.get())) == SQLITE_ROW) {
      const auto* column = reinterpret_cast<const char*>(sqlite3_column_text(info.get(), 1));
      const auto* type = reinterpret_cast<const char*>(sqlite3_column_text(info.get(), 2));
      const int pk = sqlite3_column_int(info.get(), 5);
      const int hidden = sqlite3_column_int(info.get(), 6);
      columns.insert(upper(column != nullptr ? column : ""));
      if (hidden == 1) continue;  // a hidden column of a virtual table: not returned
      if (hidden == 2) table.values_comparable = false;
      if (pk > 0) {
        ++primary_keys;
        if (upper(type != nullptr ? type : "") == "INTEGER") integer_key = position;
      }
      table.real_affinity.push_back(is_real_affinity(type != nullptr ? type : ""));
      ++position;
    }
    if (rc != SQLITE_DONE) {
      table.error = sqlite3_errmsg(db);
      return table;
    }
  }
  // A single INTEGER PRIMARY KEY column is the rowid (the DESC quirk, where
  // it is not, stores the value, which then reads back as stored).
  if (primary_keys == 1) table.integer_primary_key = integer_key;
  table.clean = first_text(db, "PRAGMA integrity_check(" + quoted(name) + ")") == "ok";
  std::string alias;
  for (const char* candidate : {"rowid", "_rowid_", "oid"}) {
    if (columns.count(upper(candidate)) == 0) {
      alias = candidate;
      break;
    }
  }
  if (alias.empty()) {
    table.error = "no rowid alias";  // every alias is a column name
    return table;
  }
  // NOT INDEXED: the table's own b-tree, never a covering index.
  Statement rows(db, "SELECT " + alias + ", * FROM " + quoted(name) + " NOT INDEXED");
  if (rows.get() == nullptr) {
    table.error = rows.error();
    return table;
  }
  const int count = sqlite3_column_count(rows.get());
  int rc;
  while ((rc = sqlite3_step(rows.get())) == SQLITE_ROW) {
    table.rowids.push_back(sqlite3_column_int64(rows.get(), 0));
    std::vector<Value> row;
    for (int i = 1; i < count; ++i) row.push_back(column_value(rows.get(), i));
    table.values.push_back(std::move(row));
  }
  if (rc != SQLITE_DONE) table.error = sqlite3_errmsg(db);
  return table;
}
// --- sqlite-mt ------------------------------------------------------------------------

TableReading read_our_table(Pager& pager, PageNumber root) {
  TableReading table;
  const Status scanned = btree::scan_table(pager, root, [&](std::int64_t rowid, const std::string& payload) {
    Result<std::vector<Value>> values = sqlite_format::decode_record(
        reinterpret_cast<const std::uint8_t*>(payload.data()), payload.size());
    if (!values.ok()) return values.status();
    table.rowids.push_back(rowid);
    table.values.push_back(std::move(values).value());
    return Status::Ok();
  });
  if (!scanned.ok()) table.error = scanned.to_string();
  return table;
}

// --- Comparison -----------------------------------------------------------------------

// stored as SQLite returns it in column c: the INTEGER PRIMARY KEY
// reads as the rowid whatever is stored (usually NULL), and a REAL column
// reads a stored integer as a real; otherwise as stored.
bool same_value(const Value& stored, const Value& read, std::int64_t rowid, bool integer_primary_key,
                bool real_affinity) {
  if (integer_primary_key) return read.type == Value::Type::kInteger && read.integer == rowid;
  if (real_affinity && stored.type == Value::Type::kInteger) {
    return read.type == Value::Type::kReal && static_cast<double>(stored.integer) == read.real;
  }
  if (stored.type != read.type) return false;
  switch (stored.type) {
    case Value::Type::kNull: return true;
    case Value::Type::kInteger: return stored.integer == read.integer;
    case Value::Type::kReal: return stored.real == read.real;
    case Value::Type::kText:
    case Value::Type::kBlob: return stored.bytes == read.bytes;
  }
  return false;
}
std::string describe(const Value& v) {
  switch (v.type) {
    case Value::Type::kNull: return "NULL";
    case Value::Type::kInteger: return std::to_string(v.integer);
    case Value::Type::kReal: return std::to_string(v.real);
    case Value::Type::kText: return "'" + v.bytes.substr(0, 40) + "'";
    case Value::Type::kBlob: return "blob(" + std::to_string(v.bytes.size()) + ")";
  }
  return "?";
}

// Empty if the rows agree, else what differs first.
std::string compare_rows(const TableReading& sqlite, const TableReading& ours, bool values) {
  if (sqlite.rowids.size() != ours.rowids.size()) {
    return std::to_string(sqlite.rowids.size()) + " rows in SQLite, " + std::to_string(ours.rowids.size()) + " in ours";
  }
  for (std::size_t r = 0; r < sqlite.rowids.size(); ++r) {
    if (sqlite.rowids[r] != ours.rowids[r]) {
      return "row " + std::to_string(r) + ": rowid " + std::to_string(sqlite.rowids[r]) + " vs " +
             std::to_string(ours.rowids[r]);
    }
    if (!values) continue;
    const std::vector<Value>& read = sqlite.values[r];
    const std::vector<Value>& stored = ours.values[r];
    // Columns added later read their default, and values stored beyond the
    // declared columns are not read: compare what both have.
    for (std::size_t c = 0; c < std::min(stored.size(), read.size()); ++c) {
      const bool key = static_cast<int>(c) == sqlite.integer_primary_key;
      const bool real = c < sqlite.real_affinity.size() && sqlite.real_affinity[c];
      if (!same_value(stored[c], read[c], ours.rowids[r], key, real)) {
        return "rowid " + std::to_string(ours.rowids[r]) + " column " + std::to_string(c) + ": SQLite " +
               describe(read[c]) + ", ours " + describe(stored[c]);
      }
    }
  }
  return "";
}

}  // namespace

Reading read_with_sqlite(const std::vector<std::uint8_t>& image) {
  Reading reading;
  SqliteImage db(image);
  if (!db.error().empty()) {
    reading.open_error = db.error();
    return reading;
  }
  // The schema is read at the first statement: a file SQLite cannot open
  // fails here ("file is not a database", "malformed database schema").
  struct Entry {
    std::string name;
    std::string sql;
  };
  std::vector<Entry> tables;
  {
    Statement schema(db.db(), "SELECT name, sql FROM sqlite_schema WHERE type = 'table' AND rootpage > 0");
    if (schema.get() == nullptr) {
      reading.open_error = schema.error();
      return reading;
    }
    int rc;
    while ((rc = sqlite3_step(schema.get())) == SQLITE_ROW) {
      const auto* name = reinterpret_cast<const char*>(sqlite3_column_text(schema.get(), 0));
      const auto* sql = reinterpret_cast<const char*>(sqlite3_column_text(schema.get(), 1));
      tables.push_back(Entry{name != nullptr ? name : "", sql != nullptr ? sql : ""});
    }
    if (rc != SQLITE_DONE) {
      reading.open_error = sqlite3_errmsg(db.db());
      return reading;
    }
  }
  reading.utf8 = first_text(db.db(), "PRAGMA encoding") == "UTF-8";
  db.reset_budget();
  reading.integrity = first_text(db.db(), "PRAGMA integrity_check");
  for (const Entry& entry : tables) {
    if (without_rowid(entry.sql)) continue;
    db.reset_budget();
    reading.tables[entry.name] = read_sqlite_table(db.db(), entry.name);
  }
  return reading;
}

Reading read_with_sqlite_mt(const std::vector<std::uint8_t>& image) {
  Reading reading;
  try {
    MemoryVfs vfs;
    const std::string path = "/conformance/db";
    {
      Result<std::unique_ptr<File>> file = vfs.open(path, OpenOptions{true, false});
      if (!file.ok()) {
        reading.open_error = "test setup: " + file.status().to_string();
        return reading;
      }
      if (!image.empty()) {
        const Status written = file.value()->write_at(0, ByteView(image.data(), image.size()));
        if (!written.ok()) {
          reading.open_error = "test setup: " + written.to_string();
          return reading;
        }
      }
    }
    StorageOptions options;
    options.read_only = true;
    Result<Storage> storage = open_storage(vfs, path, options);
    if (!storage.ok() && storage.status().code() == StatusCode::kUnsupported) {
      // A WAL-mode file opened read-only needs a writable handle (spec §11):
      // this is a private copy, so open it read-write instead.
      options.read_only = false;
      storage = open_storage(vfs, path, options);
    }
    if (!storage.ok()) {
      reading.open_error = storage.status().to_string();
      return reading;
    }
    Pager& pager = *storage.value().pager;
    reading.read_only = pager.read_only_reason();
    const Result<std::vector<SchemaEntry>> schema = read_schema(pager);
    if (!schema.ok()) {
      reading.open_error = schema.status().to_string();
      return reading;
    }
    for (const SchemaEntry& entry : schema.value()) {
      if (entry.type != "table" || entry.root_page <= 0 || without_rowid(entry.sql)) continue;
      if (entry.root_page > static_cast<std::int64_t>(UINT32_MAX)) {
        reading.tables[entry.name].error = "root page out of range";
        continue;
      }
      reading.tables[entry.name] = read_our_table(pager, static_cast<PageNumber>(entry.root_page));
    }
  } catch (const std::exception& e) {
    reading.open_error = std::string("exception: ") + e.what();
  }
  return reading;
}

Comparison compare(const Reading& sqlite, const Reading& ours) {
  const bool sqlite_opened = sqlite.open_error.empty();
  if (!sqlite_opened) {
    if (ours.open_error.empty()) return {kWeOpenWhatSqliteRefuses, "SQLite: " + sqlite.open_error};
    return {kBothRefuse, "SQLite: " + sqlite.open_error + "; ours: " + ours.open_error};
  }
  const bool interrupted = sqlite.integrity.find("interrupted") != std::string::npos;
  const bool clean = sqlite.integrity == "ok";
  // A table SQLite reads to the end and checks clean on its own: we must
  // read it too, also in a file damaged elsewhere.
  std::string clean_table;
  for (const auto& entry : sqlite.tables) {
    if (entry.second.error.empty() && entry.second.clean) {
      clean_table = entry.first;
      break;
    }
  }
  if (!ours.open_error.empty()) {
    if (clean) {
      if (ours.open_error.rfind("UNSUPPORTED", 0) == 0) return {kUnsupported, ours.open_error};
      return {kWeRefuse, ours.open_error};
    }
    if (!clean_table.empty()) {
      const bool corrupt = ours.open_error.rfind("CORRUPT", 0) == 0;
      return {corrupt ? kStricterOnDamage : kWeFailCleanTable, "ours: " + ours.open_error + "; SQLite reads table " + clean_table};
    }
    if (interrupted) return {kSqliteBudget, "ours: " + ours.open_error};
    return {kCorruptForBoth, "ours: " + ours.open_error};
  }
  bool cut_off = interrupted;
  for (const auto& entry : sqlite.tables) {
    const std::string& name = entry.first;
    const TableReading& s = entry.second;
    if (s.error.find("interrupted") != std::string::npos) cut_off = true;
    const auto it = ours.tables.find(name);
    const bool must_read = s.error.empty() && (clean || s.clean);
    if (it == ours.tables.end()) {
      if (must_read) return {clean ? kWeFailTable : kWeFailCleanTable, "table " + name + " missing in ours"};
      continue;
    }
    const TableReading& o = it->second;
    if (!s.error.empty()) continue;  // SQLite could not read it either
    if (!o.error.empty()) {
      if (must_read && !clean && o.error.rfind("CORRUPT", 0) == 0) return {kStricterOnDamage, "table " + name + ": " + o.error};
      if (must_read) return {clean ? kWeFailTable : kWeFailCleanTable, "table " + name + ": " + o.error};
      continue;
    }
    const std::string differs = compare_rows(s, o, sqlite.utf8 && s.values_comparable);
    if (!differs.empty()) return {kRowsDiffer, "table " + name + ": " + differs};
  }
  if (clean) return {kSame, ""};
  if (cut_off) return {kSqliteBudget, "SQLite's check or a scan was cut off"};
  return {kCorruptForBoth, "SQLite: " + sqlite.integrity.substr(0, 120)};
}

bool is_failure(const std::string& category) {
  return category == kWeRefuse || category == kWeFailTable || category == kRowsDiffer || category == kWeFailCleanTable ||
         category == kUnsupported;
}
}  // namespace conformance
}  // namespace sqlite_mt
