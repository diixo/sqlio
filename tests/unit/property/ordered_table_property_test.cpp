// Property test: random operation sequences on OrderedTable give exactly the
// results of the reference model (roadmap M1-6; docs/testing/strategy.md).
//
// Seeds are fixed for CI. To replay one seed, set MULTISQLITE_SEED=<n>; a
// failure message names the seed and the operation number.

#include "storage/ordered_table.h"
#include "support/reference_model.h"

#include <gtest/gtest.h>

#include <cstdint>
#include <cstdlib>
#include <iterator>
#include <optional>
#include <random>
#include <sstream>
#include <string>
#include <vector>

namespace multisqlite {
namespace {

using test_support::ReferenceTable;

constexpr int kOperationsPerSeed = 10000;
constexpr std::uint64_t kCiSeeds[] = {1, 2, 3, 4, 5, 6, 7, 8, 0xC0FFEE, 0x5EED};

// MULTISQLITE_SEED from the environment: unset or empty means "use the CI
// seeds"; otherwise it must be a decimal number or 0x-prefixed hex.
// Anything else fails the test with a clear message instead of guessing.
std::optional<std::uint64_t> parse_seed(const std::string& text, std::string* error) {
  const bool hex = text.size() > 2 && text[0] == '0' && (text[1] == 'x' || text[1] == 'X');
  const std::string digits = hex ? text.substr(2) : text;
  const std::string allowed = hex ? "0123456789abcdefABCDEF" : "0123456789";
  if (digits.empty() || digits.find_first_not_of(allowed) != std::string::npos) {
    *error = "MULTISQLITE_SEED must be a decimal number or 0x-prefixed hex: '" + text + "'";
    return std::nullopt;
  }
  try {
    return std::stoull(digits, nullptr, hex ? 16 : 10);
  } catch (const std::out_of_range&) {
    *error = "MULTISQLITE_SEED does not fit in 64 bits: '" + text + "'";
    return std::nullopt;
  }
}

std::string seed_variable() {
#if defined(_MSC_VER)
  char* raw = nullptr;
  std::size_t length = 0;
  if (_dupenv_s(&raw, &length, "MULTISQLITE_SEED") != 0 || raw == nullptr) return "";
  const std::string text(raw);
  std::free(raw);
  return text;
#else
  const char* raw = std::getenv("MULTISQLITE_SEED");
  return raw == nullptr ? std::string() : std::string(raw);
#endif
}

// A small key space so that operations collide often. It includes the empty
// key, NUL bytes, and bytes on both sides of 0x80 to exercise ordering.
std::vector<std::string> make_key_pool() {
  const std::vector<std::string> alphabet = {
      std::string(1, '\0'), "a", "b", std::string(1, '\x7f'), std::string(1, '\x80'),
      std::string(1, '\xff')};
  std::vector<std::string> keys = {""};
  for (const std::string& x : alphabet) keys.push_back(x);
  for (const std::string& x : alphabet) {
    for (const std::string& y : {std::string(1, '\0'), std::string("a"), std::string(1, '\xff')}) {
      keys.push_back(x + y);
    }
  }
  return keys;
}

std::string describe(const std::string& bytes) {
  std::ostringstream out;
  out << '"';
  for (unsigned char c : bytes) {
    if (c >= 0x20 && c < 0x7f && c != '"' && c != '\\') {
      out << c;
    } else {
      static const char kHex[] = "0123456789abcdef";
      out << "\\x" << kHex[c >> 4] << kHex[c & 15];
    }
  }
  out << '"';
  return out.str();
}

class Runner {
 public:
  explicit Runner(std::uint64_t seed) : seed_(seed), rng_(seed), keys_(make_key_pool()) {}

  // Returns an empty string on success, or a description of the first
  // mismatch.
  std::string run() {
    for (operation_ = 1; operation_ <= kOperationsPerSeed; ++operation_) {
      const unsigned choice = static_cast<unsigned>(rng_() % 100);
      std::string error;
      if (choice < 35) {
        error = step_put();
      } else if (choice < 55) {
        error = step_erase();
      } else if (choice < 75) {
        error = step_get();
      } else if (choice < 97) {
        error = step_scan();
      } else {
        error = check(table_.size() == model_.size(), "size differs");
      }
      if (!error.empty()) return error;
    }
    return "";
  }

 private:
  const std::string& random_key() { return keys_[rng_() % keys_.size()]; }

  std::string random_value() {
    std::string value(rng_() % 9, '\0');
    for (char& c : value) c = static_cast<char>(rng_() % 256);
    return value;
  }

  std::string check(bool ok, const std::string& what) const {
    if (ok) return "";
    std::ostringstream out;
    out << what << " at operation " << operation_ << " (seed " << seed_
        << "; replay with MULTISQLITE_SEED=" << seed_ << ")";
    return out.str();
  }

  std::string step_put() {
    const std::string key = random_key();
    const std::string value = random_value();
    const std::string error = check(table_.put(key, value) == model_.put(key, value),
                                    "put(" + describe(key) + ") returned a different 'inserted'");
    return error.empty() ? check(table_.size() == model_.size(), "size differs after put") : error;
  }

  std::string step_erase() {
    const std::string key = random_key();
    const std::string error = check(table_.erase(key) == model_.erase(key),
                                    "erase(" + describe(key) + ") returned a different 'existed'");
    return error.empty() ? check(table_.size() == model_.size(), "size differs after erase") : error;
  }

  std::string step_get() {
    const std::string key = random_key();
    return check(table_.get(key) == model_.get(key), "get(" + describe(key) + ") differs");
  }

  // Every random draw is a separate statement: the order in which function
  // arguments are evaluated is unspecified, and a seed must replay the same
  // operations on every compiler.
  KeyRange random_range() {
    const unsigned kind = static_cast<unsigned>(rng_() % 5);
    if (kind == 0) return KeyRange::all();
    const std::string first = random_key();
    switch (kind) {
      case 1: return KeyRange::from(first);
      case 2: return KeyRange::before(first);
      case 3: {
        const std::string second = random_key();
        return KeyRange::between(first, second);  // may be inverted
      }
      default: return KeyRange::all().resume_after(first);  // exclusive start
    }
  }

  std::string step_scan() {
    const KeyRange range = random_range();
    const std::size_t batch_size = 1 + rng_() % 8;
    const std::vector<ReferenceTable::Row> expected = model_.range(range);

    std::vector<ReferenceTable::Row> actual;
    KeyRange next = range;
    for (std::size_t batches = 0;; ++batches) {
      if (batches > expected.size() + 1) return check(false, "scan did not terminate");
      const OrderedTable::ScanBatch batch = table_.scan(next, batch_size);
      if (batch.rows.size() > batch_size) return check(false, "scan batch too large");
      if (batch.more && batch.rows.size() != batch_size) {
        return check(false, "scan batch with more=true is not full");
      }
      for (const auto& row : batch.rows) actual.emplace_back(row.key, row.value);
      // "more" must be true exactly when rows of the range remain.
      if (batch.more != (actual.size() < expected.size())) {
        return check(false, "scan batch has a wrong 'more' flag");
      }
      if (!batch.more) break;
      next = range.resume_after(batch.rows.back().key);
    }
    return check(actual == expected, "scan result differs (batch size " +
                                         std::to_string(batch_size) + ")");
  }

  std::uint64_t seed_;
  std::mt19937_64 rng_;
  std::vector<std::string> keys_;
  OrderedTable table_;
  ReferenceTable model_;
  int operation_ = 0;
};

TEST(OrderedTablePropertyTest, RandomOperationsMatchTheReferenceModel) {
  std::vector<std::uint64_t> seeds(std::begin(kCiSeeds), std::end(kCiSeeds));
  const std::string variable = seed_variable();
  if (!variable.empty()) {
    std::string error;
    const std::optional<std::uint64_t> replay = parse_seed(variable, &error);
    ASSERT_TRUE(replay.has_value()) << error;
    seeds = {*replay};
  }
  for (const std::uint64_t seed : seeds) {
    SCOPED_TRACE("seed " + std::to_string(seed));
    const std::string error = Runner(seed).run();
    EXPECT_EQ(error, "");
  }
}

// The model itself, on hand-picked cases: if it were wrong, the property
// test above could agree with a wrong table.
TEST(OrderedTablePropertyTest, SeedVariableIsParsedStrictly) {
  std::string error;
  EXPECT_EQ(parse_seed("12648430", &error).value(), 12648430u);
  EXPECT_EQ(parse_seed("0xC0FFEE", &error).value(), 0xC0FFEEu);
  EXPECT_EQ(parse_seed("010", &error).value(), 10u);  // decimal, not octal
  for (const char* bad : {"seed3", "3x", "-1", "0x", " 3", "99999999999999999999999"}) {
    EXPECT_FALSE(parse_seed(bad, &error).has_value()) << bad;
    EXPECT_NE(error.find("MULTISQLITE_SEED"), std::string::npos);
  }
}

TEST(ReferenceModelTest, OrdersBytesUnsignedAndHonoursBounds) {
  ReferenceTable model;
  for (const char* key : {"b", "a", "\x80", "\x7f", ""}) model.put(key, key);
  model.put(std::string("a\0", 2), "nul");
  std::vector<std::string> keys;
  for (const auto& row : model.range(KeyRange::all())) keys.push_back(row.first);
  EXPECT_EQ(keys, (std::vector<std::string>{"", "a", std::string("a\0", 2), "b", "\x7f", "\x80"}));

  keys.clear();
  for (const auto& row : model.range(KeyRange::all().resume_after("a"))) keys.push_back(row.first);
  EXPECT_EQ(keys.front(), std::string("a\0", 2));
  EXPECT_TRUE(model.range(KeyRange::between("b", "b")).empty());
  EXPECT_EQ(model.range(KeyRange::between("a", "b")).size(), 2u);
  EXPECT_FALSE(model.put("a", "again"));
  EXPECT_EQ(model.get("a").value(), "again");
  EXPECT_TRUE(model.erase("a"));
  EXPECT_FALSE(model.get("a").has_value());
}

}  // namespace
}  // namespace multisqlite
