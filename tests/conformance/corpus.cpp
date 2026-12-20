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
  const std::string name_utf8 = path.u8string();
  if (sqlite3_open_v2(name_utf8.c_str(), &db, SQLITE_OPEN_READONLY, nullptr) != SQLITE_OK) {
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
    // Every row, also those whose header the fuzzers changed (fuzzcheck runs
    // them all): such files must be refused, never crash anything.
    out->push_back(CorpusImage{name + ":" + std::to_string(sqlite3_column_int64(stmt, 0)),
                               blob == nullptr ? std::vector<std::uint8_t>() : std::vector<std::uint8_t>(blob, blob + size)});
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

// As SQLite's decode_hexdb (src/test1.c) builds an image from each dump:
// "| size N pagesize P" starts one (P a power of two in 512..65536, N
// rounded up to a multiple of P and at least 512, else the dump is an error
// in SQLite: skipped here); "| page K offset O" sets the offset; a line
// "| J: x0 ... x15" with all sixteen hex values writes them at O + J if they
// fit; any other line (the ASCII column ends a line, "| end") is ignored.
std::vector<CorpusImage> parse_hex_dumps(const std::string& source, const std::string& text) {
  std::vector<CorpusImage> images;
  std::istringstream in(text);
  std::string line;
  CorpusImage* current = nullptr;
  std::int64_t page_offset = 0;
  std::map<std::string, int> seen;  // a file name used by several dumps
  const auto hex_value = [](const std::string& token, unsigned* out) {
    if (token.empty() || token.size() > 8) return false;
    for (const char c : token) {
      if (!std::isxdigit(static_cast<unsigned char>(c))) return false;
    }
    *out = static_cast<unsigned>(std::stoul(token, nullptr, 16));
    return true;
  };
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
      current = nullptr;
      std::uint64_t bytes = 0;
      std::uint64_t page = 0;
      try {
        bytes = number(size);
        page = number(pagesize);
      } catch (const std::exception&) {
        continue;
      }
      if (pagesize_word != "pagesize" || page < 512 || page > 65536 || (page & (page - 1)) != 0) continue;
      bytes = (bytes + page - 1) & ~(page - 1);
      // SQLite's tests of the reader itself use absurd sizes (2 GiB in
      // shell2.test, expecting "out of memory"): not database files.
      if (bytes < 512 || bytes > (std::uint64_t{64} << 20)) continue;
      const int n = ++seen[filename];
      images.push_back(CorpusImage{source + ":" + filename + (n > 1 ? "#" + std::to_string(n) : ""),
                                   std::vector<std::uint8_t>(static_cast<std::size_t>(bytes), 0)});
      current = &images.back();
      page_offset = 0;
    } else if (current == nullptr) {
      continue;
    } else if (first == "page") {
      std::string page, offset_word, offset;
      fields >> page >> offset_word >> offset;
      try {
        page_offset = static_cast<std::int64_t>(number(offset));
      } catch (const std::exception&) {
      }
    } else if (first.size() > 1 && first.back() == ':') {
      std::int64_t at = 0;
      try {
        at = page_offset + static_cast<std::int64_t>(number(first.substr(0, first.size() - 1)));
      } catch (const std::exception&) {
        continue;
      }
      unsigned values[16];
      int got = 0;
      std::string token;
      while (got < 16 && fields >> token && hex_value(token, &values[got])) ++got;
      if (got != 16) continue;  // only whole lines, as sscanf's 17 fields
      if (at < 0 || static_cast<std::uint64_t>(at) + 16 > current->bytes.size()) continue;
      for (int i = 0; i < 16; ++i) {
        current->bytes[static_cast<std::size_t>(at + i)] = static_cast<std::uint8_t>(values[i] & 0xFF);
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
    const auto extension = entry.path().extension();
    if (extension == ".test" || extension == ".sql") scripts.push_back(entry.path());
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
