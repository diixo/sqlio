#include "transaction/catalog_lookup.h"

#include <utility>

namespace sqlite_mt {

Result<std::optional<catalog::CatalogEntry>> find_in_catalog(Transaction& txn, catalog::Catalog& catalog,
                                                             std::string_view name) {
  const Result<Lookup> lookup = txn.get(catalog.table(), catalog::catalog_key("table", name));
  if (!lookup.ok()) return lookup.status();
  if (!lookup.value().error.ok()) return lookup.value().error;
  if (!lookup.value().found) return std::optional<catalog::CatalogEntry>();
  Result<catalog::CatalogEntry> entry = catalog::decode_entry(lookup.value().value);
  if (!entry.ok()) return entry.status();
  return std::optional<catalog::CatalogEntry>(std::move(entry).value());
}

}  // namespace sqlite_mt
