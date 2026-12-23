// libFuzzer target for b-tree and schema reading (roadmap M3-7; FR-DUR-05,
// NFR-SEC-01): the input is a database image. Reading its schema, scanning
// the tables and indexes it names and classifying it must fail cleanly or
// succeed, never read out of bounds, loop or use unbounded memory.

#include "storage/btree.h"
#include "storage/pager.h"
#include "storage/schema.h"
#include "vfs/memory_vfs.h"

#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <string>

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size) {
  using namespace sqlite_mt;
  if (size > (std::size_t{1} << 20)) return 0;
  MemoryVfs vfs;
  auto file = std::move(vfs.open("db", {true, false})).value();
  if (!file->write_at(0, ByteView(data, size)).ok()) return 0;
  PagerOptions options;
  options.cache_bytes = 8 * 65536;
  auto opened = Pager::open(*file, options);
  if (!opened.ok()) return 0;
  Pager& pager = *opened.value();
  (void)classify_file(pager);
  const auto schema = read_schema(pager);
  if (!schema.ok()) return 0;
  int scanned = 0;
  for (const SchemaEntry& entry : schema.value()) {
    if (entry.root_page <= 1 || entry.root_page > pager.page_count() || ++scanned > 8) continue;
    const auto root = static_cast<PageNumber>(entry.root_page);
    if (entry.type == "table") {
      const auto visit = [](std::int64_t, const std::string&) { return Status::Ok(); };
      (void)btree::scan_table(pager, root, visit);
      (void)btree::scan_table_from(pager, root, std::numeric_limits<std::int64_t>::max(), visit, nullptr, true);
      (void)btree::find_row(pager, root, 1);
    } else if (entry.type == "index") {
      (void)btree::scan_index(pager, root, [](const std::string&) { return Status::Ok(); });
    }
  }
  return 0;
}
