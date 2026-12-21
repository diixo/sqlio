#ifndef SQLITE_MT_TRANSACTION_CATALOG_LOOKUP_H
#define SQLITE_MT_TRANSACTION_CATALOG_LOOKUP_H

// Name lookups in the catalog inside a transaction (roadmap M4-4; owner
// decision D22): each is a point read the transaction validates at commit,
// whether the name is found or not.

#include "catalog/catalog.h"
#include "core/result.h"
#include "transaction/transaction_manager.h"

#include <optional>
#include <string_view>

namespace sqlite_mt {

// The table, index or view named `name` at the transaction's snapshot (or
// in its own catalog writes), or nullopt.
Result<std::optional<catalog::CatalogEntry>> find_in_catalog(Transaction& txn, catalog::Catalog& catalog,
                                                             std::string_view name);

}  // namespace sqlite_mt

#endif  // SQLITE_MT_TRANSACTION_CATALOG_LOOKUP_H
