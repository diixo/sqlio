// The SQLite test oracle (roadmap M3-3, ADR-0007): the pinned SQLite is
// linked into the tests, creates databases, and its files have the header
// layout docs/file_format/spec.md §2 describes.

#include "support/sqlite_oracle.h"

#include <gtest/gtest.h>

#include <cstring>
#include <filesystem>
#include <string>
#include <vector>

namespace sqlite_mt {
namespace {

using test_support::OracleDb;
using test_support::read_be;
using test_support::read_file;
using test_support::TempDir;

// The pinned release: changing it is a dependency change (dependencies.md).
TEST(SqliteOracleTest, IsThePinnedRelease) {
  EXPECT_EQ(sqlite3_libversion_number(), 3055000);
  EXPECT_STREQ(sqlite3_libversion(), "3.55.0");
  EXPECT_EQ(SQLITE_VERSION_NUMBER, 3055000);
}

TEST(SqliteOracleTest, CreatesADatabaseWhoseHeaderMatchesTheSpec) {
  TempDir dir;
  const std::string path = dir.file("created.db");
  {
    OracleDb db(path);
    db.exec("PRAGMA page_size=4096; CREATE TABLE t(a INTEGER, b TEXT);"
            "INSERT INTO t VALUES (1, 'one'), (2, 'two');");
    EXPECT_EQ(db.query("SELECT a, b FROM t ORDER BY a"),
              (std::vector<std::vector<std::string>>{{"1", "one"}, {"2", "two"}}));
    EXPECT_EQ(db.integrity_check(), "ok");
  }
  const std::vector<unsigned char> bytes = read_file(path);
  ASSERT_GE(bytes.size(), 100u);
  EXPECT_EQ(std::memcmp(bytes.data(), "SQLite format 3\0", 16), 0);
  EXPECT_EQ(read_be(bytes, 16, 2), 4096u);        // page size
  EXPECT_EQ(bytes[18], 1);                       // rollback journal mode
  EXPECT_EQ(bytes[19], 1);
  EXPECT_EQ(bytes[20], 0);                       // reserved bytes per page
  EXPECT_EQ(bytes[21], 64);                      // payload fractions
  EXPECT_EQ(bytes[22], 32);
  EXPECT_EQ(bytes[23], 32);
  EXPECT_EQ(read_be(bytes, 44, 4), 4u);           // schema format
  EXPECT_EQ(read_be(bytes, 56, 4), 1u);           // UTF-8
  EXPECT_EQ(read_be(bytes, 96, 4), 3055000u);     // last writer's version
  EXPECT_EQ(bytes.size() % 4096, 0u);
  EXPECT_EQ(read_be(bytes, 28, 4) * 4096, bytes.size());  // size in pages, valid
  EXPECT_EQ(bytes[100], 13);                     // page 1 is a table leaf
}

// WAL mode is recorded in header bytes 18-19 = 2 (spec §10.1).
TEST(SqliteOracleTest, WalModeSetsTheFileFormatVersions) {
  TempDir dir;
  const std::string path = dir.file("wal.db");
  {
    OracleDb db(path);
    EXPECT_EQ(db.query("PRAGMA journal_mode=WAL"), (std::vector<std::vector<std::string>>{{"wal"}}));
    db.exec("CREATE TABLE t(x)");
  }
  const std::vector<unsigned char> bytes = read_file(path);
  ASSERT_GE(bytes.size(), 100u);
  EXPECT_EQ(bytes[18], 2);
  EXPECT_EQ(bytes[19], 2);
  EXPECT_FALSE(std::filesystem::exists(path + "-wal"));  // checkpointed on close
}

TEST(SqliteOracleTest, ErrorsCarrySqlitesMessage) {
  TempDir dir;
  OracleDb db(dir.file("errors.db"));
  try {
    db.exec("CREATE TABLE (");
    FAIL() << "expected an error";
  } catch (const std::runtime_error& error) {
    EXPECT_NE(std::string(error.what()).find("syntax error"), std::string::npos) << error.what();
  }
}

TEST(SqliteOracleTest, TempDirIsRemoved) {
  std::filesystem::path path;
  {
    TempDir dir;
    path = dir.path();
    OracleDb db(dir.file("x.db"));
    db.exec("CREATE TABLE t(x)");
    EXPECT_TRUE(std::filesystem::exists(path));
  }
  EXPECT_FALSE(std::filesystem::exists(path));
}

}  // namespace
}  // namespace sqlite_mt
