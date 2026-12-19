// libFuzzer target for the pager (roadmap M3-6; FR-DUR-05, NFR-SEC-01): the
// input is a database image. Opening it, walking its freelist and reading
// its first pages must fail cleanly or succeed, never read out of bounds or
// use unbounded memory. A violated invariant aborts.

#include "format/database_header.h"
#include "storage/pager.h"
#include "vfs/memory_vfs.h"

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <memory>

namespace {

void require(bool condition, const char* what) {
  if (!condition) {
    std::fprintf(stderr, "pager_fuzz: invariant violated: %s\n", what);
    std::abort();
  }
}

}  // namespace

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size) {
  using namespace sqlite_mt;
  if (size > (std::size_t{1} << 20)) return 0;  // keep images small

  // The header encodes back byte for byte (for the fields it keeps).
  if (size >= sqlite_format::kHeaderSize) {
    const auto header = sqlite_format::parse_header(data);
    if (header.ok()) {
      const auto once = sqlite_format::encode_header(header.value());
      const auto reparsed = sqlite_format::parse_header(once.data());
      require(reparsed.ok(), "an encoded header parses");
      require(sqlite_format::encode_header(reparsed.value()) == once, "header round trip");
    }
  }

  MemoryVfs vfs;
  auto file = std::move(vfs.open("db", {true, false})).value();
  if (!file->write_at(0, ByteView(data, size)).ok()) return 0;
  PagerOptions options;
  options.cache_bytes = 4 * 65536;
  auto opened = Pager::open(*file, options);
  if (!opened.ok()) return 0;
  Pager& pager = *opened.value();
  require(pager.is_new() == (size == 0), "only an empty file is new");
  if (pager.is_new()) return 0;
  require(std::uint64_t{pager.page_count()} * pager.page_size() < size + pager.page_size(),
          "page count within the file");
  const auto free = pager.freelist();
  if (free.ok()) require(free.value().size() == pager.header().freelist_count, "freelist length");
  for (PageNumber n = 1; n <= pager.page_count() && n <= 16; ++n) {
    const auto page = pager.page(n);
    if (page.ok()) require(page.value()->size() == pager.page_size(), "page size");
  }
  return 0;
}
