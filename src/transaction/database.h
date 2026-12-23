#ifndef SQLITE_MT_TRANSACTION_DATABASE_H
#define SQLITE_MT_TRANSACTION_DATABASE_H

// A SQLite format 3 database with concurrent transactions on its tables
// (roadmap M3-12b): open_storage (recovery), durable tables (M3-12a), and a
// TransactionManager whose commits go through the WAL: appended in the
// commit critical section, synced after it (group commit), published and
// acknowledged once durable. Checkpoints and DDL run inside the commit
// critical section.

#include "catalog/catalog.h"
#include "schema/table_schema.h"
#include "core/result.h"
#include "sql/ast.h"
#include "storage/durable_table.h"
#include "storage/storage.h"
#include "storage/versioned_table.h"
#include "transaction/commit_log.h"
#include "transaction/transaction_manager.h"
#include "vfs/vfs.h"

#include <atomic>
#include <list>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>

namespace sqlite_mt {

// A CommitLog over a Pager with a WAL.
class PagerCommitLog final : public CommitLog {
 public:
  explicit PagerCommitLog(Pager& pager, std::uint64_t autocheckpoint_frames)
      : pager_(pager), autocheckpoint_frames_(autocheckpoint_frames) {}
  Status append() override { return pager_.write_commit(); }
  Status sync() override { return pager_.sync(); }
  bool checkpoint_due() override;
  Status checkpoint() override;

 private:
  Pager& pager_;
  const std::uint64_t autocheckpoint_frames_;
};

// A table a statement uses (roadmap M4-4): its catalog entry, its rows and
// its definition.
struct ResolvedTable {
  catalog::CatalogEntry entry;
  std::shared_ptr<const schemadef::TableSchema> schema;
  // Its rows, or nullptr with the reason in table_status: a table with
  // indexes is not opened for transactions until M6 (UNSUPPORTED).
  VersionedTable* table = nullptr;
  Status table_status;
};

class Database final : private catalog::CatalogFiles {
 public:
  // Opens (with `options.create`, creates) the database at `path`, with
  // recovery (open_storage). Commits need a writable database; a read-only
  // one is read through its WAL.
  static Result<std::unique_ptr<Database>> open(Vfs& vfs, const std::string& path,
                                                StorageOptions options = StorageOptions());

  Database(const Database&) = delete;
  Database& operator=(const Database&) = delete;
  // Closes as close() does, ignoring its error.
  ~Database();

  TransactionManager& manager() noexcept { return *manager_; }
  Pager& pager() noexcept { return *storage_.pager; }

  // The durable table `name` as last committed (opened once, then the same
  // object; its row id counter continues from the file). NOT_FOUND if there
  // is none; otherwise errors as open_durable_table. The pointer is the
  // database's: once the table is dropped, the next DDL statement may free
  // it unless a transaction or cursor uses it (resolve_table holds it for
  // its transaction).
  Result<VersionedTable*> table(const std::string& name);

  // CREATE TABLE in its own transaction (an autocommit statement, without
  // the retries of M4-9): `sql` is the statement, its table must be `name`.
  // Durable when it returns.
  Status create_table(const std::string& name, const std::string& sql);

  // --- Transactional DDL (roadmap M4-5; docs/sql/spec.md §2.1, §2.2) ---------------
  //
  // CREATE TABLE and DROP TABLE take effect when `txn` commits: its catalog
  // write is validated as any write (two transactions creating one name, or
  // a transaction that used a table and one that dropped it, conflict;
  // D22), and the commit writes the file (root pages, sqlite_schema rows,
  // sqlite_sequence, the schema cookie) with the rest of the commit. Until
  // then the change is `txn`'s own: a table it created is resolved and
  // written in it. A dropped table's pages are freed at commit; snapshots
  // taken before then that read it get SNAPSHOT_TOO_OLD (owner decision,
  // spec §9).

  // CREATE TABLE `create` (parsed from `text`): ERROR for what SQLite
  // refuses (a name taken, a reserved name, duplicate columns, ...);
  // UNSUPPORTED outside spec §2.1 (constraints other than the rowid's
  // PRIMARY KEY, WITHOUT ROWID, STRICT, another schema); CONFLICT if a
  // concurrent commit created the name; a no-op for IF NOT EXISTS when the
  // table exists.
  Status create_table(Transaction& txn, const sql::CreateTable& create, std::string_view text);
  // The same from SQL text (one CREATE TABLE statement).
  Status create_table(Transaction& txn, std::string_view sql);

  // DROP TABLE [IF EXISTS] `name`: ERROR if there is no such table (unless
  // `if_exists`) or for sqlite_schema and sqlite_sequence; UNSUPPORTED for a
  // table with indexes (M6). Forgets `txn`'s writes to the table.
  Status drop_table(Transaction& txn, const std::string& name, bool if_exists);

  // The checks of create_table and drop_table without their writes, so
  // that preparing a DDL statement fails as SQLite's prepare does (M4-8).
  Status check_create_table(Transaction& txn, const sql::CreateTable& create, std::string_view text);
  Status check_drop_table(Transaction& txn, const std::string& name, bool if_exists);

  // The table `name` as `txn` sees it, the catalog lookup recorded as a read
  // the transaction validates (D22): a concurrent commit that changes,
  // creates or drops the name makes `txn` conflict. nullopt if no table has
  // that name (an index of that name is no table either); sqlite_schema and
  // sqlite_master are the schema table (rows from M4-8); UNSUPPORTED for a
  // view and for the temp schema's names; the catalog's error if sqlite_schema could not be read when the
  // database opened (CORRUPT), or the definition's if it cannot be parsed.
  // Whether its rows can be used is ResolvedTable::table_status.
  Result<std::optional<ResolvedTable>> resolve_table(Transaction& txn, const std::string& name);

  // The catalog, or why sqlite_schema could not be read at open.
  Result<catalog::Catalog*> catalog();

  // OK if statements may write (the database is open for writing and its
  // file writable for sqlite-mt); UNSUPPORTED otherwise.
  Status writable() const { return check_writable(); }

  // The file's text encoding (1 UTF-8, 2 UTF-16le, 3 UTF-16be) and schema
  // format, as when it was opened (a new file: UTF-8, format 4). They do
  // not change while it is open; reading them takes no lock.
  std::uint32_t text_encoding() const noexcept { return text_encoding_; }
  std::uint32_t schema_format() const noexcept { return schema_format_; }

  // The parsed table definitions kept (M4.5-7): at most kMaxCachedSchemas
  // of them and kMaxCachedSchemaText bytes of CREATE TABLE text, the least
  // recently used dropped first; a definition still in use lives on with
  // its holders, and is parsed again when next looked up. For tests.
  static constexpr std::size_t kMaxCachedSchemas = 256;
  static constexpr std::size_t kMaxCachedSchemaText = 4 * 1024 * 1024;
  std::size_t cached_schemas() const;
  std::size_t cached_schema_text() const;

  // A checkpoint, between commits.
  Result<CheckpointResult> checkpoint(CheckpointMode mode);

  // After a commit (api::Session calls it): every kGcEveryCommits commits,
  // one garbage collection run over every table and the catalog (ADR-0001
  // "Garbage collection", FR-TX-08), in the calling thread, with the
  // default limits (no snapshot is expired: versions no snapshot can see
  // are reclaimed). A run already going in another thread is not waited
  // for. Never throws (out of memory: a later run continues).
  void after_commit() noexcept;
  static constexpr std::uint64_t kGcEveryCommits = 64;

  // Checkpoints (TRUNCATE) and deletes the WAL, as SQLite closes a WAL
  // database (close_storage). Commits already accepted finish first (they
  // become durable); a commit that starts later fails with MISUSE, and so
  // do table(), create_table() and checkpoint() racing the close. No
  // transaction, cursor or table may be used once close() returned.
  // NO_MEMORY if it ran out of memory: the WAL is kept for the next open to
  // recover, and the file stays open (and locked) until the Database is
  // destroyed.
  Status close();

 private:
  Database() = default;

  // CatalogFiles: a commit's catalog changes into the file (M4-5).
  Status drop(const catalog::CatalogEntry& entry) override;
  Result<std::int64_t> create(const catalog::CatalogEntry& entry, std::vector<catalog::CatalogEntry>* also) override;
  void begin() noexcept override;
  void abandon() noexcept override;

  // The catalog entry `name` as last committed (installed), or nullopt.
  Result<std::optional<catalog::CatalogEntry>> committed_entry(const std::string& name);
  // The definition parsed from `sql`, cached by text.
  Result<std::shared_ptr<const schemadef::TableSchema>> schema_of(const std::string& sql);
  // The rows of catalog object `entry`, opened once; SNAPSHOT_TOO_OLD for
  // a table dropped (and its name maybe reused) since `entry` was read.
  // Shared, so that a caller holds the table before a DDL statement's
  // release_unreachable_tables can let it go.
  Result<std::shared_ptr<VersionedTable>> object_table(const catalog::CatalogEntry& entry);

 public:
  // How many table objects the database keeps (tests: memory stays bounded).
  std::size_t table_objects();

 private:
  // Refuses DDL on a database sqlite-mt may not write.
  Status check_writable() const;
  Status create_table_impl(Transaction& txn, const sql::CreateTable& create, std::string_view text, bool apply);
  // Lets go of the table objects nothing can reach through the catalog any
  // more (M4-14): a table whose drop committed, and a created one whose
  // creation never committed and that no transaction holds. Under the
  // commit mutex, so no commit is dropping or attaching meanwhile.
  void release_unreachable_tables();
  Status drop_table_impl(Transaction& txn, const std::string& name, bool if_exists, bool apply);

  Vfs* vfs_ = nullptr;
  std::string path_;
  Storage storage_;
  std::unique_ptr<PagerCommitLog> log_;
  std::unique_ptr<TransactionManager> manager_;
  // The table objects opened or created, by catalog object id. A dropped
  // table's object, and one whose creation will never commit, leave the map
  // at the next DDL statement (release_unreachable_tables); transactions and
  // cursors that still use one keep it alive (shared_ptr, VersionedTable).
  // Never held while waiting for the commit mutex: a commit's catalog
  // writes take it.
  std::mutex tables_mutex_;
  std::map<std::uint64_t, std::shared_ptr<VersionedTable>> tables_;
  std::map<std::uint64_t, BtreeTableBase*> created_bases_;  // tables created by transactions
  // The current commit's catalog changes, to undo if it fails (under the
  // commit mutex).
  std::vector<VersionedTable*> dropped_now_;
  std::vector<BtreeTableBase*> attached_now_;
  sqlite_format::Writability writability_;
  std::uint32_t text_encoding_ = 1;
  std::uint32_t schema_format_ = 4;
  std::unique_ptr<catalog::Catalog> catalog_;
  Status catalog_status_;  // why catalog_ is null
  mutable std::mutex schemas_mutex_;
  struct CachedSchema {
    std::shared_ptr<const schemadef::TableSchema> schema;
    std::list<const std::string*>::iterator position;  // in schemas_lru_
  };
  std::map<std::string, CachedSchema> schemas_;  // by CREATE TABLE text
  std::list<const std::string*> schemas_lru_;    // keys of schemas_, most recently used first
  std::size_t schemas_text_ = 0;                 // bytes of the keys
  std::atomic<bool> closed_{false};
  std::atomic<std::uint64_t> commits_since_gc_{0};
  std::atomic<bool> gc_running_{false};
};

}  // namespace sqlite_mt

#endif  // SQLITE_MT_TRANSACTION_DATABASE_H
