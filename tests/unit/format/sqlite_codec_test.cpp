// SQLite format 3 codecs (roadmap M3-4; docs/file_format/spec.md §4;
// FR-FMT-06, FR-DUR-05): varints, big-endian integers, serial types and
// records, checked at every boundary and byte for byte against records the
// pinned SQLite writes.

#include "format/sqlite_codec.h"

#include "support/sqlite_oracle.h"

#include <sqlite3.h>

#include <gtest/gtest.h>

#include <cmath>
#include <cstdint>
#include <limits>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace sqlite_mt {
namespace {

using namespace sqlite_format;
using Bytes = std::vector<std::uint8_t>;

Bytes varint_bytes(std::uint64_t value) {
  std::uint8_t buffer[kMaxVarintSize];
  const std::size_t size = put_varint(value, buffer);
  return Bytes(buffer, buffer + size);
}

Bytes bytes_of(const std::string& s) { return Bytes(s.begin(), s.end()); }

// --- Varints -----------------------------------------------------------------------

// UTF-16 text (read-only databases, spec §8) converts to UTF-8 as SQLite's
// sqlite3VdbeMemTranslate does in its default build: an odd last byte is
// dropped, a surrogate takes the next code unit without checking it, a
// surrogate at the end stays as it is. Checked against SQLite itself: the
// bytes as text of a UTF-16 database, read back as UTF-8.
std::string sqlite_utf8_of(const std::string& utf16, bool big_endian) {
  sqlite3* db = nullptr;
  if (sqlite3_open(":memory:", &db) != SQLITE_OK) throw std::runtime_error("open");
  const std::string pragma = std::string("PRAGMA encoding = '") + (big_endian ? "UTF-16be" : "UTF-16le") + "'";
  sqlite3_exec(db, pragma.c_str(), nullptr, nullptr, nullptr);
  sqlite3_stmt* stmt = nullptr;
  // CAST of a blob to TEXT takes its bytes as text in the database encoding.
  if (sqlite3_prepare_v2(db, "SELECT CAST(? AS TEXT)", -1, &stmt, nullptr) != SQLITE_OK) throw std::runtime_error("prepare");
  sqlite3_bind_blob(stmt, 1, utf16.data(), static_cast<int>(utf16.size()), SQLITE_TRANSIENT);
  std::string out;
  if (sqlite3_step(stmt) == SQLITE_ROW) {
    const auto* text = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 0));
    out.assign(text != nullptr ? text : "", static_cast<std::size_t>(sqlite3_column_bytes(stmt, 0)));
  }
  sqlite3_finalize(stmt);
  sqlite3_close(db);
  return out;
}

TEST(SqliteTextTest, Utf16ConvertsToUtf8AsSqliteConvertsIt) {
  const std::vector<std::vector<int>> cases = {
      {},
      {'a', 'b'},
      {0x00E4, 0x20AC},    // two- and three-byte UTF-8
      {0xD83D, 0xDE00},    // a surrogate pair: U+1F600
      {0xD83D},            // a high surrogate at the end
      {0xDE00, 'x'},       // a low surrogate first: combined anyway
      {0xD800, 'y', 'z'},  // a high surrogate and a non-surrogate
      {'q', 0x0000, 'r'},  // an embedded NUL
      {0xFFFF, 0x0080},
  };
  for (const bool big_endian : {false, true}) {
    for (const auto& units : cases) {
      std::string bytes;
      for (const int u : units) {
        const char hi = static_cast<char>((u >> 8) & 0xFF);
        const char lo = static_cast<char>(u & 0xFF);
        bytes += big_endian ? std::string{hi, lo} : std::string{lo, hi};
      }
      for (const std::string& input : {bytes, bytes + "A"}) {  // and with an odd last byte
        SCOPED_TRACE(std::string(big_endian ? "UTF-16be" : "UTF-16le") + ", " + std::to_string(input.size()) + " bytes");
        EXPECT_EQ(utf16_to_utf8(input, big_endian), sqlite_utf8_of(input, big_endian));
      }
    }
  }
}
TEST(SqliteVarintTest, KnownEncodings) {
  EXPECT_EQ(varint_bytes(0), (Bytes{0x00}));
  EXPECT_EQ(varint_bytes(127), (Bytes{0x7F}));
  EXPECT_EQ(varint_bytes(128), (Bytes{0x81, 0x00}));
  EXPECT_EQ(varint_bytes(240), (Bytes{0x81, 0x70}));
  EXPECT_EQ(varint_bytes(16383), (Bytes{0xFF, 0x7F}));
  EXPECT_EQ(varint_bytes(16384), (Bytes{0x81, 0x80, 0x00}));
  // 56 bits: the last value that fits eight 7-bit groups.
  EXPECT_EQ(varint_bytes((std::uint64_t{1} << 56) - 1),
            (Bytes{0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0x7F}));
  // From 2^56 on: nine bytes, the ninth holding the low 8 bits and the
  // eight 7-bit groups the 56 bits above (2^56 >> 8 = 2^48: the top bit of
  // the second group).
  EXPECT_EQ(varint_bytes(std::uint64_t{1} << 56),
            (Bytes{0x80, 0xC0, 0x80, 0x80, 0x80, 0x80, 0x80, 0x80, 0x00}));
  EXPECT_EQ(varint_bytes(~std::uint64_t{0}), Bytes(9, 0xFF));
}

TEST(SqliteVarintTest, RoundTripsAtEveryLengthBoundary) {
  std::vector<std::uint64_t> values = {0, ~std::uint64_t{0}};
  for (int bits = 7; bits <= 63; bits += 7) {
    const std::uint64_t edge = std::uint64_t{1} << bits;
    values.push_back(edge - 1);
    values.push_back(edge);
    values.push_back(edge + 1);
  }
  values.push_back(std::uint64_t{1} << 63);
  for (const std::uint64_t value : values) {
    SCOPED_TRACE(value);
    const Bytes encoded = varint_bytes(value);
    EXPECT_EQ(encoded.size(), varint_size(value));
    const Result<Varint> decoded = get_varint(encoded.data(), encoded.size());
    ASSERT_TRUE(decoded.ok());
    EXPECT_EQ(decoded.value().value, value);
    EXPECT_EQ(decoded.value().size, encoded.size());
    // One byte short is corrupt, never a read past the end.
    const Result<Varint> short_read = get_varint(encoded.data(), encoded.size() - 1);
    EXPECT_EQ(short_read.status().code(), StatusCode::kCorrupt);
  }
}

TEST(SqliteVarintTest, ReadsOnlyWhatItNeeds) {
  const Bytes data = {0x81, 0x00, 0xFF, 0xFF};
  const Result<Varint> decoded = get_varint(data.data(), data.size());
  ASSERT_TRUE(decoded.ok());
  EXPECT_EQ(decoded.value().value, 128u);
  EXPECT_EQ(decoded.value().size, 2u);
  EXPECT_EQ(get_varint(data.data(), 0).status().code(), StatusCode::kCorrupt);
}

TEST(SqliteBigEndianTest, PutAndGetEveryWidth) {
  std::uint8_t buffer[8];
  put_be(0x0102030405060708u, 8, buffer);
  EXPECT_EQ(Bytes(buffer, buffer + 8), (Bytes{1, 2, 3, 4, 5, 6, 7, 8}));
  EXPECT_EQ(get_be(buffer, 8), 0x0102030405060708u);
  put_be(0xABCDEF, 3, buffer);
  EXPECT_EQ(Bytes(buffer, buffer + 3), (Bytes{0xAB, 0xCD, 0xEF}));
  EXPECT_EQ(get_be(buffer, 3), 0xABCDEFu);
  EXPECT_EQ(get_be(buffer, 1), 0xABu);
}

// --- Serial types ------------------------------------------------------------------

TEST(SqliteSerialTypeTest, IntegersUseTheSmallestType) {
  const std::vector<std::pair<std::int64_t, std::uint64_t>> cases = {
      {0, 8}, {1, 9}, {2, 1}, {-1, 1}, {127, 1}, {-128, 1}, {128, 2}, {-129, 2},
      {32767, 2}, {32768, 3}, {-32769, 3}, {8388607, 3}, {8388608, 4}, {-8388609, 4},
      {2147483647, 4}, {2147483648LL, 5}, {-2147483649LL, 5},
      {(std::int64_t{1} << 47) - 1, 5}, {std::int64_t{1} << 47, 6}, {-(std::int64_t{1} << 47) - 1, 6},
      {std::numeric_limits<std::int64_t>::max(), 6}, {std::numeric_limits<std::int64_t>::min(), 6}};
  for (const auto& c : cases) {
    EXPECT_EQ(serial_type(Value::of_integer(c.first)), c.second) << c.first;
  }
  // Before schema format 4 there are no types 8 and 9.
  EXPECT_EQ(serial_type(Value::of_integer(0), 3), 1u);
  EXPECT_EQ(serial_type(Value::of_integer(1), 1), 1u);
}

TEST(SqliteSerialTypeTest, OtherTypes) {
  EXPECT_EQ(serial_type(Value::null()), 0u);
  EXPECT_EQ(serial_type(Value::of_real(2.5)), 7u);
  EXPECT_EQ(serial_type(Value::of_real(std::nan(""))), 0u);  // SQLite stores NaN as NULL
  EXPECT_EQ(serial_type(Value::of_text("")), 13u);
  EXPECT_EQ(serial_type(Value::of_text("abc")), 19u);
  EXPECT_EQ(serial_type(Value::of_blob("")), 12u);
  EXPECT_EQ(serial_type(Value::of_blob("ab")), 16u);
}

TEST(SqliteSerialTypeTest, Sizes) {
  const std::vector<std::pair<std::uint64_t, std::size_t>> cases = {
      {0, 0}, {1, 1}, {2, 2}, {3, 3}, {4, 4}, {5, 6}, {6, 8}, {7, 8}, {8, 0}, {9, 0},
      {12, 0}, {13, 0}, {14, 1}, {15, 1}, {19, 3}};
  for (const auto& c : cases) {
    const Result<std::size_t> size = serial_type_size(c.first);
    ASSERT_TRUE(size.ok()) << c.first;
    EXPECT_EQ(size.value(), c.second) << c.first;
  }
  // 10 and 11 are reserved; SQLite reads them as NULL without bytes
  // (sqlite3VdbeSerialGet), and so must we.
  EXPECT_EQ(serial_type_size(10).value(), 0u);
  EXPECT_EQ(serial_type_size(11).value(), 0u);
  EXPECT_EQ(serial_type_size(13 + 2 * 100, 99).status().code(), StatusCode::kCorrupt);
}

// --- Records -----------------------------------------------------------------------

TEST(SqliteRecordTest, KnownEncoding) {
  // NULL, 1, 'a': header size 4, types 0, 9, 15, then the one text byte.
  EXPECT_EQ(bytes_of(encode_record({Value::null(), Value::of_integer(1), Value::of_text("a")})),
            (Bytes{0x04, 0x00, 0x09, 0x0F, 'a'}));
  // -2 and 2.0: types 1 and 7.
  EXPECT_EQ(bytes_of(encode_record({Value::of_integer(-2), Value::of_real(2.0)})),
            (Bytes{0x03, 0x01, 0x07, 0xFE, 0x40, 0x00, 0, 0, 0, 0, 0, 0}));
  EXPECT_EQ(bytes_of(encode_record({})), (Bytes{0x01}));
}

// The header size counts its own varint: at 126 one-byte types it still
// fits one byte (127); one more type makes it two bytes (129).
TEST(SqliteRecordTest, HeaderSizeGrowsPastOneByte) {
  const std::vector<Value> fit(126, Value::null());
  const std::string a = encode_record(fit);
  EXPECT_EQ(static_cast<unsigned char>(a[0]), 127);
  const std::vector<Value> grow(127, Value::null());
  const std::string b = encode_record(grow);
  EXPECT_EQ(static_cast<unsigned char>(b[0]), 0x81);
  EXPECT_EQ(static_cast<unsigned char>(b[1]), 0x01);  // 129
  EXPECT_EQ(b.size(), 129u);
  for (const std::string& record : {a, b}) {
    const auto* p = reinterpret_cast<const std::uint8_t*>(record.data());
    ASSERT_TRUE(decode_record(p, record.size()).ok());
  }
}

// And at the two-to-three-byte boundary: 16381 one-byte types give a
// header of 16383 (two-byte varint); 16382 give 16385 (three-byte varint).
TEST(SqliteRecordTest, HeaderSizeGrowsPastTwoBytes) {
  for (const auto& c : {std::make_pair(std::size_t{16381}, std::uint64_t{16383}),
                        std::make_pair(std::size_t{16382}, std::uint64_t{16385})}) {
    const std::string record = encode_record(std::vector<Value>(c.first, Value::null()));
    const auto* p = reinterpret_cast<const std::uint8_t*>(record.data());
    const Result<Varint> header = get_varint(p, record.size());
    ASSERT_TRUE(header.ok());
    EXPECT_EQ(header.value().value, c.second) << c.first;
    EXPECT_EQ(record.size(), c.second);
    const Result<std::vector<Value>> decoded = decode_record(p, record.size());
    ASSERT_TRUE(decoded.ok());
    EXPECT_EQ(decoded.value().size(), c.first);
  }
}

// NaN bits in a stored real read as NULL, as SQLite reads them.
TEST(SqliteRecordTest, StoredNanReadsAsNull) {
  const Bytes record = {0x02, 0x07, 0x7F, 0xF8, 0, 0, 0, 0, 0, 0};  // quiet NaN
  const Result<std::vector<Value>> decoded = decode_record(record.data(), record.size());
  ASSERT_TRUE(decoded.ok());
  EXPECT_EQ(decoded.value(), std::vector<Value>{Value::null()});
}

std::vector<Value> sample_values() {
  return {Value::null(),
          Value::of_integer(0),
          Value::of_integer(1),
          Value::of_integer(-1),
          Value::of_integer(127),
          Value::of_integer(128),
          Value::of_integer(-32769),
          Value::of_integer(8388608),
          Value::of_integer(2147483648LL),
          Value::of_integer(std::int64_t{1} << 47),
          Value::of_integer(std::numeric_limits<std::int64_t>::min()),
          Value::of_integer(std::numeric_limits<std::int64_t>::max()),
          Value::of_real(3.5),
          Value::of_real(-0.0),
          Value::of_real(1e300),
          Value::of_text(""),
          Value::of_text("hello"),
          Value::of_text("\xc3\xa9t\xc3\xa9"),  // UTF-8
          Value::of_blob(std::string("\x00\xff", 2)),
          Value::of_blob("")};
}

TEST(SqliteRecordTest, RoundTripsEveryKind) {
  const std::vector<Value> values = sample_values();
  const std::string record = encode_record(values);
  const Result<std::vector<Value>> decoded =
      decode_record(reinterpret_cast<const std::uint8_t*>(record.data()), record.size());
  ASSERT_TRUE(decoded.ok()) << decoded.status().to_string();
  EXPECT_EQ(decoded.value(), values);
}

TEST(SqliteRecordTest, MalformedRecordsAreCorrupt) {
  const auto corrupt = [](const Bytes& bytes) {
    return decode_record(bytes.data(), bytes.size()).status().code() == StatusCode::kCorrupt;
  };
  EXPECT_TRUE(corrupt({0x05, 0x00}));                 // header size beyond the record
  EXPECT_TRUE(corrupt({0x80, 0x01}));                 // header size 1, smaller than its 2-byte varint
  EXPECT_TRUE(corrupt({0x03, 0x00, 0x81}));           // a type varint runs past the header
  EXPECT_TRUE(corrupt({0x02, 0x04, 0x00, 0x01}));     // 4-byte integer, 2 bytes left
  EXPECT_TRUE(corrupt({0x02, 0x13, 'a', 'b'}));       // 3-byte text, 2 bytes left
  EXPECT_TRUE(corrupt({0x02, 0x01, 0x05, 0x00}));     // a byte after the last value
  EXPECT_TRUE(corrupt({0x02, 0xFF}));                 // a huge text length, truncated varint
  EXPECT_FALSE(corrupt({0x02, 0x01, 0x05}));          // the integer 5
}

// decode_record_into builds only the columns asked for (M4.5-6): the
// others read as NULL, but every check still covers them, so a damaged
// record fails the same way whichever columns a statement reads.
TEST(SqliteRecordTest, OnlyTheWantedColumnsAreBuilt) {
  const std::string encoded = sqlite_format::encode_record(
      {Value::of_integer(7), Value::of_text("text"), Value::of_real(2.5), Value::of_blob("ab")});
  const Bytes record(encoded.begin(), encoded.end());
  std::vector<Value> values = {Value::of_text("left over")};
  const std::vector<bool> wanted = {false, true, false};  // the 4th column: past the mask, not wanted
  ASSERT_TRUE(decode_record_into(record.data(), record.size(), &values, &wanted).ok());
  ASSERT_EQ(values.size(), 4u);
  EXPECT_EQ(values[0].type, Value::Type::kNull);
  EXPECT_EQ(values[1].type, Value::Type::kText);
  EXPECT_EQ(values[1].bytes, "text");
  EXPECT_EQ(values[2].type, Value::Type::kNull);
  EXPECT_EQ(values[3].type, Value::Type::kNull);
  ASSERT_TRUE(decode_record_into(record.data(), record.size(), &values).ok());  // all
  EXPECT_EQ(values, decode_record(record.data(), record.size()).value());

  const std::vector<bool> first = {true};
  const auto status = [&](const Bytes& bytes) {
    std::vector<Value> out;
    return decode_record_into(bytes.data(), bytes.size(), &out, &first);
  };
  const auto whole = [](const Bytes& bytes) { return decode_record(bytes.data(), bytes.size()).status(); };
  for (const Bytes& damaged : std::vector<Bytes>{
           {0x03, 0x01, 0x13, 0x05, 'a', 'b'},        // the unwanted 3-byte text has 2 bytes
           {0x03, 0x01, 0x01, 0x05, 0x06, 0x07},      // a byte after the last, unwanted, value
           {0x04, 0x01, 0x01, 0x81, 0x05, 0x06},      // an unwanted type runs past the header
       }) {
    EXPECT_EQ(status(damaged).code(), StatusCode::kCorrupt);
    EXPECT_STREQ(status(damaged).message(), whole(damaged).message());
  }
}

// --- Against SQLite ----------------------------------------------------------------

// The payloads of the cells of one table leaf page of a database file.
// A failed expectation throws, which fails the test without reading past
// the file.
std::vector<Bytes> leaf_payloads(const std::vector<unsigned char>& file, std::size_t page_size,
                                 std::size_t page) {
  const auto require = [](bool ok, const char* what) {
    if (!ok) throw std::runtime_error(std::string("leaf_payloads: ") + what);
  };
  const std::size_t base = (page - 1) * page_size;
  const std::size_t header = base + (page == 1 ? 100 : 0);
  require(base + page_size <= file.size(), "page beyond the file");
  require(file[header] == 13, "not a table leaf");
  const std::size_t cells = test_support::read_be(file, header + 3, 2);
  std::vector<Bytes> payloads;
  for (std::size_t i = 0; i < cells; ++i) {
    std::size_t at = base + test_support::read_be(file, header + 8 + 2 * i, 2);
    require(at < base + page_size, "cell pointer beyond the page");
    const Result<Varint> size = get_varint(&file[at], base + page_size - at);
    require(size.ok(), "bad payload size");
    at += size.value().size;
    const Result<Varint> rowid = get_varint(&file[at], base + page_size - at);
    require(rowid.ok(), "bad rowid");
    at += rowid.value().size;
    require(size.value().value <= page_size - 35, "the test expects no overflow");
    require(at + size.value().value <= base + page_size, "payload beyond the page");
    payloads.emplace_back(file.begin() + static_cast<std::ptrdiff_t>(at),
                          file.begin() + static_cast<std::ptrdiff_t>(at + size.value().value));
  }
  return payloads;
}

// Byte-for-byte agreement (FR-FMT-06): for values of every serial type,
// the record SQLite stores equals the one encode_record builds, and
// decode_record reads SQLite's record back to the same values.
// SQLite never writes these, but reads an empty payload and a header size
// of 0 as a record without columns (OP_Column, "for historical reasons").
TEST(SqliteRecordTest, EmptyRecordsHaveNoColumns) {
  const Bytes empty;
  const Bytes zero = {0x00, 0x00, 0x00};  // e.g. a padded empty cell read whole
  for (const Bytes* record : {&empty, &zero}) {
    const Result<std::vector<Value>> values = decode_record(record->data(), record->size());
    ASSERT_TRUE(values.ok()) << values.status().to_string();
    EXPECT_TRUE(values.value().empty());
  }
}

TEST(SqliteRecordTest, ReservedTypesReadAsNull) {
  const Bytes record = {0x04, 0x0A, 0x0B, 0x01, 0x07};  // types 10, 11, 1; value 7
  const Result<std::vector<Value>> values = decode_record(record.data(), record.size());
  ASSERT_TRUE(values.ok()) << values.status().to_string();
  ASSERT_EQ(values.value().size(), 3u);
  EXPECT_EQ(values.value()[0].type, Value::Type::kNull);
  EXPECT_EQ(values.value()[1].type, Value::Type::kNull);
  EXPECT_EQ(values.value()[2].integer, 7);
}

// SQLite refuses a record header larger than 98307 bytes (32768 columns of
// at most 3 bytes each, plus the size itself; sqlite3VdbeRecordCompare,
// OP_Column), so a crafted header cannot make the decoder build a huge
// list of types.
TEST(SqliteRecordTest, HeaderOverTheSqliteLimitIsCorrupt) {
  const auto record_with_header = [](std::size_t header_size) {
    Bytes record(header_size, 0x00);  // NULL types after the size
    record[0] = static_cast<std::uint8_t>(0x80 | (header_size >> 14));
    record[1] = static_cast<std::uint8_t>(0x80 | ((header_size >> 7) & 0x7F));
    record[2] = static_cast<std::uint8_t>(header_size & 0x7F);
    return record;
  };
  const Bytes largest = record_with_header(98307);
  const Result<std::vector<Value>> ok = decode_record(largest.data(), largest.size());
  ASSERT_TRUE(ok.ok()) << ok.status().to_string();
  EXPECT_EQ(ok.value().size(), 98304u);
  const Bytes over = record_with_header(98308);
  EXPECT_EQ(decode_record(over.data(), over.size()).status().code(), StatusCode::kCorrupt);
}

TEST(SqliteRecordTest, MatchesTheRecordsSqliteWrites) {
  test_support::TempDir dir;
  const std::string path = dir.file("records.db");
  const std::vector<Value> values = sample_values();
  {
    test_support::OracleDb db(path);
    // No declared types: no affinity, so SQLite stores the values as given.
    db.exec("PRAGMA page_size=4096; CREATE TABLE t(v)");
    db.exec(
        "INSERT INTO t VALUES (NULL), (0), (1), (-1), (127), (128), (-32769), (8388608),"
        " (2147483648), (140737488355328), (-9223372036854775808), (9223372036854775807),"
        " (3.5), (-0.0), (1e300), (''), ('hello'), ('\xc3\xa9t\xc3\xa9'), (x'00ff'), (x'')");
    // And one record with every value in its columns.
    std::string columns;
    std::string row;
    const char* literals[] = {"NULL", "0", "1", "-1", "127", "128", "-32769", "8388608",
                              "2147483648", "140737488355328", "-9223372036854775808",
                              "9223372036854775807", "3.5", "-0.0", "1e300", "''", "'hello'",
                              "'\xc3\xa9t\xc3\xa9'", "x'00ff'", "x''"};
    for (std::size_t i = 0; i < values.size(); ++i) {
      columns += (i == 0 ? "c" : ", c") + std::to_string(i);
      row += (i == 0 ? "" : ", ") + std::string(literals[i]);
    }
    db.exec("CREATE TABLE wide(" + columns + ")");
    db.exec("INSERT INTO wide VALUES (" + row + ")");
  }
  const std::vector<unsigned char> file = test_support::read_file(path);
  // Root pages: t is page 2, wide page 3 (created in that order).
  const std::vector<Bytes> narrow = leaf_payloads(file, 4096, 2);
  ASSERT_EQ(narrow.size(), values.size());
  for (std::size_t i = 0; i < values.size(); ++i) {
    SCOPED_TRACE(i);
    const Value& expected = values[i];  // -0.0 included: SQLite keeps its sign bit
    EXPECT_EQ(bytes_of(encode_record({expected})), narrow[i]);
    const Result<std::vector<Value>> decoded = decode_record(narrow[i].data(), narrow[i].size());
    ASSERT_TRUE(decoded.ok());
    EXPECT_EQ(decoded.value(), std::vector<Value>{expected});
  }
  const std::vector<Bytes> wide = leaf_payloads(file, 4096, 3);
  ASSERT_EQ(wide.size(), 1u);
  EXPECT_EQ(bytes_of(encode_record(values)), wide[0]);
}

}  // namespace
}  // namespace sqlite_mt
