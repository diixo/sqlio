#ifndef SQLITE_MT_STORAGE_BTREE_H
#define SQLITE_MT_STORAGE_BTREE_H

// Reading the table and index b-trees of a SQLite format 3 file (roadmap
// M3-7; docs/file_format/spec.md §3-5). Every structure read from the file
// is bounds-checked; anything inconsistent is CORRUPT (FR-DUR-05).

#include "core/result.h"
#include "storage/pager.h"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>

namespace sqlite_mt {
namespace btree {

enum class PageType : std::uint8_t {
  kInteriorIndex = 2,
  kInteriorTable = 5,
  kLeafIndex = 10,
  kLeafTable = 13,
};

// SQLite's limit on b-tree depth (BTCURSOR_MAX_DEPTH): at most this many
// levels, root included; deeper is CORRUPT, which also ends any cycle.
inline constexpr int kMaxDepth = 20;

// One parsed b-tree page.
struct Page {
  PageNumber number = 0;
  PageRef bytes;
  PageType type = PageType::kLeafTable;
  std::size_t header_offset = 0;  // 100 on page 1
  std::uint16_t cell_count = 0;
  PageNumber right_child = 0;     // interior pages only

  bool is_leaf() const noexcept {
    return type == PageType::kLeafTable || type == PageType::kLeafIndex;
  }
  bool is_table() const noexcept {
    return type == PageType::kLeafTable || type == PageType::kInteriorTable;
  }
};

// Reads and checks a b-tree page: its type, its header, and that every cell
// pointer lies within the page's cell content area. The cell and freeblock
// layout is checked once, then trusted while the bytes do not change
// (Pager::mark_checked: a cached page while the cache keeps it, a page
// being written until modify() hands it out again or, with
// PagerOptions::trust_written_pages, past a writer's change that
// Pager::keep_checked vouches for).
Result<Page> read_page(Pager& pager, PageNumber number);

// One cell. `local` points into the page; `payload_size` counts the local
// bytes plus those on overflow pages.
struct Cell {
  PageNumber left_child = 0;  // interior pages
  std::int64_t rowid = 0;     // table pages
  std::uint64_t payload_size = 0;  // leaf table and index pages
  const std::uint8_t* local = nullptr;
  std::size_t local_size = 0;
  PageNumber first_overflow = 0;  // 0: no overflow
};

// The bytes of a payload of `payload_size` kept on the page itself
// (spec §3): X = U - 35 for table leaves, ((U - 12) * 64 / 255) - 23 for
// index pages, M = ((U - 12) * 32 / 255) - 23, K = M + (P - M) % (U - 4).
std::size_t local_payload_size(std::uint64_t payload_size, std::uint32_t usable_size,
                               bool table_leaf) noexcept;

Result<Cell> read_cell(const Page& page, std::uint16_t index, std::uint32_t usable_size);

// The whole payload of a cell, following its overflow chain. CORRUPT if the
// payload is larger than the database could hold (checked before anything
// is allocated) or the chain is broken. `overflow_budget`, if given, is the
// number of overflow pages a whole scan may still read (a well-formed tree
// reads each overflow page once); it is decremented.
Result<std::string> read_payload(Pager& pager, const Cell& cell,
                                 std::uint64_t* overflow_budget = nullptr);

// Calls `visit` for every row of the table b-tree rooted at `root`, in
// rowid order (strictly increasing, and within the range the interior keys
// give each subtree, else CORRUPT; a non-root page without cells is
// CORRUPT, as in SQLite). Stops at the first non-OK status from `visit` and returns
// it. `visit` may move the payload away.
Status scan_table(Pager& pager, PageNumber root,
                  const std::function<Status(std::int64_t rowid, std::string& payload)>& visit);

// Start at the first rowid >= first_rowid, or <= first_rowid in reverse,
// skipping subtrees before it in scan order. `visit` may set *stop (when
// given) to end the scan after the current row.
Status scan_table_from(Pager& pager, PageNumber root, std::int64_t first_rowid,
                       const std::function<Status(std::int64_t rowid, std::string& payload)>& visit,
                       const bool* stop = nullptr, bool reverse = false);

// The payload of the row with `rowid`, or nullopt if there is none.
Result<std::optional<std::string>> find_row(Pager& pager, PageNumber root, std::int64_t rowid);

// Calls `visit` for every entry of the index b-tree rooted at `root`, in
// b-tree order (interior cells carry entries too). Entry order itself is
// not checked here: it needs the index's collations (M3-8 / M4).
Status scan_index(Pager& pager, PageNumber root,
                  const std::function<Status(const std::string& payload)>& visit);

}  // namespace btree
}  // namespace sqlite_mt

#endif  // SQLITE_MT_STORAGE_BTREE_H
