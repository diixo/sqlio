// SQLite's corpus of database files read by both engines (ADR-0009, roadmap
// M3-15). Every image must give SQLite's verdict: where SQLite reads a
// table cleanly we read the same rows, refuse the file only as UNSUPPORTED,
// and never crash or hang on a damaged one. A difference is a bug or a
// manifest entry (manifests/sqlite_corpus.txt) with its reason.
//
// SQLITE_MT_CONFORMANCE_SAMPLE=<n> checks every n-th image (CI on each
// push); the full corpus runs otherwise. A report of every image goes to
// conformance_corpus_report.txt in the working directory.

#include "conformance/corpus.h"
#include "conformance/differential.h"

#include <gtest/gtest.h>

#include <cstdlib>
#include <fstream>
#include <iostream>
#include <map>
#include <set>
#include <string>
#include <vector>

namespace sqlite_mt {
namespace conformance {
namespace {

std::size_t sample_every() {
  std::string text;
#ifdef _MSC_VER
  char* raw = nullptr;
  std::size_t length = 0;
  if (_dupenv_s(&raw, &length, "SQLITE_MT_CONFORMANCE_SAMPLE") == 0 && raw != nullptr) {
    text = raw;
    std::free(raw);
  }
#else
  if (const char* value = std::getenv("SQLITE_MT_CONFORMANCE_SAMPLE")) text = value;
#endif
  if (text.empty()) return 1;
  const unsigned long n = std::strtoul(text.c_str(), nullptr, 10);
  return n == 0 ? 1 : static_cast<std::size_t>(n);
}

std::vector<std::uint8_t> bytes(std::initializer_list<int> values) {
  std::vector<std::uint8_t> out;
  for (const int v : values) out.push_back(static_cast<std::uint8_t>(v));
  return out;
}

// --- The harness itself --------------------------------------------------------------------

TEST(ConformanceHarnessTest, HexDumpsParseAsSqliteWritesThem) {
  const std::string text =
      "do_test 1 {\n"
      "  sqlite3 db {}\n"
      "  db deserialize [decode_hexdb {\n"
      "| size 1024 pagesize 512 filename a.db\n"
      "| page 1 offset 0\n"
      "|      0: 53 51 4c 69 74 65 20 66 6f 72 6d 61 74 20 33 00   SQLite format 3.\n"
      "| page 2 offset 512\n"
      "|     16: 01 02 ff                                          ...\n"
      "| end a.db\n"
      "}]} {}\n"
      "| size 16 pagesize 512 filename a.db\n"
      "|      0: 0a\n"
      "| end a.db\n"
      "| size 2147483647 pagesize 4096 filename huge.db\n"  // SQLite's test of the reader: skipped
      "|      0: 53\n"
      "| end huge.db\n";
  const std::vector<CorpusImage> images = parse_hex_dumps("x.test", text);
  ASSERT_EQ(images.size(), 2u);
  EXPECT_EQ(images[0].id, "x.test:a.db");
  EXPECT_EQ(images[1].id, "x.test:a.db#2");  // the same file name again
  ASSERT_EQ(images[0].bytes.size(), 1024u);
  EXPECT_EQ(std::string(images[0].bytes.begin(), images[0].bytes.begin() + 15), "SQLite format 3");
  EXPECT_EQ(images[0].bytes[15], 0);
  EXPECT_EQ(std::vector<std::uint8_t>(images[0].bytes.begin() + 528, images[0].bytes.begin() + 531),
            bytes({0x01, 0x02, 0xff}));
  EXPECT_EQ(images[0].bytes[531], 0);
  EXPECT_EQ(images[1].bytes, bytes({0x0a, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0}));
}

// The comparison sees what it is meant to: an empty image both refuse, a
// changed value differs, a damaged page is reported.
TEST(ConformanceHarnessTest, TheComparisonTellsOutcomesApart) {
  Reading sqlite;
  sqlite.integrity = "ok";
  TableReading t;
  t.rowids = {1, 2};
  t.values = {{sqlite_format::Value::of_integer(1), sqlite_format::Value::of_text("a")},
              {sqlite_format::Value::of_integer(2), sqlite_format::Value::of_real(3.0)}};
  sqlite.tables["t"] = t;

  Reading ours = sqlite;
  ours.integrity.clear();
  // Stored as SQLite stores them: the INTEGER PRIMARY KEY as NULL, an
  // integer in a REAL column, a column added later missing.
  ours.tables["t"].values = {{sqlite_format::Value::null(), sqlite_format::Value::of_text("a")},
                             {sqlite_format::Value::null(), sqlite_format::Value::of_integer(3)}};
  EXPECT_EQ(compare(sqlite, ours).category, kSame);
  ours.tables["t"].values[1].pop_back();
  EXPECT_EQ(compare(sqlite, ours).category, kSame);
  ours.tables["t"].values[0].push_back(sqlite_format::Value::of_integer(9));  // beyond the columns: not read
  EXPECT_EQ(compare(sqlite, ours).category, kSame);

  ours.tables["t"].values[0][1] = sqlite_format::Value::of_text("b");
  EXPECT_EQ(compare(sqlite, ours).category, kRowsDiffer);
  ours.tables["t"] = t;
  ours.tables["t"].rowids[1] = 3;
  EXPECT_EQ(compare(sqlite, ours).category, kRowsDiffer);
  ours.tables["t"] = t;
  ours.tables["t"].error = "CORRUPT: bad page";
  EXPECT_EQ(compare(sqlite, ours).category, kWeFailTable);
  ours.open_error = "CORRUPT: bad header";
  EXPECT_EQ(compare(sqlite, ours).category, kWeRefuse);
  ours.open_error = "UNSUPPORTED: UTF-16";
  EXPECT_EQ(compare(sqlite, ours).category, "unsupported");
  sqlite.integrity = "*** in database main ***";
  ours.open_error = "CORRUPT: bad header";
  EXPECT_EQ(compare(sqlite, ours).category, kCorruptForBoth);

  const std::vector<std::uint8_t> empty;
  EXPECT_EQ(compare(read_with_sqlite(empty), read_with_sqlite_mt(empty)).category, kSame)
      << "an empty file is an empty database to both";
  const std::vector<std::uint8_t> junk(4096, 0x41);
  const Comparison junk_result = compare(read_with_sqlite(junk), read_with_sqlite_mt(junk));
  EXPECT_EQ(junk_result.category, kBothRefuse) << junk_result.detail;
}

// --- The corpus ------------------------------------------------------------------------------

TEST(SqliteCorpusTest, EveryDatabaseFileGivesSqlitesVerdict) {
  const std::vector<CorpusImage> corpus = load_corpus(SQLITE_MT_SQLITE_TEST_DIR);
  const std::map<std::string, ManifestEntry> manifest = load_manifest(std::string(SQLITE_MT_MANIFEST_DIR) + "/sqlite_corpus.txt");
  ASSERT_GT(corpus.size(), 9000u) << "the corpus is smaller than SQLite 3.55.0's";
  const std::size_t every = sample_every();

  std::map<std::string, int> counts;
  std::vector<std::string> unexplained;
  std::set<std::string> checked;
  std::ofstream report("conformance_corpus_report.txt");
  for (std::size_t i = 0; i < corpus.size(); i += every) {
    const CorpusImage& image = corpus[i];
    checked.insert(image.id);
    const Comparison result = compare(read_with_sqlite(image.bytes), read_with_sqlite_mt(image.bytes));
    ++counts[result.category];
    report << image.id << " " << result.category << (result.detail.empty() ? "" : " # " + result.detail) << "\n";
    const auto listed = manifest.find(image.id);
    if (listed != manifest.end()) {
      if (listed->second.category != result.category) {
        unexplained.push_back(image.id + ": manifest says " + listed->second.category + ", now " + result.category +
                              (result.detail.empty() ? "" : " (" + result.detail + ")"));
      }
    } else if (is_failure(result.category)) {
      unexplained.push_back(image.id + " " + result.category + " # " + result.detail);
    }
  }

  std::string summary;
  for (const auto& entry : counts) summary += " " + entry.first + "=" + std::to_string(entry.second);
  std::cout << "[ corpus ] " << checked.size() << " of " << corpus.size() << " images (every " << every << "):" << summary
            << "\n";
  RecordProperty("outcomes", summary);
  for (const auto& entry : manifest) {
    if (every == 1 && checked.count(entry.first) == 0) unexplained.push_back(entry.first + ": in the manifest, not in the corpus");
  }
  for (const std::string& line : unexplained) ADD_FAILURE() << line;
  EXPECT_GT(counts[kSame], 0) << "the comparison found nothing to compare";
}

}  // namespace
}  // namespace conformance
}  // namespace sqlite_mt
