#include "conformance/corpus.h"

#include <sqlite3.h>

#include <algorithm>
#include <cctype>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <stdexcept>

namespace sqlite_mt {
namespace conformance {
namespace {

constexpr char kMagic[] = "SQLite format 3";  // 15 characters and a NUL

std::string read_file(const std::filesystem::path& path) {
  std::ifstream in(path, std::ios::binary);
  if (!in) throw std::runtime_error("cannot read " + path.string());
  std::ostringstream out;
  out << in.rdbuf();
  return out.str();
}

// The database images of one fuzzdata file, read with SQLite (read-only).
void load_fuzzdata(const std::filesystem::path& path, std::vector<CorpusImage>* out) {
  sqlite3* db = nullptr;
  const std::string uri = "file:" + path.generic_string() + "?mode=ro";
  if (sqlite3_open_v2(uri.c_str(), &db, SQLITE_OPEN_READONLY | SQLITE_OPEN_URI, nullptr) != SQLITE_OK) {
    const std::string message = db != nullptr ? sqlite3_errmsg(db) : "out of memory";
    sqlite3_close(db);
    throw std::runtime_error("cannot open " + path.string() + ": " + message);
  }
  sqlite3_stmt* stmt = nullptr;
  if (sqlite3_prepare_v2(db, "SELECT dbid, dbcontent FROM db ORDER BY dbid", -1, &stmt, nullptr) != SQLITE_OK) {
    const std::string message = sqlite3_errmsg(db);
    sqlite3_close(db);
    throw std::runtime_error("cannot query " + path.string() + ": " + message);
  }
  const std::string name = path.filename().string();
  while (sqlite3_step(stmt) == SQLITE_ROW) {
    const auto* blob = static_cast<const std::uint8_t*>(sqlite3_column_blob(stmt, 1));
    const auto size = static_cast<std::size_t>(sqlite3_column_bytes(stmt, 1));
    // Only database images: other rows hold dbsqlfuzz's combined format.
    if (blob == nullptr || size < sizeof kMagic || std::memcmp(blob, kMagic, sizeof kMagic) != 0) continue;
    out->push_back(CorpusImage{name + ":" + std::to_string(sqlite3_column_int64(stmt, 0)),
                               std::vector<std::uint8_t>(blob, blob + size)});
  }
  sqlite3_finalize(stmt);
  sqlite3_close(db);
}

std::uint64_t number(const std::string& s) {
  std::size_t used = 0;
  const unsigned long long v = std::stoull(s, &used, 10);
  if (used != s.size()) throw std::invalid_argument(s);
  return v;
}

}  // namespace

std::vector<CorpusImage> parse_hex_dumps(const std::string& source, const std::string& text) {
  std::vector<CorpusImage> images;
  std::istringstream in(text);
  std::string line;
  CorpusImage* current = nullptr;
  std::uint64_t page_offset = 0;
  std::map<std::string, int> seen;  // a file name used by several dumps
  while (std::getline(in, line)) {
    if (!line.empty() && line.back() == '\r') line.pop_back();
    const std::size_t bar = line.find_first_not_of(" \t");
    if (bar == std::string::npos || line[bar] != '|') continue;
    std::istringstream fields(line.substr(bar + 1));
    std::string first;
    fields >> first;
    if (first == "size") {
      std::string size, pagesize_word, pagesize, filename_word, filename;
      fields >> size >> pagesize_word >> pagesize >> filename_word >> filename;
      const std::uint64_t bytes = number(size);
      if (bytes > (std::uint64_t{64} << 20)) {
        // SQLite's tests of the dump reader itself use absurd sizes (2 GiB
        // in shell2.test, expecting "out of memory"): not a database file.
        current = nullptr;
        continue;
      }
      const int n = ++seen[filename];
      images.push_back(CorpusImage{source + ":" + filename + (n > 1 ? "#" + std::to_string(n) : ""),
                                   std::vector<std::uint8_t>(static_cast<std::size_t>(bytes), 0)});
      current = &images.back();
      page_offset = 0;
    } else if (first == "page" && current != nullptr) {
      std::string page, offset_word, offset;
      fields >> page >> offset_word >> offset;
      page_offset = number(offset);
    } else if (first == "end") {
      current = nullptr;
    } else if (current != nullptr && !first.empty() && first.back() == ':') {
      const std::uint64_t at = page_offset + number(first.substr(0, first.size() - 1));
      for (int i = 0; i < 16; ++i) {
        std::string hex;
        if (!(fields >> hex) || hex.size() != 2 || !std::isxdigit(static_cast<unsigned char>(hex[0])) ||
            !std::isxdigit(static_cast<unsigned char>(hex[1]))) {
          break;  // the ASCII column
        }
        const std::uint64_t index = at + static_cast<std::uint64_t>(i);
        if (index < current->bytes.size()) {
          current->bytes[static_cast<std::size_t>(index)] = static_cast<std::uint8_t>(std::stoul(hex, nullptr, 16));
        }
      }
    }
  }
  return images;
}

std::vector<CorpusImage> load_corpus(const std::string& test_dir) {
  const std::filesystem::path dir(test_dir);
  std::vector<CorpusImage> images;
  for (int i = 1; i <= 8; ++i) {
    const std::filesystem::path path = dir / ("fuzzdata" + std::to_string(i) + ".db");
    if (!std::filesystem::exists(path)) throw std::runtime_error("missing " + path.string());
    load_fuzzdata(path, &images);
  }
  std::vector<std::filesystem::path> scripts;
  for (const auto& entry : std::filesystem::directory_iterator(dir)) {
    if (entry.path().extension() == ".test") scripts.push_back(entry.path());
  }
  std::sort(scripts.begin(), scripts.end());
  for (const auto& script : scripts) {
    const std::string text = read_file(script);
    if (text.find("| size ") == std::string::npos) continue;
    std::vector<CorpusImage> dumps = parse_hex_dumps(script.filename().string(), text);
    for (CorpusImage& image : dumps) images.push_back(std::move(image));
  }
  return images;
}

std::map<std::string, ManifestEntry> load_manifest(const std::string& path) {
  std::map<std::string, ManifestEntry> manifest;
  std::ifstream in(path);
  if (!in) throw std::runtime_error("cannot read the manifest " + path);
  std::string line;
  int number_of_line = 0;
  while (std::getline(in, line)) {
    ++number_of_line;
    if (!line.empty() && line.back() == '\r') line.pop_back();
    if (line.empty() || line[0] == '#') continue;
    const std::size_t hash = line.find(" # ");
    if (hash == std::string::npos) {
      throw std::runtime_error(path + ":" + std::to_string(number_of_line) + ": an entry needs a reason (\" # ...\")");
    }
    std::istringstream fields(line.substr(0, hash));
    std::string id, category;
    fields >> id >> category;
    if (id.empty() || category.empty()) throw std::runtime_error(path + ":" + std::to_string(number_of_line) + ": bad entry");
    manifest[id] = ManifestEntry{category, line.substr(hash + 3)};
  }
  return manifest;
}

}  // namespace conformance
}  // namespace sqlite_mt
