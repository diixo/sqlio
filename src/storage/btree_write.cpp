#include "storage/btree_write.h"

#include "format/sqlite_codec.h"
#include "storage/btree.h"

#include <algorithm>
#include <optional>
#include <utility>

namespace sqlite_mt {
namespace btree {
namespace {

using sqlite_format::get_be;
using sqlite_format::get_varint;
using sqlite_format::put_be;
using sqlite_format::put_varint;
using Bytes = std::vector<std::uint8_t>;

constexpr Status kTooDeep(StatusCode::kCorrupt, "b-tree deeper than SQLite allows (or a cycle)");
constexpr Status kNotATable(StatusCode::kCorrupt, "expected a table b-tree");
constexpr Status kPayloadTooLarge(StatusCode::kLimitExceeded, "row larger than allowed");
constexpr Status kNoTable(StatusCode::kNotFound, "no such table");
constexpr Status kBrokenChain(StatusCode::kCorrupt, "overflow chain broken or looping");
constexpr Status kEmptyInterior(StatusCode::kCorrupt, "interior page without cells");
constexpr Status kNameTaken(StatusCode::kConstraint, "a schema object with that name exists");
constexpr Status kReservedName(StatusCode::kMisuse, "table names starting with sqlite_ are reserved");
constexpr Status kHasIndex(StatusCode::kUnsupported,
                           "writing a table that has indexes needs index b-tree writes (M3-8b)");

constexpr std::uint64_t kMaxPayload = 0x7FFFFFFF;

// One page's content as cells (raw bytes, as stored) plus, for interior
// pages, the right child. Cell bytes of table b-trees:
//   leaf: payload size, rowid, local payload, [first overflow page]
//   interior: left child (4 bytes), rowid key
struct Node {
  bool leaf = true;
  std::vector<Bytes> cells;
  PageNumber right_child = 0;
};

std::size_t header_size(bool leaf) { return leaf ? 8 : 12; }
std::size_t header_offset(PageNumber number) { return number == 1 ? 100 : 0; }

std::int64_t cell_rowid(const Bytes& cell, bool leaf) {
  std::size_t at = 0;
  if (!leaf) {
    at = 4;
  } else {
    at = get_varint(cell.data(), cell.size()).value().size;  // payload size
  }
  return static_cast<std::int64_t>(get_varint(cell.data() + at, cell.size() - at).value().value);
}

PageNumber cell_left_child(const Bytes& cell) { return static_cast<PageNumber>(get_be(cell.data(), 4)); }

Bytes interior_cell(PageNumber left_child, std::int64_t key) {
  Bytes cell(4 + sqlite_format::kMaxVarintSize);
  put_be(left_child, 4, cell.data());
  cell.resize(4 + put_varint(static_cast<std::uint64_t>(key), cell.data() + 4));
  return cell;
}

Result<Node> load(Pager& pager, PageNumber number) {
  const Result<Page> page = read_page(pager, number);
  if (!page.ok()) return page.status();
  if (!page.value().is_table()) return kNotATable;
  Node node;
  node.leaf = page.value().is_leaf();
  node.right_child = page.value().right_child;
  const std::uint32_t usable = pager.usable_size();
  const std::uint8_t* base = page.value().bytes->data();
  const std::size_t pointers = page.value().header_offset + header_size(node.leaf);
  for (std::uint16_t i = 0; i < page.value().cell_count; ++i) {
    const Result<Cell> cell = read_cell(page.value(), i, usable);
    if (!cell.ok()) return cell.status();
    const std::size_t start = get_be(base + pointers + 2 * std::size_t{i}, 2);
    std::size_t end = 0;
    if (node.leaf) {
      // The overflow pointer is there whenever the payload overflows, even
      // if a damaged file stores 0 in it.
      end = static_cast<std::size_t>(cell.value().local - base) + cell.value().local_size +
            (cell.value().local_size < cell.value().payload_size ? 4 : 0);
    } else {
      end = start + 4 + sqlite_format::varint_size(static_cast<std::uint64_t>(cell.value().rowid));
    }
    node.cells.emplace_back(base + start, base + end);
  }
  return node;
}

// Whether `cells` fit one page with this header position and kind.
bool fits(const std::vector<Bytes>& cells, std::size_t first, std::size_t count, bool leaf,
          std::size_t offset, std::uint32_t usable) {
  std::size_t used = offset + header_size(leaf) + 2 * count;
  for (std::size_t i = first; i < first + count; ++i) used += cells[i].size();
  return used <= usable;
}

// Writes cells [first, first + count) as the whole content of a page.
Status store(Pager& pager, PageNumber number, const Node& node, std::size_t first,
             std::size_t count, PageNumber right_child) {
  const Result<Bytes*> page = pager.modify(number);
  if (!page.ok()) return page.status();
  Bytes& bytes = *page.value();
  const std::size_t offset = header_offset(number);
  const std::uint32_t usable = pager.usable_size();
  std::fill(bytes.begin() + static_cast<std::ptrdiff_t>(offset), bytes.end(), std::uint8_t{0});
  std::uint8_t* h = bytes.data() + offset;
  h[0] = node.leaf ? 13 : 5;
  put_be(count, 2, h + 3);
  std::size_t content = usable;
  for (std::size_t i = 0; i < count; ++i) {
    const Bytes& cell = node.cells[first + i];
    content -= cell.size();
    std::copy(cell.begin(), cell.end(), bytes.begin() + static_cast<std::ptrdiff_t>(content));
    put_be(content, 2, h + header_size(node.leaf) + 2 * i);
  }
  put_be(content == 65536 ? 0 : content, 2, h + 5);
  if (!node.leaf) put_be(right_child, 4, h + 8);
  return Status::Ok();
}

// The cell for a row: local payload and an overflow chain for the rest.
Result<Bytes> make_leaf_cell(Pager& pager, std::int64_t rowid, ByteView payload) {
  if (payload.size() > kMaxPayload) return kPayloadTooLarge;
  const std::uint32_t usable = pager.usable_size();
  const std::size_t local = local_payload_size(payload.size(), usable, true);
  Bytes cell(2 * sqlite_format::kMaxVarintSize);
  std::size_t at = put_varint(payload.size(), cell.data());
  at += put_varint(static_cast<std::uint64_t>(rowid), cell.data() + at);
  cell.resize(at);
  cell.insert(cell.end(), payload.data(), payload.data() + local);
  if (local == payload.size()) return cell;
  // Overflow pages, written front to back.
  const std::size_t per_page = usable - 4;
  std::vector<PageNumber> chain;
  for (std::size_t done = local; done < payload.size(); done += per_page) {
    const Result<PageNumber> page = pager.allocate();
    if (!page.ok()) return page.status();
    chain.push_back(page.value());
  }
  for (std::size_t i = 0; i < chain.size(); ++i) {
    const Result<Bytes*> page = pager.modify(chain[i]);
    if (!page.ok()) return page.status();
    put_be(i + 1 < chain.size() ? chain[i + 1] : 0, 4, page.value()->data());
    const std::size_t start = local + i * per_page;
    const std::size_t n = std::min(per_page, payload.size() - start);
    std::copy(payload.data() + start, payload.data() + start + n, page.value()->begin() + 4);
  }
  const std::size_t tail = cell.size();
  cell.resize(tail + 4);
  put_be(chain.front(), 4, cell.data() + tail);
  return cell;
}

// Frees the overflow pages of a leaf cell.
Status free_overflow(Pager& pager, const Bytes& cell) {
  const Result<sqlite_format::Varint> size = get_varint(cell.data(), cell.size());
  if (!size.ok()) return size.status();
  const std::size_t local = local_payload_size(size.value().value, pager.usable_size(), true);
  if (local == size.value().value) return Status::Ok();
  PageNumber next = static_cast<PageNumber>(get_be(cell.data() + cell.size() - 4, 4));
  std::uint64_t remaining = size.value().value - local;
  const std::size_t per_page = pager.usable_size() - 4;
  // Check the whole chain before freeing anything: a damaged chain must not
  // put a page that is still in use on the freelist.
  std::vector<PageNumber> chain;
  std::vector<bool> seen(std::size_t{pager.page_count()} + 1, false);
  for (std::uint64_t left = remaining; left > 0;) {
    if (next == 0 || next > pager.page_count() || seen[next]) return kBrokenChain;
    seen[next] = true;
    chain.push_back(next);
    const Result<PageRef> page = pager.page(next);
    if (!page.ok()) return page.status();
    next = static_cast<PageNumber>(get_be(page.value()->data(), 4));
    left -= std::min<std::uint64_t>(left, per_page);
  }
  for (const PageNumber page : chain) {
    const Status released = pager.release(page);
    if (!released.ok()) return released;
  }
  return Status::Ok();
}

// One step of the path from the root: the page and which child was taken
// (a cell index, or the cell count for the right child).
struct Step {
  PageNumber page;
  Node node;
  std::size_t child;
};

// Descends to the leaf for `rowid`, recording the interior pages passed.
Result<std::vector<Step>> descend(Pager& pager, PageNumber root, std::int64_t rowid, Node& leaf,
                                  PageNumber& leaf_page) {
  std::vector<Step> path;
  PageNumber number = root;
  for (int depth = 0;; ++depth) {
    if (depth >= kMaxDepth) return kTooDeep;
    Result<Node> node = load(pager, number);
    if (!node.ok()) return node.status();
    if (node.value().leaf) {
      leaf = std::move(node).value();
      leaf_page = number;
      return path;
    }
    std::size_t child = 0;
    while (child < node.value().cells.size() && cell_rowid(node.value().cells[child], false) < rowid) {
      ++child;
    }
    const PageNumber next = child < node.value().cells.size() ? cell_left_child(node.value().cells[child])
                                                              : node.value().right_child;
    path.push_back(Step{number, std::move(node).value(), child});
    number = next;
  }
}

// Writes `node` to `number`; if it does not fit, splits it and gives the
// new pages and dividers to the parent (path.back()), recursively up to the
// root, which keeps its page number.
Status write_back(Pager& pager, std::vector<Step>& path, PageNumber number, Node node) {
  const std::uint32_t usable = pager.usable_size();
  const std::size_t offset = header_offset(number);
  const std::size_t n = node.cells.size();
  if (fits(node.cells, 0, n, node.leaf, offset, usable)) {
    return store(pager, number, node, 0, n, node.right_child);
  }

  // Split into chunks filled in order. Interior chunks: each chunk but the
  // last gives up its last cell, which moves up as a divider (its left
  // child becomes the chunk's right child).
  const bool is_root = path.empty();
  const std::size_t chunk_offset = 0;  // new pages are never page 1
  struct Chunk {
    std::size_t first, count;
  };
  std::vector<Chunk> chunks;
  std::size_t i = 0;
  while (i < n) {
    std::size_t count = 1;
    while (i + count < n && fits(node.cells, i, count + 1, node.leaf, chunk_offset, usable)) ++count;
    // Interior: the cell after a chunk moves up as a divider, so a chunk must
    // not leave exactly one cell behind (that divider would have no chunk
    // after it for its subtree). Two interior cells always fit a page.
    if (!node.leaf && i + count == n - 1 && count > 1) --count;
    chunks.push_back(Chunk{i, count});
    i += count;
    if (!node.leaf && i < n) ++i;  // the next cell becomes a divider
  }
  // Interior: the dividers are the cells between chunks.
  std::vector<Bytes> dividers;  // parent cells, left child filled in below
  std::vector<PageNumber> pages;
  for (std::size_t c = 0; c < chunks.size(); ++c) {
    if (is_root || c > 0) {
      const Result<PageNumber> page = pager.allocate();
      if (!page.ok()) return page.status();
      pages.push_back(page.value());
    } else {
      pages.push_back(number);
    }
  }
  for (std::size_t c = 0; c < chunks.size(); ++c) {
    const Chunk& chunk = chunks[c];
    PageNumber right = 0;
    if (!node.leaf) {
      right = c + 1 < chunks.size() ? cell_left_child(node.cells[chunk.first + chunk.count])
                                    : node.right_child;
    }
    const Status stored = store(pager, pages[c], node, chunk.first, chunk.count, right);
    if (!stored.ok()) return stored;
    if (c + 1 < chunks.size()) {
      const std::int64_t key = node.leaf ? cell_rowid(node.cells[chunk.first + chunk.count - 1], true)
                                         : cell_rowid(node.cells[chunk.first + chunk.count], false);
      dividers.push_back(interior_cell(pages[c], key));
    }
  }

  if (is_root) {
    // The root becomes interior over the new pages.
    Node root;
    root.leaf = false;
    root.cells = std::move(dividers);
    root.right_child = pages.back();
    return write_back(pager, path, number, std::move(root));
  }
  // Give the parent the dividers in place of its pointer to this page; the
  // last chunk keeps the parent's original pointer slot (pages.back() is a
  // new page, so the slot is updated to it).
  Step step = std::move(path.back());
  path.pop_back();
  Node& parent = step.node;
  if (step.child < parent.cells.size()) {
    const std::int64_t key = cell_rowid(parent.cells[step.child], false);
    parent.cells[step.child] = interior_cell(pages.back(), key);
  } else {
    parent.right_child = pages.back();
  }
  parent.cells.insert(parent.cells.begin() + static_cast<std::ptrdiff_t>(step.child), dividers.begin(),
                      dividers.end());
  return write_back(pager, path, step.page, std::move(parent));
}

Status settle(Pager& pager, std::vector<Step>& path, PageNumber number, Node node);

// Writes `sibling` (a child of `grand`, at `slot`), then `grand` itself if
// the write did not already (a split writes the parent).
Status write_sibling_then_parent(Pager& pager, std::vector<Step>& path, Step grand,
                                 PageNumber sibling_page, Node sibling, std::size_t slot) {
  const std::size_t depth = path.size();
  grand.child = slot;
  path.push_back(std::move(grand));
  const Status written = write_back(pager, path, sibling_page, std::move(sibling));
  if (!written.ok()) return written;
  if (path.size() == depth + 1) {  // the sibling fitted: the parent is still to write
    Step g = std::move(path.back());
    path.pop_back();
    return settle(pager, path, g.page, std::move(g.node));
  }
  return Status::Ok();
}

// Writes a page that may have lost cells. An interior page left with no
// cells (only its right child) cannot stay: SQLite needs every non-root
// page to hold a cell and every leaf at the same depth. Its only child goes
// to a sibling at the same level, with the divider from the parent, and the
// page is freed. The root instead takes its only child's content when it
// fits (the whole tree gets one level shorter).
Status settle(Pager& pager, std::vector<Step>& path, PageNumber number, Node node) {
  if (node.leaf || !node.cells.empty()) return write_back(pager, path, number, std::move(node));
  const PageNumber only = node.right_child;
  if (path.empty()) {
    Result<Node> child = load(pager, only);
    if (!child.ok()) return child.status();
    if (fits(child.value().cells, 0, child.value().cells.size(), child.value().leaf,
             header_offset(number), pager.usable_size())) {
      const Status stored = store(pager, number, child.value(), 0, child.value().cells.size(),
                                  child.value().right_child);
      if (!stored.ok()) return stored;
      return pager.release(only);
    }
    return store(pager, number, node, 0, 0, only);  // a root with only a right child
  }
  Step grand = std::move(path.back());
  path.pop_back();
  Node& gp = grand.node;
  Status released = pager.release(number);
  if (!released.ok()) return released;
  if (gp.cells.empty()) {
    // Only the root can have no cells: the whole tree shortens evenly.
    gp.right_child = only;
    return settle(pager, path, grand.page, std::move(gp));
  }
  const std::size_t slot = grand.child;
  if (slot < gp.cells.size()) {
    // This page was the left child of gp.cells[slot]: the next subtree takes
    // its child, below the divider gp.cells[slot] gives up.
    const std::int64_t key = cell_rowid(gp.cells[slot], false);
    const PageNumber sibling_page =
        slot + 1 < gp.cells.size() ? cell_left_child(gp.cells[slot + 1]) : gp.right_child;
    Result<Node> sibling = load(pager, sibling_page);
    if (!sibling.ok()) return sibling.status();
    sibling.value().cells.insert(sibling.value().cells.begin(), interior_cell(only, key));
    gp.cells.erase(gp.cells.begin() + static_cast<std::ptrdiff_t>(slot));
    return write_sibling_then_parent(pager, path, std::move(grand), sibling_page,
                                     std::move(sibling).value(), slot);
  }
  // This page was the right child: the previous subtree takes its child.
  const std::int64_t key = cell_rowid(gp.cells.back(), false);
  const PageNumber sibling_page = cell_left_child(gp.cells.back());
  Result<Node> sibling = load(pager, sibling_page);
  if (!sibling.ok()) return sibling.status();
  sibling.value().cells.push_back(interior_cell(sibling.value().right_child, key));
  sibling.value().right_child = only;
  gp.cells.pop_back();
  gp.right_child = sibling_page;
  const std::size_t right_slot = gp.cells.size();
  return write_sibling_then_parent(pager, path, std::move(grand), sibling_page,
                                   std::move(sibling).value(), right_slot);
}

// Removes the (now empty) child page `freed` of path.back() and frees it.
Status remove_child(Pager& pager, std::vector<Step>& path, PageNumber freed) {
  const Status released = pager.release(freed);
  if (!released.ok()) return released;
  Step step = std::move(path.back());
  path.pop_back();
  Node& parent = step.node;
  if (parent.cells.empty()) {
    // Only page 1 may be an interior root without cells (SQLite leaves it so
    // when its child does not fit beside the header). Its only child went:
    // the table is empty, and the root becomes an empty leaf.
    if (!path.empty() || step.page != 1) return kEmptyInterior;
    return store(pager, step.page, Node{}, 0, 0, 0);
  }
  if (step.child < parent.cells.size()) {
    parent.cells.erase(parent.cells.begin() + static_cast<std::ptrdiff_t>(step.child));
  } else {
    // The right child went: the last cell's left child takes its place.
    parent.right_child = cell_left_child(parent.cells.back());
    parent.cells.pop_back();
  }
  return settle(pager, path, step.page, std::move(parent));
}

Status free_tree(Pager& pager, PageNumber number, int depth) {
  if (depth >= kMaxDepth) return kTooDeep;
  Result<Node> node = load(pager, number);
  if (!node.ok()) return node.status();
  for (const Bytes& cell : node.value().cells) {
    const Status freed = node.value().leaf ? free_overflow(pager, cell)
                                           : free_tree(pager, cell_left_child(cell), depth + 1);
    if (!freed.ok()) return freed;
  }
  if (!node.value().leaf) {
    const Status freed = free_tree(pager, node.value().right_child, depth + 1);
    if (!freed.ok()) return freed;
  }
  return pager.release(number);
}

}  // namespace

Result<PageNumber> create_table(Pager& pager) {
  const Result<PageNumber> page = pager.allocate();
  if (!page.ok()) return page.status();
  Node empty;
  const Status stored = store(pager, page.value(), empty, 0, 0, 0);
  if (!stored.ok()) return stored;
  return page.value();
}

Status insert_row(Pager& pager, PageNumber root, std::int64_t rowid, ByteView payload) {
  Node leaf;
  PageNumber leaf_page = 0;
  Result<std::vector<Step>> path = descend(pager, root, rowid, leaf, leaf_page);
  if (!path.ok()) return path.status();
  Result<Bytes> cell = make_leaf_cell(pager, rowid, payload);
  if (!cell.ok()) return cell.status();
  auto it = std::lower_bound(leaf.cells.begin(), leaf.cells.end(), rowid,
                             [](const Bytes& c, std::int64_t r) { return cell_rowid(c, true) < r; });
  if (it != leaf.cells.end() && cell_rowid(*it, true) == rowid) {
    const Status freed = free_overflow(pager, *it);  // an update
    if (!freed.ok()) return freed;
    *it = std::move(cell).value();
  } else {
    leaf.cells.insert(it, std::move(cell).value());
  }
  return write_back(pager, path.value(), leaf_page, std::move(leaf));
}

Result<bool> delete_row(Pager& pager, PageNumber root, std::int64_t rowid) {
  Node leaf;
  PageNumber leaf_page = 0;
  Result<std::vector<Step>> path = descend(pager, root, rowid, leaf, leaf_page);
  if (!path.ok()) return path.status();
  const auto it = std::lower_bound(leaf.cells.begin(), leaf.cells.end(), rowid,
                                   [](const Bytes& c, std::int64_t r) { return cell_rowid(c, true) < r; });
  if (it == leaf.cells.end() || cell_rowid(*it, true) != rowid) return false;
  const Status freed = free_overflow(pager, *it);
  if (!freed.ok()) return freed;
  leaf.cells.erase(it);
  if (!leaf.cells.empty() || path.value().empty()) {
    const Status written = write_back(pager, path.value(), leaf_page, std::move(leaf));
    if (!written.ok()) return written;
    return true;
  }
  const Status removed = remove_child(pager, path.value(), leaf_page);
  if (!removed.ok()) return removed;
  return true;
}

Status drop_tree(Pager& pager, PageNumber root) { return free_tree(pager, root, 0); }

Result<std::optional<std::int64_t>> max_rowid(Pager& pager, PageNumber root) {
  PageNumber number = root;
  for (int depth = 0;; ++depth) {
    if (depth >= kMaxDepth) return kTooDeep;
    Result<Node> node = load(pager, number);
    if (!node.ok()) return node.status();
    if (node.value().leaf) {
      if (node.value().cells.empty()) return std::optional<std::int64_t>();
      return std::optional<std::int64_t>(cell_rowid(node.value().cells.back(), true));
    }
    number = node.value().right_child;
  }
}

namespace {

// SQL names compare without ASCII case.
bool same_name(const std::string& a, const std::string& b) {
  if (a.size() != b.size()) return false;
  for (std::size_t i = 0; i < a.size(); ++i) {
    const auto lower = [](char c) {
      return (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c;
    };
    if (lower(a[i]) != lower(b[i])) return false;
  }
  return true;
}

// The sqlite_schema row of table `name` (rowid and entry), or NOT_FOUND.
struct SchemaRow {
  std::int64_t rowid;
  SchemaEntry entry;
};
Result<SchemaRow> find_table(Pager& pager, const std::string& name) {
  std::optional<SchemaRow> found;
  const Status scanned = scan_table(pager, 1, [&](std::int64_t rowid, const std::string& payload) {
    const Result<std::vector<sqlite_format::Value>> record = sqlite_format::decode_record(
        reinterpret_cast<const std::uint8_t*>(payload.data()), payload.size());
    if (!record.ok()) return record.status();
    const auto& v = record.value();
    if (v.size() >= 5 && v[0].bytes == "table" && same_name(v[1].bytes, name)) {
      found = SchemaRow{rowid, SchemaEntry{v[0].bytes, v[1].bytes, v[2].bytes, v[3].integer, v[4].bytes}};
    }
    return Status::Ok();
  });
  if (!scanned.ok()) return scanned;
  if (!found.has_value()) return kNoTable;
  return *found;
}

Status bump_schema_cookie(Pager& pager) {
  const Result<sqlite_format::DatabaseHeader*> header = pager.modify_header();
  if (!header.ok()) return header.status();
  ++header.value()->schema_cookie;
  if (header.value()->schema_format == 0) header.value()->schema_format = 4;
  return Status::Ok();
}

}  // namespace

Status table_is_writable(Pager& pager, const std::string& name) {
  const Result<sqlite_format::Writability> file = classify_file(pager);
  if (!file.ok()) return file.status();
  if (!file.value().writable) {
    return Status(StatusCode::kUnsupported, "database is read-only for sqlite-mt");
  }
  const Result<std::vector<SchemaEntry>> schema = read_schema(pager);
  if (!schema.ok()) return schema.status();
  bool found = false;
  for (const SchemaEntry& entry : schema.value()) {
    if (entry.type == "table" && same_name(entry.name, name)) found = true;
  }
  if (!found) return kNoTable;
  for (const SchemaEntry& entry : schema.value()) {
    if (entry.type == "index" && same_name(entry.table_name, name)) return kHasIndex;
  }
  return Status::Ok();
}

Result<PageNumber> create_table_in_schema(Pager& pager, const std::string& name,
                                          const std::string& sql) {
  if (name.size() >= 7 && same_name(name.substr(0, 7), "sqlite_")) return kReservedName;
  if (pager.is_new()) {
    const Status initialized = pager.initialize(sqlite_format::kDefaultPageSize);
    if (!initialized.ok()) return initialized;
  } else {
    const Result<std::vector<SchemaEntry>> schema = read_schema(pager);
    if (!schema.ok()) return schema.status();
    for (const SchemaEntry& entry : schema.value()) {
      if (same_name(entry.name, name)) return kNameTaken;
    }
  }
  const Result<PageNumber> root = create_table(pager);
  if (!root.ok()) return root.status();
  const Result<std::optional<std::int64_t>> last = max_rowid(pager, 1);
  if (!last.ok()) return last.status();
  const std::int64_t rowid = last.value().has_value() ? *last.value() + 1 : 1;
  using sqlite_format::Value;
  const std::string record = sqlite_format::encode_record(
      {Value::of_text("table"), Value::of_text(name), Value::of_text(name),
       Value::of_integer(root.value()), Value::of_text(sql)},
      pager.header().schema_format == 0 ? 4 : pager.header().schema_format);
  const Status inserted = insert_row(
      pager, 1, rowid,
      ByteView(reinterpret_cast<const std::uint8_t*>(record.data()), record.size()));
  if (!inserted.ok()) return inserted;
  const Status bumped = bump_schema_cookie(pager);
  if (!bumped.ok()) return bumped;
  return root.value();
}

Status drop_table_in_schema(Pager& pager, const std::string& name) {
  const Status writable = table_is_writable(pager, name);
  if (!writable.ok()) return writable;
  const Result<SchemaRow> row = find_table(pager, name);
  if (!row.ok()) return row.status();
  const Status dropped = drop_tree(pager, static_cast<PageNumber>(row.value().entry.root_page));
  if (!dropped.ok()) return dropped;
  const Result<bool> deleted = delete_row(pager, 1, row.value().rowid);
  if (!deleted.ok()) return deleted.status();
  return bump_schema_cookie(pager);
}

}  // namespace btree
}  // namespace sqlite_mt
