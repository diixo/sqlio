#include "storage/durable_table.h"

#include "core/test_points.h"
#include "format/sqlite_codec.h"
#include "storage/btree.h"
#include "storage/btree_write.h"
#include "storage/rowid.h"
#include "storage/schema.h"

#include <algorithm>
#include <cctype>
#include <limits>
#include <string_view>

namespace sqlite_mt {
namespace {

constexpr Status kNoSuchTable(StatusCode::kNotFound, "no such table");
constexpr Status kIndexedTable(StatusCode::kUnsupported,
                               "a table with indexes is not yet written transactionally (M6)");
constexpr Status kNoSequenceTable(StatusCode::kUnsupported, "an AUTOINCREMENT table without sqlite_sequence");
constexpr Status kSequenceTable(StatusCode::kUnsupported,
                                "sqlite_sequence is kept by sqlite-mt, not opened as a table");
constexpr Status kNotARowidKey(StatusCode::kMisuse, "a durable table's keys are encoded row ids");
constexpr Status kReadOnlyTable(StatusCode::kUnsupported, "the table is read-only for sqlite-mt");
constexpr Status kPendingCommit(StatusCode::kMisuse, "an earlier commit's changes are not durable yet");

std::string upper(std::string s) {
  std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return static_cast<char>(std::toupper(c)); });
  return s;
}

bool same_name(const std::string& a, const std::string& b) { return upper(a) == upper(b); }

Result<std::int64_t> rowid_of(std::string_view key) {
  if (key.size() != 8) return kNotARowidKey;
  return decode_rowid(key);
}

ByteView view(const std::string& s) { return ByteView(reinterpret_cast<const std::uint8_t*>(s.data()), s.size()); }

// The rowid and value of `name`'s row in sqlite_sequence, if it has one.
struct SequenceRow {
  std::optional<std::int64_t> rowid;
  std::int64_t seq = 0;
};
Result<SequenceRow> find_sequence(Pager& pager, PageNumber root, const std::string& name) {
  SequenceRow found;
  // Names are compared as UTF-8, as read_schema gives them (a UTF-16
  // database stores them in UTF-16).
  const std::uint32_t encoding = pager.header().text_encoding;
  const auto as_utf8 = [encoding](const std::string& bytes) {
    return encoding == 2 || encoding == 3 ? sqlite_format::utf16_to_utf8(bytes, encoding == 3) : bytes;
  };
  const Status scanned = btree::scan_table(pager, root, [&](std::int64_t rowid, const std::string& payload) {
    const Result<std::vector<sqlite_format::Value>> values = sqlite_format::decode_record(
        reinterpret_cast<const std::uint8_t*>(payload.data()), payload.size());
    if (!values.ok()) return values.status();
    // As sqlite3AutoincrementBegin: the first row whose name equals the
    // table's, compared as bytes.
    if (!found.rowid.has_value() && values.value().size() >= 2 &&
        values.value()[0].type == sqlite_format::Value::Type::kText && as_utf8(values.value()[0].bytes) == name &&
        values.value()[1].type == sqlite_format::Value::Type::kInteger) {
      found.rowid = rowid;
      found.seq = values.value()[1].integer;
    }
    return Status::Ok();
  });
  if (!scanned.ok()) return scanned;
  return found;
}

}  // namespace

Result<std::unique_ptr<BtreeTableBase>> BtreeTableBase::open(Pager& pager, const std::string& name) {
  const Result<std::vector<SchemaEntry>> schema = read_schema(pager);
  if (!schema.ok()) return schema.status();
  const SchemaEntry* table = nullptr;
  const SchemaEntry* sequence = nullptr;
  for (const SchemaEntry& e : schema.value()) {
    if (e.type == "table" && same_name(e.name, name)) table = &e;
    if (e.type == "table" && same_name(e.name, "sqlite_sequence")) sequence = &e;
  }
  if (table == nullptr) return kNoSuchTable;
  // Commits of AUTOINCREMENT tables write it under their own latches.
  if (table == sequence) return kSequenceTable;
  const Result<TableDefinition> definition = table_definition(pager, table->name);
  if (definition.ok() && !definition.value().indexes.empty()) return kIndexedTable;

  std::unique_ptr<BtreeTableBase> base(new BtreeTableBase(pager, static_cast<PageNumber>(table->root_page)));
  base->name_ = table->name;
  base->writable_ = btree::table_is_writable(pager, table->name).ok();
  base->autoincrement_ = upper(table->sql).find("AUTOINCREMENT") != std::string::npos;
  const Result<std::optional<std::int64_t>> largest = btree::max_rowid(pager, base->root_);
  if (!largest.ok()) return largest.status();
  base->counter_floor_ = std::max<std::int64_t>(0, largest.value().value_or(0));
  if (base->autoincrement_) {
    if (sequence == nullptr) return kNoSequenceTable;
    base->sequence_root_ = static_cast<PageNumber>(sequence->root_page);
    const Result<SequenceRow> row = find_sequence(pager, base->sequence_root_, base->name_);
    if (!row.ok()) return row.status();
    base->sequence_ = base->pending_sequence_ = row.value().seq;
    base->counter_floor_ = std::max(base->counter_floor_, row.value().seq);
  }
  return base;
}

std::unique_ptr<BtreeTableBase> BtreeTableBase::fresh(Pager& pager, const std::string& name, bool autoincrement) {
  std::unique_ptr<BtreeTableBase> base(new BtreeTableBase(pager, 0));
  base->name_ = name;
  base->writable_ = true;
  base->autoincrement_ = autoincrement;
  return base;
}

Result<std::optional<std::string>> BtreeTableBase::get(std::string_view key) {
  if (root_ == 0) return std::optional<std::string>();  // created, not committed yet
  const Result<std::int64_t> rowid = rowid_of(key);
  if (!rowid.ok()) return rowid.status();
  return btree::find_row(pager_, root_, rowid.value());
}

namespace {

// encode_rowid(rowid) < end, without building the key (M4.5-6: once a row).
bool below_end(std::int64_t rowid, const std::string& end) {
  const std::uint64_t u = static_cast<std::uint64_t>(rowid) ^ (std::uint64_t{1} << 63);
  char key[8];
  for (int i = 0; i < 8; ++i) key[i] = static_cast<char>((u >> (8 * (7 - i))) & 0xFF);
  return std::string_view(key, 8) < std::string_view(end);
}

}  // namespace

Result<TableBase::Rows> BtreeTableBase::scan(const KeyRange& range, std::size_t max_rows) {
  Rows result;
  if (root_ == 0) return result;  // created, not committed yet
  result.rows.reserve(std::min<std::size_t>(max_rows, 1024));
  // Range bounds are any byte strings (a scan resumes "after a key" with an
  // end of key + '\0'); the keys are 8-byte encoded row ids, compared as
  // bytes. The first row id to read is the smallest key the start admits.
  std::int64_t first = std::numeric_limits<std::int64_t>::min();
  if (range.start.has_value()) {
    const std::string& s = *range.start;
    std::uint64_t candidate = 0;
    for (std::size_t i = 0; i < 8; ++i) {
      candidate = (candidate << 8) | (i < s.size() ? static_cast<unsigned char>(s[i]) : 0u);
    }
    // A shorter start: its zero-padded form is the smallest key above it.
    // A longer one: keys equal to its first 8 bytes are below it. An
    // 8-byte one excludes itself when exclusive.
    if (s.size() > 8 || (s.size() == 8 && !range.start_inclusive)) {
      if (candidate == std::numeric_limits<std::uint64_t>::max()) return result;  // nothing after it
      ++candidate;
    }
    std::string encoded(8, '\0');
    for (int i = 7; i >= 0; --i, candidate >>= 8) encoded[static_cast<std::size_t>(i)] = static_cast<char>(candidate & 0xFF);
    first = decode_rowid(encoded).value();
  }
  bool stop = false;
  const Status scanned = btree::scan_table_from(
      pager_, root_, first,
      [&](std::int64_t rowid, std::string& payload) {
        SQLITE_MT_TEST_POINT("storage.durable_table.scan.row");
        if (range.end.has_value() && !below_end(rowid, *range.end)) {
          stop = true;
          return Status::Ok();
        }
        if (result.rows.size() == max_rows) {  // one more row exists
          result.more = true;
          stop = true;
          return Status::Ok();
        }
        result.rows.emplace_back(encode_rowid(rowid), std::move(payload));  // the scan's own copy
        return Status::Ok();
      },
      &stop);
  if (!scanned.ok()) return scanned;
  return result;
}

Status BtreeTableBase::write_sequence(std::int64_t seq) {
  const Result<SequenceRow> row = find_sequence(pager_, sequence_root_, name_);
  if (!row.ok()) return row.status();
  std::int64_t rowid = 0;
  if (row.value().rowid.has_value()) {
    rowid = *row.value().rowid;
  } else {
    const Result<std::optional<std::int64_t>> largest = btree::max_rowid(pager_, sequence_root_);
    if (!largest.ok()) return largest.status();
    rowid = largest.value().value_or(0) + 1;
  }
  const std::uint32_t format = pager_.header().schema_format == 0 ? 4 : pager_.header().schema_format;
  const std::string record = sqlite_format::encode_record(
      {sqlite_format::Value::of_text(name_), sqlite_format::Value::of_integer(seq)}, format);
  return btree::insert_row(pager_, sequence_root_, rowid, view(record));
}

Status BtreeTableBase::begin_commit() {
  if (pager_.has_changes()) return kPendingCommit;
  sequence_ = pending_sequence_;  // the previous commit's value is committed now
  applied_ = false;
  commit_inserted_ = std::numeric_limits<std::int64_t>::min();
  return Status::Ok();
}

Status BtreeTableBase::apply(const StagedWrites& writes) {
  if (!writable_) return kReadOnlyTable;
  if (root_ == 0) return Status(StatusCode::kMisuse, "a created table's commit gave it no root page");
  applied_ = true;
  for (const auto& write : writes) {
    const Result<std::int64_t> rowid = rowid_of(write.first);
    if (!rowid.ok()) return rowid.status();
    if (write.second.has_value()) {
      const Status inserted = btree::insert_row(pager_, root_, rowid.value(), view(*write.second));
      if (!inserted.ok()) return inserted;
    } else {
      const Result<bool> deleted = btree::delete_row(pager_, root_, rowid.value());
      if (!deleted.ok()) return deleted.status();
    }
  }
  // sqlite_sequence follows the rows INSERT statements inserted, not every
  // row written (an UPDATE moving a row past it leaves it, as in SQLite).
  if (autoincrement_ && commit_inserted_ > pending_sequence_) {
    const Status written = write_sequence(commit_inserted_);
    if (!written.ok()) return written;
    pending_sequence_ = commit_inserted_;
  }
  return Status::Ok();
}

void BtreeTableBase::abandon() noexcept {
  pager_.discard();  // only this commit's changes are pending (begin_commit)
  if (applied_) pending_sequence_ = sequence_;
  applied_ = false;
}

Status delete_sequence_row(Pager& pager, const std::string& name) {
  const Result<std::vector<SchemaEntry>> schema = read_schema(pager);
  if (!schema.ok()) return schema.status();
  for (const SchemaEntry& e : schema.value()) {
    if (e.type != "table" || !same_name(e.name, "sqlite_sequence")) continue;
    // Every row of the name, as SQLite's DELETE ... WHERE name=%Q does.
    for (;;) {
      const Result<SequenceRow> row = find_sequence(pager, static_cast<PageNumber>(e.root_page), name);
      if (!row.ok()) return row.status();
      if (!row.value().rowid.has_value()) return Status::Ok();
      const Result<bool> deleted = btree::delete_row(pager, static_cast<PageNumber>(e.root_page), *row.value().rowid);
      if (!deleted.ok()) return deleted.status();
    }
  }
  return Status::Ok();
}

Result<std::unique_ptr<VersionedTable>> open_durable_table(Pager& pager, const std::string& name) {
  Result<std::unique_ptr<BtreeTableBase>> base = BtreeTableBase::open(pager, name);
  if (!base.ok()) return base.status();
  const std::int64_t floor = base.value()->counter_floor();
  auto table = std::make_unique<VersionedTable>(std::unique_ptr<TableBase>(std::move(base).value()));
  table->rowids().advance_past(floor);
  return table;
}

}  // namespace sqlite_mt
