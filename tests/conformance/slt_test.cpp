// SQL Logic Test (ADR-0009 layer 2; roadmap M4-11b): the committed SLT files
// are the published ones, the runner follows sqllogictest's rules, and each
// file gives exactly the counts tests/conformance/manifests/slt.txt records,
// every failure listed there with its reason.

#include "conformance/digest.h"
#include "conformance/slt_runner.h"

#include <sqlite3.h>

#include <gtest/gtest.h>

#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <map>
#include <regex>
#include <set>
#include <sstream>
#include <string>
#include <vector>

namespace sqlite_mt {
namespace conformance {
namespace {

std::string read_file(const std::filesystem::path& path) {
  std::ifstream in(path, std::ios::binary);
  if (!in) throw std::runtime_error("cannot read " + path.string());
  return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
}

const std::filesystem::path kSltDir = SQLITE_MT_SLT_DIR;
const std::filesystem::path kManifest = std::filesystem::path(SQLITE_MT_MANIFEST_DIR) / "slt.txt";

TEST(DigestTest, KnownVectors) {
  Md5 empty;
  EXPECT_EQ(empty.hex(), "d41d8cd98f00b204e9800998ecf8427e");
  Md5 abc;
  abc.add("a");
  abc.add("bc");
  EXPECT_EQ(abc.hex(), "900150983cd24fb0d6963f7d28e17f72");
  Md5 long_one;
  for (int i = 0; i < 8; ++i) long_one.add("1234567890");
  EXPECT_EQ(long_one.hex(), "57edf4a22be3c955ac49da2e2107b67a");
  EXPECT_EQ(sha256_hex(""), "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855");
  EXPECT_EQ(sha256_hex("abc"), "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
  EXPECT_EQ(sha256_hex("abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq"),
            "248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1");
}

// slt_sqlite.c renders R with sqlite3_snprintf("%.3f"), SQLite's own printf.
TEST(SltRunnerTest, RealsAreRenderedAsSqlitesPrintf) {
  const std::vector<double> values = {0.0,     -0.0,   1.0,      -1.0,     0.0005,  0.0015,   2.5e-4, -0.0004,
                                      1.0005,  2.675,  1e15,     1e16,     1e17,    1e22,     1e308,  -1e308,
                                      123.456, 0.1,    99.9995,  -99.9995, 1.0 / 3, 2.0 / 3,  4503599627370497.0,
                                      HUGE_VAL, -HUGE_VAL, 9223372036854775807.0, 5e-324, 0.0125};
  char buffer[400];
  for (const double r : values) {
    sqlite3_snprintf(sizeof buffer, buffer, "%.3f", r);
    EXPECT_EQ(sqlite_format_3f(r), buffer) << r;
  }
}

TEST(SltRunnerTest, RecordsFollowSqllogictestsRules) {
  const char* const script =
      "# a comment\n"
      "statement ok\n"
      "CREATE TABLE t(a INTEGER, b TEXT, c REAL)\n"
      "\n"
      "statement ok\n"
      "INSERT INTO t VALUES (1, 'x', 1.5); INSERT INTO t VALUES (4294967297, '', 2.25)\n"
      "\n"
      "statement error\n"
      "INSERT INTO nowhere VALUES (1)\n"
      "\n"
      "query ITR rowsort\n"
      "SELECT a, b, c FROM t\n"
      "----\n"
      "1\n"
      "(empty)\n"
      "2.250\n"
      "1\n"
      "x\n"
      "1.500\n"
      "\n"
      "skipif sqlite\n"
      "query I nosort\n"
      "SELECT 'not for SQLite'\n"
      "----\n"
      "0\n"
      "\n"
      "onlyif mysql # a comment after it\n"
      "statement ok\n"
      "SELECT nonsense\n"
      "\n"
      "query T valuesort\n"
      "SELECT x'097a'\n"
      "----\n"
      "@z\n"
      "\n"
      "hash-threshold 1\n"
      "\n"
      "query I nosort label-1\n"
      "SELECT a FROM t ORDER BY a\n"
      "----\n"
      "2 values hashing to f2160c8ffedf48068f2e1137e0a3a7e7\n"
      "\n"
      "query I nosort\n"
      "SELECT 1, 2\n"
      "----\n"
      "1\n"
      "\n"
      "query I nosort\n"
      "SELECT 7\n"
      "----\n"
      "8\n"
      "\n"
      "statement ok\n"
      "CREATE VIEW v AS SELECT 1\n"
      "\n"
      "query I nosort\n"
      "SELECT 1\n"
      "----\n"
      "1\n";
  const SltResult r = run_slt(script);
  ASSERT_EQ(r.records.size(), 12u);
  // 4294967297 renders as I in 32 bits (1); rowsort compares the rendered
  // texts, so "(empty)" comes before "x"; a blob as T shows its tab as '@'.
  const std::vector<SltOutcome> want = {
      SltOutcome::kPass, SltOutcome::kPass, SltOutcome::kPass, SltOutcome::kPass,
      SltOutcome::kNotForSqlite, SltOutcome::kNotForSqlite, SltOutcome::kPass, SltOutcome::kPass,
      SltOutcome::kFail, SltOutcome::kFail, SltOutcome::kSkip, SltOutcome::kSkip};
  for (std::size_t i = 0; i < want.size() && i < r.records.size(); ++i) {
    EXPECT_EQ(static_cast<int>(r.records[i].outcome), static_cast<int>(want[i]))
        << "record " << i << " at line " << r.records[i].line << ": " << r.records[i].reason;
  }
  EXPECT_EQ(r.records[0].line, 2);
  EXPECT_NE(r.records[8].reason.find("columns"), std::string::npos);
  EXPECT_NE(r.records[9].reason.find("[7], expected [8]"), std::string::npos) << r.records[9].reason;
  EXPECT_EQ(r.records[11].reason, "after a skipped or failed statement");
  EXPECT_EQ(r.count(SltOutcome::kPass), 6);
}

// valuesort sorts every value apart from its row; rowsort sorts whole rows.
TEST(SltRunnerTest, SortModes) {
  const SltResult r = run_slt(
      "query II valuesort\nSELECT 9, 3\n----\n3\n9\n\n"
      "query II nosort\nSELECT 9, 3\n----\n9\n3\n\n"
      "query II valuesort\nSELECT 9, 3\n----\n9\n3\n");
  ASSERT_EQ(r.records.size(), 3u);
  EXPECT_EQ(r.records[0].outcome, SltOutcome::kPass);
  EXPECT_EQ(r.records[1].outcome, SltOutcome::kPass);
  EXPECT_EQ(r.records[2].outcome, SltOutcome::kFail);
}

// The line rules of sqllogictest.c's Script, and slt_sqlite.c's rendering.
TEST(SltRunnerTest, LinesAndValuesFollowTheReference) {
  const std::string script =
      "statement ok\r\n"                 // CRLF; trailing spaces kept
      "CREATE TABLE t(a)   \r\n"
      "   \t \n"                          // all spaces: a blank line
      "query T nosort\n"
      "# a comment inside a record\n"
      "SELECT 'x' FROM t\n"
      "----\n"
      "\n"
      "query TT nosort\n"
      "SELECT 'b' || x'0063', x'0061'\n"  // a C string: cut at the NUL
      "----\n"
      "b\n"
      "(empty)\n"
      "\n"
      "query IIIII nosort\n"
      "SELECT 1e20, -1e20, 4294967296.5, '12abc', ' 7 '\n"
      "----\n"
      "-1\n"
      "0\n"
      "0\n"
      "12\n"
      "7\n"
      "\n"
      "query I nosort\n"
      "SELECT 1\n"                         // its SQL ends at a blank line
      "\n"
      "query Q nosort\n"
      "SELECT 1\n"
      "----\n"
      "1\n"
      "\n"
      "statement maybe\n"
      "SELECT 1\n"
      "\n"
      "halt\n"
      "\n"
      "query I nosort\n"
      "SELECT 1\n"
      "----\n"
      "2\n";
  const SltResult r = run_slt(script);
  ASSERT_EQ(r.records.size(), 7u) << "halt stops: the query after it never runs";
  for (std::size_t i = 0; i < 4; ++i) {
    EXPECT_EQ(r.records[i].outcome, SltOutcome::kPass) << "record " << i << ": " << r.records[i].reason;
  }
  EXPECT_EQ(r.records[4].outcome, SltOutcome::kFail) << "the last SQL line is read as a result, as sqllogictest does";
  EXPECT_EQ(r.records[5].reason, "unknown character in type string");
  EXPECT_EQ(r.records[6].reason, "statement argument should be 'ok' or 'error'");
  EXPECT_EQ(r.records[1].line, 4);
}

// R is rendered into a buffer of 200 bytes: at most 199 characters.
TEST(SltRunnerTest, LongRealsAreCutAsSqllogictestCutsThem) {
  char buffer[200];
  sqlite3_snprintf(sizeof buffer, buffer, "%.3f", 1e250);
  const SltResult r = run_slt(std::string("query R nosort\nSELECT 1e250\n----\n") + buffer + "\n");
  ASSERT_EQ(r.records.size(), 1u);
  EXPECT_EQ(r.records[0].outcome, SltOutcome::kPass) << r.records[0].reason;
  EXPECT_EQ(std::string(buffer).size(), 199u);
}

// An error while a query steps ends its rows; the rows so far are compared.
TEST(SltRunnerTest, AnErrorWhileSteppingEndsTheRows) {
  const SltResult r = run_slt(
      "statement ok\nCREATE TABLE t(a)\n\n"
      "statement ok\nINSERT INTO t VALUES (1), (-9223372036854775808), (3)\n\n"
      "query I nosort\nSELECT abs(a) FROM t ORDER BY rowid\n----\n1\n\n"
      "query I nosort\nSELECT abs(a) FROM t ORDER BY rowid\n----\n1\n3\n\n"
      "statement error\nINSERT INTO t VALUES (4); CREATE VIEW v AS SELECT 1\n\n"
      "query I nosort\nSELECT a FROM t WHERE a = 4\n----\n4\n\n"
      "statement error\nCREATE VIEW v AS SELECT 1; INSERT INTO t VALUES (5)\n\n"
      "query I nosort\nSELECT a FROM t WHERE a = 5\n----\n\n");
  ASSERT_EQ(r.records.size(), 8u);
  EXPECT_EQ(r.records[2].outcome, SltOutcome::kPass) << r.records[2].reason;
  EXPECT_EQ(r.records[3].outcome, SltOutcome::kFail);
  EXPECT_NE(r.records[3].reason.find("integer overflow"), std::string::npos) << r.records[3].reason;
  EXPECT_EQ(r.records[4].outcome, SltOutcome::kSkip) << "UNSUPPORTED as the last statement";
  EXPECT_EQ(r.records[5].outcome, SltOutcome::kPass) << "the state agrees: the record goes on";
  EXPECT_EQ(r.records[6].outcome, SltOutcome::kSkip);
  EXPECT_EQ(r.records[7].reason, "after a skipped or failed statement")
      << "the refused statement was not the record's last: SQLite's state may differ";
}

TEST(SltRunnerTest, ASkippedStatementSkipsTheRestOfItsFile) {
  const SltResult r = run_slt(
      "statement ok\nCREATE VIEW v AS SELECT 1\n\nquery I nosort\nSELECT 1\n----\n1\n\n"
      "statement ok\nCREATE TABLE t(a)\n");
  ASSERT_EQ(r.records.size(), 3u);
  EXPECT_EQ(r.records[0].outcome, SltOutcome::kSkip);
  EXPECT_EQ(r.records[1].reason, "after a skipped or failed statement");
  EXPECT_EQ(r.records[2].reason, "after a skipped or failed statement");
}

// The committed files are byte for byte the published ones (README.md).
TEST(SltFilesTest, TheFilesAreThePublishedOnes) {
  const std::string readme = read_file(kSltDir / "README.md");
  const std::regex row(R"(\| `([^`]+\.test)` \| (\d+) \| `([0-9a-f]{64})` \|)");
  std::set<std::string> listed;
  for (auto it = std::sregex_iterator(readme.begin(), readme.end(), row); it != std::sregex_iterator(); ++it) {
    const std::string file = (*it)[1];
    listed.insert(file);
    const std::string data = read_file(kSltDir / file);
    EXPECT_EQ(std::to_string(data.size()), (*it)[2].str()) << file;
    EXPECT_EQ(sha256_hex(data), (*it)[3].str()) << file << " is not the published file";
  }
  std::set<std::string> present;
  for (const auto& entry : std::filesystem::recursive_directory_iterator(kSltDir)) {
    if (entry.is_regular_file() && entry.path().extension() == ".test") {
      present.insert(entry.path().lexically_relative(kSltDir).generic_string());
    }
  }
  EXPECT_EQ(present, listed);
  EXPECT_EQ(listed.size(), 27u);
}

struct Expected {
  std::string counts;               // "pass=.. skip=.. fail=.. not-for-sqlite=.."
  std::map<int, std::string> fails;  // line -> reason
};

std::map<std::string, Expected> read_manifest(std::set<std::string>* duplicates) {
  std::map<std::string, Expected> out;
  std::istringstream in(read_file(kManifest));
  std::string line;
  while (std::getline(in, line)) {
    if (!line.empty() && line.back() == '\r') line.pop_back();
    if (line.empty() || line[0] == '#') continue;
    if (line.rfind("fail ", 0) == 0) {
      const std::size_t colon = line.find(':', 5);
      const std::size_t hash = line.find(" # ", colon);
      const std::string file = line.substr(5, colon - 5);
      const int at = std::atoi(line.substr(colon + 1).c_str());
      out[file].fails[at] = hash == std::string::npos ? std::string() : line.substr(hash + 3);
      continue;
    }
    const std::size_t space = line.find(' ');
    const std::string file = line.substr(0, space);
    if (!out[file].counts.empty()) duplicates->insert(file);
    out[file].counts = line.substr(space + 1);
  }
  return out;
}

// Every file gives the manifest's counts, and fails exactly where the
// manifest says. Passes can only grow: a change in either direction must
// update the manifest (the message prints the new lines).
TEST(SltTest, EveryFileGivesItsManifestCounts) {
  std::set<std::string> duplicates;
  const std::map<std::string, Expected> manifest = read_manifest(&duplicates);
  ASSERT_FALSE(manifest.empty());
  EXPECT_TRUE(duplicates.empty()) << "a file listed twice in the manifest";
  // Every committed file is run, and only those.
  std::set<std::string> present;
  for (const auto& entry : std::filesystem::recursive_directory_iterator(kSltDir)) {
    if (entry.is_regular_file() && entry.path().extension() == ".test") {
      present.insert(entry.path().lexically_relative(kSltDir).generic_string());
    }
  }
  std::set<std::string> listed;
  for (const auto& [file, expected] : manifest) {
    if (!expected.counts.empty()) listed.insert(file);
  }
  EXPECT_EQ(listed, present) << "the manifest must have a line for every SLT file";
  std::map<std::string, int> reasons;
  int pass = 0, skip = 0, fail = 0, excluded = 0;
  std::string fresh;
  bool same = true;
  for (const auto& [file, expected] : manifest) {
    const SltResult r = run_slt(read_file(kSltDir / file));
    const std::string counts = "pass=" + std::to_string(r.count(SltOutcome::kPass)) +
                               " skip=" + std::to_string(r.count(SltOutcome::kSkip)) +
                               " fail=" + std::to_string(r.count(SltOutcome::kFail)) +
                               " not-for-sqlite=" + std::to_string(r.count(SltOutcome::kNotForSqlite));
    fresh += file + " " + counts + "\n";
    std::set<int> failed;
    for (const SltRecord& record : r.records) {
      if (record.outcome == SltOutcome::kSkip) ++reasons[record.reason];
      if (record.outcome != SltOutcome::kFail) continue;
      failed.insert(record.line);
      fresh += "fail " + file + ":" + std::to_string(record.line) + " # " + record.reason + "\n";
      const auto listed_fail = expected.fails.find(record.line);
      if (listed_fail == expected.fails.end()) {
        ADD_FAILURE() << file << ":" << record.line << " fails and is not in the manifest: " << record.reason;
      } else if (listed_fail->second != record.reason) {
        ADD_FAILURE() << file << ":" << record.line << " fails for another reason: " << record.reason;
      }
    }
    for (const auto& [at, reason] : expected.fails) {
      if (failed.count(at) == 0) ADD_FAILURE() << file << ":" << at << " is in the manifest but passes now (" << reason << ")";
    }
    if (counts != expected.counts) {
      same = false;
      ADD_FAILURE() << file << ": " << counts << " where the manifest says " << expected.counts;
    }
    pass += r.count(SltOutcome::kPass);
    skip += r.count(SltOutcome::kSkip);
    fail += r.count(SltOutcome::kFail);
    excluded += r.count(SltOutcome::kNotForSqlite);
  }
  std::cout << "[ slt ] " << manifest.size() << " files: pass " << pass << ", skip " << skip << ", fail " << fail
            << ", not for SQLite " << excluded << "\n[ slt ] skip reasons:\n";
  for (const auto& [reason, count] : reasons) std::cout << "[ slt ]   " << count << "  " << reason << "\n";
  if (!same) std::cout << "[ slt ] the manifest's lines for this run:\n" << fresh;
}

}  // namespace
}  // namespace conformance
}  // namespace sqlite_mt
