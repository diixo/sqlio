#include "catalog/catalog.h"

#include "format/sqlite_codec.h"
#include "storage/staged_writes.h"

#include <utility>

namespace sqlite_mt {
namespace catalog {
namespace {

using sqlite_format::Value;

const Status kBadEntry(StatusCode::kCorrupt, "malformed catalog entry");
const Status kDuplicateName(StatusCode::kCorrupt, "two schema objects share a name");

}  // namespace

std::string catalog_key(std::string_view type, std::string_view name) {
  // Triggers have their own namespace; tables, indexes and views share one.
  std::string key(1, type == "trigger" ? 't' : 'o');
  for (const char c : name) key += c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c;
  return key;
}

std::string encode_entry(const CatalogEntry& entry) {
  return sqlite_format::encode_record({Value::of_text(entry.type), Value::of_text(entry.name),
                                       Value::of_text(entry.table_name), Value::of_integer(entry.root_page),
                                       Value::of_text(entry.sql)});
}

Result<CatalogEntry> decode_entry(std::string_view value) {
  const auto record =
      sqlite_format::decode_record(reinterpret_cast<const std::uint8_t*>(value.data()), value.size());
  if (!record.ok()) return record.status();
  const std::vector<Value>& v = record.value();
  if (v.size() != 5 || v[0].type != Value::Type::kText || v[1].type != Value::Type::kText ||
      v[2].type != Value::Type::kText || v[3].type != Value::Type::kInteger || v[4].type != Value::Type::kText) {
    return kBadEntry;
  }
  return CatalogEntry{v[0].bytes, v[1].bytes, v[2].bytes, v[3].integer, v[4].bytes};
}

// --- CatalogBase ------------------------------------------------------------------------

Result<std::optional<std::string>> CatalogBase::get(std::string_view key) {
  const auto it = rows_.find(key);
  if (it == rows_.end()) return std::optional<std::string>();
  return it->second;
}

Result<TableBase::Rows> CatalogBase::scan(const KeyRange& range, std::size_t max_rows) {
  Rows out;
  auto it = range.start ? (range.start_inclusive ? rows_.lower_bound(*range.start) : rows_.upper_bound(*range.start))
                        : rows_.begin();
  for (; it != rows_.end(); ++it) {
    if (range.end && it->first >= *range.end) break;
    if (!it->second) continue;  // deleted
    if (out.rows.size() == max_rows) {
      out.more = true;
      break;
    }
    out.rows.emplace_back(it->first, *it->second);
  }
  return out;
}

Status CatalogBase::begin_commit() {
  // The previous commit succeeded: nothing to put back, and its deleted
  // rows can go.
  undo_.clear();
  for (auto it = rows_.begin(); it != rows_.end();) {
    it = it->second ? std::next(it) : rows_.erase(it);
  }
  return Status::Ok();
}

Status CatalogBase::apply(const StagedWrites& writes) {
  undo_.reserve(undo_.size() + writes.size());
  for (const auto& write : writes) {
    auto it = rows_.find(write.first);
    Undo undo;
    undo.key = write.first;
    if (it == rows_.end()) {
      undo.added = true;
      it = rows_.emplace(write.first, std::optional<std::string>()).first;
    }
    std::optional<std::string> next = write.second;  // copies before anything changes
    undo.value = std::move(it->second);
    it->second = std::move(next);
    undo_.push_back(std::move(undo));  // cannot throw: reserved
  }
  return Status::Ok();
}

void CatalogBase::abandon() noexcept {
  // In reverse order: a row apply() added is erased; any other gets back
  // the value it had (moved, not copied: nothing allocates).
  for (auto it = undo_.rbegin(); it != undo_.rend(); ++it) {
    const auto row = rows_.find(it->key);
    if (row == rows_.end()) continue;
    if (it->added) {
      rows_.erase(row);
    } else {
      row->second = std::move(it->value);
    }
  }
  undo_.clear();
}

// --- Catalog ----------------------------------------------------------------------------

Result<std::unique_ptr<Catalog>> Catalog::load(const std::vector<SchemaEntry>& schema) {
  std::map<std::string, std::string> rows;
  for (const SchemaEntry& entry : schema) {
    std::string key = catalog_key(entry.type, entry.name);
    const CatalogEntry e{entry.type, entry.name, entry.table_name, entry.root_page, entry.sql};
    if (!rows.emplace(std::move(key), encode_entry(e)).second) return kDuplicateName;
  }
  auto base = std::make_unique<CatalogBase>(std::move(rows));
  CatalogBase* raw = base.get();
  return std::unique_ptr<Catalog>(new Catalog(std::make_unique<VersionedTable>(std::move(base)), raw));
}

void Catalog::add_committed(const CatalogEntry& entry) {
  std::string key = catalog_key(entry.type, entry.name);
  std::string value = encode_entry(entry);
  CatalogBase* base = base_;
  table_->update_base([&](TableBase&) { base->set(std::move(key), std::move(value)); });
}

}  // namespace catalog
}  // namespace sqlite_mt
