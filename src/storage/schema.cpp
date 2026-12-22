#include "storage/schema.h"

#include "schema/index_schema.h"
#include "schema/table_schema.h"
#include "sql/lexer.h"

#include "format/compare.h"
#include "format/sqlite_codec.h"
#include "storage/btree.h"

#include <algorithm>
#include <cctype>
#include <cstddef>
#include <cstdio>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace sqlite_mt {
namespace {

constexpr Status kBadSchemaRow(StatusCode::kCorrupt, "malformed sqlite_schema row");

using sqlite_format::Value;
using sqlite_format::Writability;

Writability no(std::string reason) { return Writability{false, std::move(reason)}; }

bool supported_collation(const std::string& name) {
  sqlite_format::Collation c = sqlite_format::Collation::kBinary;
  return sqlite_format::collation_from_name(name, &c);
}

// The first two tokens of `sql` (spaces and comments skipped), upper-cased.
std::vector<std::string> first_words(const std::string& sql) {
  std::vector<std::string> words;
  const auto* z = reinterpret_cast<const unsigned char*>(sql.c_str());
  std::size_t at = 0;
  while (at < sql.size() && words.size() < 2) {
    sql::Tk type = sql::Tk::kIllegal;
    const std::size_t n = sql::get_token(z + at, &type);
    if (n == 0) break;
    if (type != sql::Tk::kSpace && type != sql::Tk::kComment) {
      std::string w = sql.substr(at, n);
      for (char& c : w) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
      words.push_back(std::move(w));
    }
    at += n;
  }
  return words;
}

// A table SQLite wrote: what of it sqlite-mt cannot write (spec §8), from
// the definition the parser gives (module `schema`).
Writability classify_table(const SchemaEntry& entry, const Result<schemadef::TableSchema>& parsed) {
  const std::vector<std::string> words = first_words(entry.sql);
  if (words.size() == 2 && words[1] == "VIRTUAL") return no("virtual table " + entry.name);
  if (words.size() == 2 && (words[1] == "TEMP" || words[1] == "TEMPORARY")) return no("temporary table in the file");
  if (!parsed.ok() || !parsed.value().keys_resolved) return no("unrecognised table definition");
  const schemadef::TableSchema& t = parsed.value();
  if (t.without_rowid) return no("WITHOUT ROWID table " + entry.name);
  for (const schemadef::ColumnSchema& c : t.columns) {
    if (c.generated != schemadef::Generated::kNo) return no("generated column in " + entry.name);
  }
  if (t.strict) return no("STRICT table " + entry.name);
  // A collation sqlite-mt does not have, on a column or in a key (it can
  // reach an automatic index through UNIQUE or PRIMARY KEY).
  for (const schemadef::ColumnSchema& c : t.columns) {
    if (!supported_collation(c.collation)) return no("collation in " + entry.name);
  }
  for (const schemadef::IndexKey& key : t.automatic_indexes) {
    for (const schemadef::KeyPart& part : key.parts) {
      if (!supported_collation(part.collation)) return no("collation in " + entry.name);
    }
  }
  return Writability{};
}

Writability classify_index(const SchemaEntry& entry,
                           const std::map<std::string, Result<schemadef::TableSchema>>& tables) {
  if (entry.sql.empty()) return Writability{};  // automatic index (UNIQUE, PRIMARY KEY)
  const Result<schemadef::IndexSchema> index = schemadef::index_schema(entry.sql);
  if (!index.ok()) return no("unrecognised index " + entry.name);
  const auto table = std::find_if(tables.begin(), tables.end(), [&](const auto& t) {
    return schemadef::same_name(t.first, entry.table_name);
  });
  if (table == tables.end() || !table->second.ok()) return no("index on an unknown table: " + entry.name);
  // Each term a column of the table: NULL, TRUE, a string in double quotes
  // and the like are expressions to SQLite.
  const Result<std::vector<schemadef::KeyPart>> key = schemadef::index_key(index.value(), table->second.value());
  if (!key.ok()) return no("index on an expression: " + entry.name);
  for (const schemadef::KeyPart& part : key.value()) {
    if (!supported_collation(part.collation)) return no("collation in index " + entry.name);
  }
  if (index.value().partial) return no("partial index " + entry.name);
  return Writability{};
}

}  // namespace

Result<std::vector<SchemaEntry>> read_schema(Pager& pager) {
  std::vector<SchemaEntry> schema;
  if (pager.is_new()) return schema;
  // SQLite reads sqlite_schema as C strings (sqlite3InitCallback gets the
  // text of each value): a BLOB or a number reads as text, the text ends at
  // its first NUL, and a missing value is NULL. A UTF-16 database's text is
  // converted to UTF-8 (read-only files, spec §8). Rows that need any of this
  // are marked irregular, so that the file is not written.
  const std::uint32_t encoding = pager.header().text_encoding;
  const bool utf16 = encoding == 2 || encoding == 3;
  const auto text = [&](const Value& v, bool* irregular) -> std::optional<std::string> {
    std::string s;
    switch (v.type) {
      case Value::Type::kNull: return std::nullopt;
      case Value::Type::kText: s = utf16 ? sqlite_format::utf16_to_utf8(v.bytes, encoding == 3) : v.bytes; break;
      case Value::Type::kBlob:
        *irregular = true;
        s = utf16 ? sqlite_format::utf16_to_utf8(v.bytes, encoding == 3) : v.bytes;
        break;
      case Value::Type::kInteger:
        *irregular = true;
        s = std::to_string(v.integer);
        break;
      case Value::Type::kReal: {
        *irregular = true;
        char buffer[40];
        std::snprintf(buffer, sizeof buffer, "%.15g", v.real);
        s = buffer;
        break;
      }
    }
    const std::size_t nul = s.find('\0');
    if (nul != std::string::npos) {
      *irregular = true;
      s.resize(nul);
    }
    return s;
  };
  const Status scanned = btree::scan_table(
      pager, 1, [&schema, &text](std::int64_t, const std::string& payload) -> Status {
        const Result<std::vector<Value>> record = sqlite_format::decode_record(
            reinterpret_cast<const std::uint8_t*>(payload.data()), payload.size());
        if (!record.ok()) return record.status();
        std::vector<Value> v = record.value();
        SchemaEntry entry;
        if (v.size() != 5) entry.irregular = true;
        v.resize(5);  // missing values read as NULL
        const std::optional<std::string> type = text(v[0], &entry.irregular);
        const std::optional<std::string> name = text(v[1], &entry.irregular);
        const std::optional<std::string> table_name = text(v[2], &entry.irregular);
        bool root_irregular = false;  // an integer is the regular root page
        const std::optional<std::string> root = text(v[3], &root_irregular);
        const std::optional<std::string> sql = text(v[4], &entry.irregular);
        // SQLite needs the root page (sqlite3GetUInt32 of its text) and,
        // without SQL, a name; anything else it reads.
        if (!root.has_value() || root->empty() || root->size() > 10 ||
            root->find_first_not_of("0123456789") != std::string::npos ||
            std::stoull(*root) > 0xFFFFFFFFull) {
          return kBadSchemaRow;
        }
        if (!name.has_value() && !(sql.has_value() && !sql->empty())) return kBadSchemaRow;
        if (v[3].type != Value::Type::kInteger) entry.irregular = true;
        if (!type.has_value() || !table_name.has_value()) entry.irregular = true;
        entry.type = type.value_or("");
        entry.name = name.value_or("");
        entry.table_name = table_name.value_or("");
        entry.root_page = static_cast<std::int64_t>(std::stoull(*root));
        entry.sql = sql.value_or("");
        schema.push_back(std::move(entry));
        return Status::Ok();
      });
  if (!scanned.ok()) return scanned;
  return schema;
}
sqlite_format::Writability classify_schema(const std::vector<SchemaEntry>& schema) {
  std::map<std::string, Result<schemadef::TableSchema>> tables;
  for (const SchemaEntry& entry : schema) {
    if (entry.type == "table") tables.emplace(entry.name, schemadef::table_schema(entry.sql));
  }
  for (const SchemaEntry& entry : schema) {
    if (entry.irregular) return no("irregular sqlite_schema row " + entry.name);
    Writability w;
    if (entry.type == "trigger") {
      w = no("trigger " + entry.name);
    } else if (entry.type == "view") {
      w = no("view " + entry.name);
    } else if (entry.type == "table") {
      w = classify_table(entry, tables.at(entry.name));
    } else if (entry.type == "index") {
      w = classify_index(entry, tables);
    } else {
      w = no("unknown schema object " + entry.name);
    }
    if (!w.writable) return w;
  }
  return Writability{};
}

Result<sqlite_format::Writability> classify_file(Pager& pager) {
  if (!pager.writable()) return Writability{false, pager.read_only_reason()};
  const Result<std::vector<SchemaEntry>> schema = read_schema(pager);
  if (!schema.ok()) return schema.status();
  const Writability by_schema = classify_schema(schema.value());
  if (!by_schema.writable) return by_schema;
  // Writes will trust the root pages: each table and index needs its own,
  // in the database and not page 1 (sqlite_schema's); views and triggers 0.
  std::set<std::int64_t> roots;
  for (const SchemaEntry& entry : schema.value()) {
    const bool has_tree = entry.type == "table" || entry.type == "index";
    const bool valid = has_tree ? entry.root_page >= 2 && entry.root_page <= pager.page_count() &&
                                      roots.insert(entry.root_page).second
                                : entry.root_page == 0;
    if (!valid) return Writability{false, "invalid root page for " + entry.name};
  }
  return Writability{};
}

// --- Table and index definitions ---------------------------------------------------

namespace {

constexpr Status kNoSuchTable(StatusCode::kNotFound, "no such table");
constexpr Status kUnmatched(StatusCode::kUnsupported,
                            "cannot match the table's indexes with its definition");

using sqlite_format::Collation;
using sqlite_format::KeyColumn;

const char* collation_name(Collation c) {
  switch (c) {
    case Collation::kNocase: return "NOCASE";
    case Collation::kRtrim: return "RTRIM";
    default: return "BINARY";
  }
}

// An index key of the parser's definitions as the writer needs it: the
// rowid alias as -1, DESC only in schema format 4.
bool to_index(const std::vector<schemadef::KeyPart>& parts, const TableDefinition& table, IndexDefinition* out) {
  for (const schemadef::KeyPart& part : parts) {
    KeyColumn key;
    if (!sqlite_format::collation_from_name(part.collation, &key.collation)) return false;
    key.descending = part.descending && table.honours_desc;
    out->columns.push_back(part.column == table.rowid_alias ? -1 : part.column);
    out->key.push_back(key);
  }
  return true;
}

}  // namespace

Result<IndexDefinition> parse_index(const TableDefinition& table, const std::string& sql) {
  const Result<schemadef::IndexSchema> parsed = schemadef::index_schema(sql);
  if (!parsed.ok() || parsed.value().partial || !schemadef::same_name(parsed.value().table, table.name)) {
    return kUnmatched;
  }
  // The table as the parser's definitions see it: names, collations, rowid.
  schemadef::TableSchema schema;
  schema.name = table.name;
  for (std::size_t i = 0; i < table.columns.size(); ++i) {
    schemadef::ColumnSchema column;
    column.name = table.columns[i];
    column.collation = collation_name(table.collations[i]);
    schema.columns.push_back(std::move(column));
  }
  schema.rowid_alias = table.rowid_alias;
  const Result<std::vector<schemadef::KeyPart>> key = schemadef::index_key(parsed.value(), schema);
  if (!key.ok()) return kUnmatched;
  IndexDefinition index;
  index.unique = parsed.value().unique;
  if (!to_index(key.value(), table, &index)) return kUnmatched;
  return index;
}

Result<TableDefinition> table_definition(Pager& pager, const std::string& name) {
  const Result<std::vector<SchemaEntry>> schema = read_schema(pager);
  if (!schema.ok()) return schema.status();
  const SchemaEntry* entry = nullptr;
  for (const SchemaEntry& e : schema.value()) {
    if (e.type == "table" && schemadef::same_name(e.name, name)) entry = &e;
  }
  if (entry == nullptr) return kNoSuchTable;
  const Result<schemadef::TableSchema> parsed = schemadef::table_schema(entry->sql);
  // WITHOUT ROWID tables are not written: the classifier refuses them, and
  // their PRIMARY KEY index is the table itself (no sqlite_schema row; an
  // INTEGER PRIMARY KEY's is numbered last, by convertToWithoutRowidTable),
  // so their automatic indexes would never match anyway.
  if (!parsed.ok() || !parsed.value().keys_resolved || parsed.value().without_rowid) return kUnmatched;
  const schemadef::TableSchema& t = parsed.value();

  TableDefinition table;
  table.name = entry->name;
  table.root = static_cast<PageNumber>(entry->root_page);
  table.honours_desc = sqlite_format::effective_schema_format(pager.header()) >= 4;
  table.rowid_alias = t.rowid_alias;
  for (const schemadef::ColumnSchema& c : t.columns) {
    Collation collation = Collation::kBinary;
    if (!sqlite_format::collation_from_name(c.collation, &collation)) return kUnmatched;
    table.columns.push_back(c.name);
    table.collations.push_back(collation);
    table.has_default.push_back(c.has_default);
  }
  // The indexes in sqlite_schema's order: automatic ones by their number,
  // each number once and every one present; explicit ones parsed.
  std::size_t automatic_seen = 0;
  std::set<std::size_t> automatic_numbers;
  for (const SchemaEntry& e : schema.value()) {
    if (e.type != "index" || !schemadef::same_name(e.table_name, table.name)) continue;
    IndexDefinition index;
    if (e.sql.empty()) {  // sqlite_autoindex_<table>_<n>
      const std::string prefix = "sqlite_autoindex_" + table.name + "_";
      if (e.name.compare(0, prefix.size(), prefix) != 0) return kUnmatched;
      // A plain decimal number, without leading zeros, each used once.
      const std::string digits = e.name.substr(prefix.size());
      if (digits.empty() || digits.size() > 9 || digits[0] == '0' ||
          !std::all_of(digits.begin(), digits.end(), [](char c) { return c >= '0' && c <= '9'; })) {
        return kUnmatched;
      }
      const std::size_t n = static_cast<std::size_t>(std::stoul(digits));
      if (n > t.automatic_indexes.size() || !automatic_numbers.insert(n).second) return kUnmatched;
      index.name = e.name;
      index.unique = true;
      if (!to_index(t.automatic_indexes[n - 1].parts, table, &index)) return kUnmatched;
      ++automatic_seen;
    } else {
      Result<IndexDefinition> explicit_index = parse_index(table, e.sql);
      if (!explicit_index.ok()) return explicit_index.status();
      index = std::move(explicit_index).value();
      index.name = e.name;
    }
    index.root = static_cast<PageNumber>(e.root_page);
    table.indexes.push_back(std::move(index));
  }
  if (automatic_seen != t.automatic_indexes.size()) return kUnmatched;
  return table;
}

}  // namespace sqlite_mt
