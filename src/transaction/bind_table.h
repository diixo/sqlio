#ifndef SQLITE_MT_TRANSACTION_BIND_TABLE_H
#define SQLITE_MT_TRANSACTION_BIND_TABLE_H

// The binder's view of a table (roadmap M4-6): sql::BindTable from the
// catalog, as a transaction sees it (Database::resolve_table, a validated
// read, D22), with what the M4 subset cannot do with it yet:
// - unusable (UNSUPPORTED): a table with indexes, sqlite_sequence and the
//   sqlite_stat tables (M6), WITHOUT ROWID and STRICT tables, a table with
//   generated columns; a table a later commit dropped (SNAPSHOT_TOO_OLD);
// - unwritable (UNSUPPORTED, INSERT and UPDATE): CHECK, NOT NULL and ON
//   CONFLICT constraints, which M6 enforces.
// sqlite_schema (also sqlite_master) is read only.

#include "core/result.h"
#include "sql/binder.h"
#include "transaction/database.h"
#include "transaction/transaction_manager.h"

#include <optional>
#include <string>

namespace sqlite_mt {

// The table `name` as `txn` sees it; nothing if there is none.
Result<std::optional<sql::BindTable>> bind_table(Database& db, Transaction& txn, const std::string& name);

// The binder's view of a table already resolved (bind_table without the lookup).
sql::BindTable bind_table_of(const ResolvedTable& resolved);

// bind_table as the binder's lookup; `db` and `txn` must outlive it.
sql::TableLookup table_lookup(Database& db, Transaction& txn);

}  // namespace sqlite_mt

#endif  // SQLITE_MT_TRANSACTION_BIND_TABLE_H
