#include "storage/storage.h"

#include "format/database_header.h"

namespace sqlite_mt {
namespace {

// The page size in the file's header, or the default when the header is
// missing or unreadable (the pager then rejects the file anyway).
Result<std::uint32_t> header_page_size(File& file) {
  std::uint8_t bytes[sqlite_format::kHeaderSize];
  const Result<std::size_t> got = file.read_at(0, bytes, sizeof bytes);
  if (!got.ok()) return got.status();
  if (got.value() < sizeof bytes) return sqlite_format::kDefaultPageSize;
  const Result<sqlite_format::DatabaseHeader> header = sqlite_format::parse_header(bytes);
  if (!header.ok()) return sqlite_format::kDefaultPageSize;
  return header.value().page_size;
}

constexpr Status kReadOnlyWal(StatusCode::kUnsupported,
                              "a database in WAL mode is held exclusively, which needs write access to it");

// Whether the database is in WAL mode for SQLite: a -wal file beside it, or
// header bytes 18 and 19 set to 2.
Result<bool> in_wal_mode(Vfs& vfs, File& file, const std::string& path) {
  const Result<bool> wal = vfs.exists(path + "-wal");
  if (!wal.ok()) return wal.status();
  if (wal.value()) return true;
  std::uint8_t versions[2] = {0, 0};
  const Result<std::size_t> got = file.read_at(18, versions, 2);
  if (!got.ok()) return got.status();
  return got.value() == 2 && (versions[0] == 2 || versions[1] == 2);
}

}  // namespace

Result<Storage> open_storage(Vfs& vfs, const std::string& path, const StorageOptions& options) {
  Storage storage;
  Result<std::unique_ptr<File>> file = vfs.open(path, {options.create && !options.read_only, options.read_only});
  if (!file.ok()) return file.status();
  storage.file = std::move(file).value();
  if (options.read_only) {
    // A shared lock keeps SQLite's writers out of a rollback-mode database,
    // but not out of one in WAL mode: they coordinate through the -shm file,
    // which sqlite-mt does not use, and could commit and checkpoint under
    // it. Such a database is held exclusively even when opened read-only,
    // through a handle that could write (nothing is written).
    const Result<bool> wal_mode = in_wal_mode(vfs, *storage.file, path);
    if (!wal_mode.ok()) return wal_mode.status();
    if (wal_mode.value()) {
      storage.file.reset();
      Result<std::unique_ptr<File>> writable = vfs.open(path, {false, false});
      if (!writable.ok()) return kReadOnlyWal;
      storage.file = std::move(writable).value();
    }
  }
  const Status locked = storage.file->lock_exclusive();
  if (!locked.ok()) return locked;

  const Result<std::uint32_t> page_size = header_page_size(*storage.file);
  if (!page_size.ok()) return page_size.status();
  const Result<JournalOutcome> journal =
      roll_back_hot_journal(vfs, *storage.file, path, page_size.value(), options.read_only);
  if (!journal.ok()) return journal.status();
  storage.journal = journal.value();

  const std::string wal_path = path + "-wal";
  const Result<bool> wal_exists = vfs.exists(wal_path);
  if (!wal_exists.ok()) return wal_exists.status();
  PagerOptions pager_options = options.pager;
  pager_options.wal_follows = wal_exists.value();
  pager_options.read_only = options.read_only;
  Result<std::unique_ptr<Pager>> pager = Pager::open(*storage.file, pager_options);
  if (!pager.ok()) return pager.status();
  storage.pager = std::move(pager).value();

  if (storage.pager->is_new()) {
    if (wal_exists.value() && !options.read_only) {  // SQLite deletes a WAL beside an empty database
      const Status removed = vfs.remove(wal_path);
      if (!removed.ok()) return removed;
      // Durable before anything is written, or a crash could bring the old
      // WAL back beside a database that is no longer empty.
      const Status synced = vfs.sync_directory(wal_path);
      if (!synced.ok()) return synced;
    }
    if (!options.create || options.read_only) return storage;
    Status status = storage.pager->initialize(options.new_page_size);
    if (status.ok()) status = storage.pager->flush();
    if (status.ok()) status = vfs.sync_directory(path);
    if (!status.ok()) return status;
  }

  const bool writable = !options.read_only && storage.pager->writable();
  if (!wal_exists.value() && !writable) return storage;  // read the file alone
  Result<std::unique_ptr<Wal>> wal = Wal::open(vfs, wal_path, storage.pager->page_size(), options.read_only);
  if (!wal.ok()) return wal.status();
  storage.wal = std::move(wal).value();
  if (storage.wal) {
    const Status used = storage.pager->use_wal(*storage.wal);
    if (!used.ok()) return used;
  }
  return storage;
}

Status close_storage(Vfs& vfs, Storage& storage, const std::string& path) {
  Status status = Status::Ok();
  bool remove_wal = false;
  if (storage.pager && storage.wal && storage.pager->writable()) {
    storage.pager->discard();
    const Result<CheckpointResult> done = storage.pager->checkpoint(CheckpointMode::kTruncate);
    if (done.ok()) {
      remove_wal = true;
    } else {
      status = done.status();
    }
  }
  storage.pager.reset();
  storage.wal.reset();
  if (remove_wal) {
    // SQLite deletes it without syncing the directory: if the deletion is
    // lost, an empty WAL is left, which counts as nothing.
    const Status removed = vfs.remove(path + "-wal");
    if (!removed.ok() && removed.code() != StatusCode::kNotFound) status = removed;
  }
  storage.file.reset();
  return status;
}

}  // namespace sqlite_mt
