#ifndef SQLITE_MT_TESTS_CONFORMANCE_CORPUS_H
#define SQLITE_MT_TESTS_CONFORMANCE_CORPUS_H

// SQLite's database files from its source tree (ADR-0009, roadmap M3-15):
// - the database images in test/fuzzdata*.db (table db(dbid, dbcontent)),
//   historical finds of AFL, OSS-Fuzz and dbsqlfuzz that fuzzcheck reruns;
// - the hex dumps of damaged databases in test/*.test (the dbtotxt format
//   SQLite's `sqlite3 db -hexdb` reads).
// And the manifest of differences with reasons.

#include <cstdint>
#include <map>
#include <string>
#include <vector>

namespace sqlite_mt {
namespace conformance {

struct CorpusImage {
  std::string id;  // e.g. "fuzzdata3.db:17" or "corruptL.test:crash-acaae0347204ae.db#2"
  std::vector<std::uint8_t> bytes;
};

// Every image of the corpus under `test_dir`, in a fixed order. Throws if a
// source file is missing or unreadable.
std::vector<CorpusImage> load_corpus(const std::string& test_dir);

// Parses every dbtotxt dump in `text` (exposed for its test).
std::vector<CorpusImage> parse_hex_dumps(const std::string& source, const std::string& text);

// The manifest: image id -> expected category (with its reason). Lines are
// "<id> <category> # <reason>"; blank lines and lines starting with '#' are
// skipped. Throws on a line without a reason.
struct ManifestEntry {
  std::string category;
  std::string reason;
};
std::map<std::string, ManifestEntry> load_manifest(const std::string& path);

}  // namespace conformance
}  // namespace sqlite_mt

#endif  // SQLITE_MT_TESTS_CONFORMANCE_CORPUS_H
