#include "catalog/catalog.h"

#include "format/sqlite_codec.h"
#include "storage/staged_writes.h"

#include <algorithm>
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
                                       Value::of_text(entry.sql),
                                       Value::of_integer(static_cast<std::int64_t>(entry.object_id))});
}

Result<CatalogEntry> decode_entry(std::string_view value) {
  const auto record =
      sqlite_format::decode_record(reinterpret_cast<const std::uint8_t*>(value.data()), value.size());
  if (!record.ok()) return record.status();
  const std::vector<Value>& v = record.value();
  if (v.size() != 6 || v[0].type != Value::Type::kText || v[1].type != Value::Type::kText ||
      v[2].type != Value::Type::kText || v[3].type != Value::Type::kInteger || v[4].type != Value::Type::kText ||
      v[5].type != Value::Type::kInteger) {
    return kBadEntry;
  }
  return CatalogEntry{v[0].bytes, v[1].bytes, v[2].bytes, v[3].integer, v[4].bytes,
                      static_cast<std::uint64_t>(v[5].integer)};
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
  if (files_ != nullptr) files_->begin();
  return Status::Ok();
}

std::optional<std::int64_t> CatalogBase::created_root(std::uint64_t object_id) const {
  std::lock_guard<std::mutex> guard(roots_mutex_);
  const auto it = created_roots_.find(object_id);
  if (it == created_roots_.end()) return std::nullopt;
  return it->second;
}

void CatalogBase::change(const std::string& key, std::optional<std::string> value) {
  undo_.reserve(undo_.size() + 1);
  auto it = rows_.find(key);
  Undo undo;
  undo.key = key;
  if (it == rows_.end()) {
    undo.added = true;
    it = rows_.emplace(key, std::optional<std::string>()).first;
  }
  undo.value = std::move(it->second);
  it->second = std::move(value);
  undo_.push_back(std::move(undo));  // cannot throw: reserved
}

Status CatalogBase::apply(const StagedWrites& writes) {
  // What changes: an entry whose object is gone (dropped, or replaced by
  // another under its name) is dropped; one whose object is new is
  // created. The file is written first, every drop before any create, and
  // the entries change only once it all succeeded.
  std::vector<std::pair<std::string, std::optional<std::string>>> next;
  std::vector<CatalogEntry> drops;
  std::vector<std::pair<std::uint64_t, std::size_t>> creates;  // object id, index into next
  for (const auto& write : writes) {
    const auto it = rows_.find(write.first);
    std::optional<CatalogEntry> old_entry;
    if (it != rows_.end() && it->second) {
      Result<CatalogEntry> decoded = decode_entry(*it->second);
      if (!decoded.ok()) return decoded.status();
      old_entry = std::move(decoded).value();
    }
    std::optional<CatalogEntry> new_entry;
    if (write.second) {
      Result<CatalogEntry> decoded = decode_entry(*write.second);
      if (!decoded.ok()) return decoded.status();
      new_entry = std::move(decoded).value();
    }
    if (old_entry && (!new_entry || new_entry->object_id != old_entry->object_id)) drops.push_back(*old_entry);
    if (new_entry && (!old_entry || new_entry->object_id != old_entry->object_id)) {
      creates.emplace_back(new_entry->object_id, next.size());
    }
    next.emplace_back(write.first, write.second);
  }
  std::vector<CatalogEntry> also;
  if (files_ != nullptr) {
    for (const CatalogEntry& entry : drops) {
      const Status dropped = files_->drop(entry);
      if (!dropped.ok()) return dropped;
    }
    // In the order the transaction created them: object ids grow.
    std::sort(creates.begin(), creates.end());
    for (const auto& create : creates) {
      const std::size_t i = create.second;
      CatalogEntry entry = decode_entry(*next[i].second).value();
      const Result<std::int64_t> root = files_->create(entry, &also);
      if (!root.ok()) return root.status();
      entry.root_page = root.value();
      next[i].second = encode_entry(entry);
      std::lock_guard<std::mutex> guard(roots_mutex_);
      created_roots_[entry.object_id] = root.value();
    }
  }
  // An entry the file needed besides (sqlite_sequence) is added unless the
  // transaction staged it itself, which then names it with its root.
  for (const CatalogEntry& entry : also) {
    std::string key = catalog_key(entry.type, entry.name);
    const bool staged = std::any_of(next.begin(), next.end(), [&key](const auto& n) { return n.first == key && n.second; });
    if (!staged) next.emplace_back(std::move(key), encode_entry(entry));
  }
  for (auto& change_to : next) change(change_to.first, std::move(change_to.second));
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
  if (files_ != nullptr) files_->abandon();
}

// --- Catalog ----------------------------------------------------------------------------

Result<std::unique_ptr<Catalog>> Catalog::load(const std::vector<SchemaEntry>& schema) {
  std::map<std::string, std::string> rows;
  std::uint64_t object_id = 0;
  for (const SchemaEntry& entry : schema) {
    std::string key = catalog_key(entry.type, entry.name);
    const CatalogEntry e{entry.type, entry.name, entry.table_name, entry.root_page, entry.sql, ++object_id};
    if (!rows.emplace(std::move(key), encode_entry(e)).second) return kDuplicateName;
  }
  auto base = std::make_unique<CatalogBase>(std::move(rows));
  CatalogBase* raw = base.get();
  return std::unique_ptr<Catalog>(
      new Catalog(std::make_unique<VersionedTable>(std::move(base), kCatalogTableId), raw, object_id + 1));
}

}  // namespace catalog
}  // namespace sqlite_mt
