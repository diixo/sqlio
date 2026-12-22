// What sqlite_mt_open_v2 opens (roadmap M4-10): flags, ":memory:" and URI
// filenames, decided as sqlite3_open_v2 and sqlite3ParseUri decide them.

#include "capi/open_target.h"

#include "sqlite_mt/sqlite_mt.h"

#include <gtest/gtest.h>

namespace sqlite_mt {
namespace capi {
namespace {

constexpr int kRo = SQLITE_MT_OPEN_READONLY;
constexpr int kRw = SQLITE_MT_OPEN_READWRITE;
constexpr int kRwc = SQLITE_MT_OPEN_READWRITE | SQLITE_MT_OPEN_CREATE;
constexpr int kUri = SQLITE_MT_OPEN_URI;

TEST(OpenTargetTest, FlagsNeedOneAccessModeAndNothingUnknown) {
  EXPECT_EQ(decide_open("a.db", 0).code, SQLITE_MT_MISUSE);
  EXPECT_EQ(decide_open("a.db", SQLITE_MT_OPEN_READONLY | SQLITE_MT_OPEN_CREATE).code, SQLITE_MT_MISUSE);
  EXPECT_EQ(decide_open("a.db", SQLITE_MT_OPEN_READONLY | SQLITE_MT_OPEN_READWRITE).code, SQLITE_MT_MISUSE);
  EXPECT_EQ(decide_open("a.db", SQLITE_MT_OPEN_CREATE).code, SQLITE_MT_MISUSE);
  EXPECT_EQ(decide_open("a.db", kRwc | 0x00010000).code, SQLITE_MT_MISUSE) << "FULLMUTEX";
  EXPECT_EQ(decide_open("a.db", kRwc | 0x00020000).code, SQLITE_MT_MISUSE) << "SHAREDCACHE";
  EXPECT_EQ(decide_open("a.db", kRwc | 0x00000008).code, SQLITE_MT_MISUSE) << "DELETEONCLOSE";
  const OpenDecision ro = decide_open("a.db", kRo | SQLITE_MT_OPEN_NOMUTEX | SQLITE_MT_OPEN_PRIVATECACHE);
  ASSERT_EQ(ro.code, SQLITE_MT_OK);
  EXPECT_TRUE(ro.target.read_only);
  EXPECT_FALSE(ro.target.create);
  EXPECT_EQ(ro.target.path, "a.db");
  const OpenDecision rwc = decide_open("a.db", kRwc | SQLITE_MT_OPEN_EXRESCODE);
  ASSERT_EQ(rwc.code, SQLITE_MT_OK);
  EXPECT_FALSE(rwc.target.read_only);
  EXPECT_TRUE(rwc.target.create);
  EXPECT_FALSE(rwc.target.memory);
}

TEST(OpenTargetTest, MemoryDatabases) {
  for (const char* name : {":memory:", ""}) {
    const OpenDecision d = decide_open(name, kRwc);
    ASSERT_EQ(d.code, SQLITE_MT_OK);
    EXPECT_TRUE(d.target.memory) << name;
  }
  EXPECT_TRUE(decide_open(nullptr, kRwc).target.memory);
  EXPECT_TRUE(decide_open("a.db", kRwc | SQLITE_MT_OPEN_MEMORY).target.memory);
  EXPECT_TRUE(decide_open("file::memory:", kRwc | kUri).target.memory);
  const OpenDecision mode = decide_open("file:a.db?mode=memory", kRo | kUri);
  ASSERT_EQ(mode.code, SQLITE_MT_OK);
  EXPECT_TRUE(mode.target.memory);
  EXPECT_FALSE(mode.target.read_only) << "mode=memory replaces the access bits, as in SQLite";
}

TEST(OpenTargetTest, WithoutTheUriFlagANameIsAPath) {
  const OpenDecision d = decide_open("file:a.db?mode=ro", kRwc);
  ASSERT_EQ(d.code, SQLITE_MT_OK);
  EXPECT_EQ(d.target.path, "file:a.db?mode=ro");
  EXPECT_FALSE(d.target.read_only);
}

TEST(OpenTargetTest, UriPathsAuthoritiesAndEscapes) {
  EXPECT_EQ(decide_open("file:a.db", kRwc | kUri).target.path, "a.db");
  EXPECT_EQ(decide_open("file:///tmp/a.db", kRwc | kUri).target.path, "/tmp/a.db");
  EXPECT_EQ(decide_open("file://localhost/tmp/a.db", kRwc | kUri).target.path, "/tmp/a.db");
  const OpenDecision host = decide_open("file://host/a.db", kRwc | kUri);
  EXPECT_EQ(host.code, SQLITE_MT_ERROR);
  EXPECT_STREQ(host.message, "invalid uri authority");
  EXPECT_EQ(decide_open("file://otherhost/a.db", kRwc | kUri).code, SQLITE_MT_ERROR) << "as long as localhost";
  EXPECT_EQ(decide_open("file:a%20b%2fc.db", kRwc | kUri).target.path, "a b/c.db");
  EXPECT_EQ(decide_open("file:a%zz.db", kRwc | kUri).target.path, "a%zz.db") << "not an escape";
  EXPECT_EQ(decide_open("file:a.db#x?mode=ro", kRwc | kUri).target.path, "a.db");
  EXPECT_FALSE(decide_open("file:a.db#x?mode=ro", kRwc | kUri).target.read_only) << "after '#'";
  const OpenDecision nul = decide_open("file:a.db%00junk?mode=ro", kRwc | kUri);
  EXPECT_EQ(nul.target.path, "a.db") << "%00 drops the rest of the path";
  EXPECT_TRUE(nul.target.read_only);
#if defined(_WIN32)
  EXPECT_EQ(decide_open("file:///C:/data/a.db", kRwc | kUri).target.path, "C:/data/a.db");
#endif
}

TEST(OpenTargetTest, UriModes) {
  const OpenDecision ro = decide_open("file:a.db?mode=ro", kRwc | kUri);
  ASSERT_EQ(ro.code, SQLITE_MT_OK);
  EXPECT_TRUE(ro.target.read_only);
  EXPECT_FALSE(ro.target.create);
  const OpenDecision rw = decide_open("file:a.db?mode=rw", kRwc | kUri);
  EXPECT_FALSE(rw.target.read_only);
  EXPECT_FALSE(rw.target.create);
  EXPECT_TRUE(decide_open("file:a.db?mode=rwc", kRwc | kUri).target.create);
  const OpenDecision more = decide_open("file:a.db?mode=rwc", kRw | kUri);
  EXPECT_EQ(more.code, SQLITE_MT_PERM);
  EXPECT_STREQ(more.message, "access mode not allowed");
  EXPECT_EQ(decide_open("file:a.db?mode=rw", kRo | kUri).code, SQLITE_MT_PERM);
  // sqlite3ParseUri compares with the flags' MEMORY bit included, so with
  // it any access mode is allowed.
  const OpenDecision quirk = decide_open("file:a.db?mode=rwc", kRo | SQLITE_MT_OPEN_MEMORY | kUri);
  ASSERT_EQ(quirk.code, SQLITE_MT_OK);
  EXPECT_FALSE(quirk.target.memory);
  EXPECT_TRUE(quirk.target.create);
  const OpenDecision bad = decide_open("file:a.db?mode=x", kRwc | kUri);
  EXPECT_EQ(bad.code, SQLITE_MT_ERROR);
  EXPECT_STREQ(bad.message, "no such access mode");
  EXPECT_TRUE(decide_open("file:a.db?mode=rw&mode=ro", kRwc | kUri).target.read_only) << "the last one counts";
  EXPECT_TRUE(decide_open("file:a.db?&=v&mode=ro", kRwc | kUri).target.read_only) << "an empty name is skipped";
  EXPECT_TRUE(decide_open("file:a.db?=mode&=ro&mode=ro", kRwc | kUri).target.read_only);
  EXPECT_EQ(decide_open("file:a.db?=x&mode=x", kRwc | kUri).code, SQLITE_MT_ERROR);
}

TEST(OpenTargetTest, UriParameters) {
  EXPECT_EQ(decide_open("file:a.db?vfs=unix", kRwc | kUri).code, SQLITE_MT_ERROR);
  EXPECT_STREQ(decide_open("file:a.db?vfs=unix", kRwc | kUri).message, "no such vfs");
  EXPECT_EQ(decide_open("file:a.db?cache=shared", kRwc | kUri).code, SQLITE_MT_ERROR);
  EXPECT_STREQ(decide_open("file:a.db?cache=shared", kRwc | kUri).message, "shared cache is not supported");
  EXPECT_EQ(decide_open("file:a.db?cache=private", kRwc | kUri).code, SQLITE_MT_OK);
  EXPECT_EQ(decide_open("file:a.db?cache=x", kRwc | kUri).code, SQLITE_MT_ERROR);
  const OpenDecision ignored = decide_open("file:a.db?psow=0&immutable=0&mode=ro", kRwc | kUri);
  ASSERT_EQ(ignored.code, SQLITE_MT_OK);
  EXPECT_TRUE(ignored.target.read_only);
}

}  // namespace
}  // namespace capi
}  // namespace sqlite_mt
